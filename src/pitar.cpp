#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <thread>
#include <variant>

#include "PiPedalModel.hpp"

#include "common/config.h"
#include "common/events.h"
#include "common/fmt.h"
#include "common/ioConfig.h"
#include "common/logging.h"
#include "modules/epd.h"
#include "modules/sensors.h"
#include "modules/sensors/gpio.h"
#include "modules/sensors/power.h"
#include "pitar.h"

namespace pitar
{
    static std::atomic<bool> started_flag = false;
    static std::atomic<bool> teardown_flag = false;

    static std::thread& main_thread = *new std::thread;

    static void module_teardown() noexcept
    {
        epd::teardown();
        sensors::teardown();
    }

    namespace events
    {
        //============================
        // Worker Loop State
        //============================

        pipedal::PiPedalModel* pipedal_model;
        std::recursive_mutex* pipedal_mtx;

        enum class Mode
        {
            PresetsTelemetry,
            InputGain,
            NoiseGate,
            COUNT
        };
        constexpr int NUM_USER_MODES =
            static_cast<int>(Mode::COUNT); // Number of user-selectable modes

        static auto current_mode = Mode::PresetsTelemetry;
        static bool update_screen = false;
        // overrides config::enable_low_bat_shutdown
        static bool low_bat_shutdown_disabled = false;

        using clock = std::chrono::steady_clock;
        // time to commit the previewed input volume value
        static std::optional<clock::time_point> commit_volume_at = std::nullopt;
        // time to commit the previewed noise gate threshold
        static std::optional<clock::time_point> commit_noise_gate_at = std::nullopt;
        // for period screen updates showing time until shutdown
        static std::optional<clock::time_point> shutdown_pending_wake_at = std::nullopt;
        // time to call PiPedalModel::RequestShutdown
        static std::optional<clock::time_point> shutdown_initiate_at = std::nullopt;
        // if shutdown was initiated and this time elapses, abandon the shutdown request
        static std::optional<clock::time_point> shutdown_abandon_at = std::nullopt;

        struct AnalogRange
        {
            const float RANGE_MIN;
            const float RANGE_MAX;
            const float TRUE_MIN;
            const float TRUE_MAX;

            constexpr AnalogRange(float range_min, float range_max,
                                  std::optional<float> true_min = std::nullopt,
                                  std::optional<float> true_max = std::nullopt)
                : RANGE_MIN(range_min), RANGE_MAX(range_max),
                  TRUE_MIN(true_min.has_value() ? *true_min : range_min),
                  TRUE_MAX(true_max.has_value() ? *true_max : range_max)
            {
            }
        };
        static constexpr auto RANGE_INPUT_VOL = AnalogRange{-30.0f, 30.0f, -60.0f};
        static constexpr auto RANGE_NOISE_GATE = AnalogRange{-120.0f, 0.0f};

        static constexpr auto LONG_PRESS = std::chrono::milliseconds(1000);
        static constexpr auto COMMIT_DELAY = std::chrono::milliseconds(500);
        static constexpr auto SHUTDOWN_LOOP_PERIOD = std::chrono::seconds(15);
        static constexpr auto BAT_READ_PERIOD = std::chrono::seconds(15);
        static constexpr auto SHUTDOWN_ABANDON_PERIOD = std::chrono::seconds(30);

        static const std::string_view LOW_BAT_SHUTDOWN_FAILED = "Low-Battery Shutdown Failed!";
        static const std::string_view LOW_BAT_SHUTDOWN_DISABLED =
            "Auto Low-Battery Shutdown Disabled";

        // cached pipedal data
        struct PiPedalNoiseGate
        {
            int64_t pedal_item_id = 0;
            std::optional<float> threshold_db; // committed value written by pedalboard_changed()

            explicit operator bool() const
            {
                return pedal_item_id != 0 && threshold_db.has_value();
            }

            bool operator==(const PiPedalNoiseGate& other) const
            {
                return pedal_item_id == other.pedal_item_id && threshold_db == other.threshold_db;
            }

            bool exists() const
            {
                return static_cast<bool>(*this);
            }
        };

        constexpr int MAX_PRESET_LEN = 20; // max number of chars to render from a preset's name
        namespace pipedal_cache
        {
            static std::string preset_name = "";
            static float input_volume_db = 0.0f;
            static PiPedalNoiseGate noise_gate_db;
            static std::optional<float> pending_input_volume_db; // previewed (not committed) value
            static std::optional<float> pending_threshold_db;    // previewed (not committed) value
        } // namespace pipedal_cache
        static std::string latest_pipedal_version;
        static std::string alerted_version;

        // the last values Pitar previewed/committed itself: a change to any other value came from
        // elsewhere (e.g. PiPedal's web UI)
        static std::optional<float> last_sent_input_volume_db;
        static std::optional<float> last_sent_threshold_db;

        struct InputGainCommit
        {
            float value_db;
            std::uint64_t generation;
        };
        struct NoiseGateCommit
        {
            int64_t pedal_item_id;
            float threshold_db;
            std::uint64_t generation;
        };

        //============================
        // Worker Loop Methods
        //============================

        clock::time_point next_wake_at()
        {
            auto next_tp = clock::time_point::max();
            auto max_tp = [&next_tp](const std::optional<clock::time_point>& tp) {
                if (tp.has_value())
                    next_tp = std::min(next_tp, tp.value());
            };
            max_tp(commit_volume_at);
            max_tp(commit_noise_gate_at);
            max_tp(shutdown_pending_wake_at);
            max_tp(shutdown_initiate_at);
            max_tp(shutdown_abandon_at);
            return next_tp;
        };

        static bool controls_disabled()
        {
            // returns true if a shutdown is pending or a shutdown was initiated
            return shutdown_pending_wake_at.has_value() || shutdown_abandon_at.has_value();
        }

        // Sets the low_bat_shutdown_disabled override flag, wakes the worker, and optionally shows
        // an alert on the EPD.
        //
        // The only way to reset the low_bat_shutdown_disabled flag is to restart Pitar
        //
        // Returns true if low_bat_shutdown_disabled's value changed
        static bool disable_low_bat_shutdown(bool show_alert = true)
        {
        }

        // Checks whether conditions for a low-battery shutdown are present
        static bool is_charge_low(const int battery_charge)
        {
            return battery_charge <= pitar::config::get_low_bat_shutdown_threshold();
        }

        static void select_next_mode() noexcept
        {
            current_mode = static_cast<Mode>((static_cast<int>(current_mode) + 1) % NUM_USER_MODES);
            update_screen = true;
        }

        static void preview_input_vol(float vol_value_db)
        {
        }

        static void preview_noise_gate(float gate_threshold_db)
        {
        }

        // Event handlers

        static void handle_btn_event(const ButtonPressedEvent& e,
                                     std::vector<event_t>& current_batch)
        {
            if ((e.button == EventButton::Left && gpio::btn_right.is_pressed()) ||
                (e.button == EventButton::Right && gpio::btn_left.is_pressed()))
            {
                disable_low_bat_shutdown();

                // abort the other button's ISR and nullify any ISR events it may have generated
                auto& opposite = e.button == EventButton::Left ? gpio::btn_right : gpio::btn_left;
                opposite.abort_isr_event();
                events::nullify_events<ButtonPressedEvent>(
                    &current_batch, [&opposite](const ButtonPressedEvent& o) {
                        return o.button == opposite.get_event_button();
                    });
                return;
            }

            if (controls_disabled())
                return;

            if (e.button == EventButton::Mode)
            {
                if (!config::get_analog_needs_mode_held() || e.duration_pressed < LONG_PRESS)
                    select_next_mode();
            }
            else
            {
                // left/right buttons
                if (current_mode == Mode::PresetsTelemetry)
                {
                    // change the current preset
                    void (*pipedal_action)();
                    std::string_view dir_str;
                    if (e.button == EventButton::Left)
                    {
                        pipedal_action = [] { pipedal_model->PreviousPreset(); };
                        dir_str = "previous";
                    }
                    else
                    {
                        pipedal_action = [] { pipedal_model->NextPreset(); };
                        dir_str = "next";
                    }

                    try
                    {
                        std::lock_guard lock(*pipedal_mtx);
                        pipedal_action();
                    }
                    catch (...)
                    {
                        logging::error("Failed to change to {} PiPedal preset ({})", dir_str,
                                       fmt::ex_what());
                    }
                }
                else
                {
                    // nudge
                    auto nudge_by = e.button == EventButton::Left ? -0.1f : 0.1f;

                    if (current_mode == Mode::InputGain)
                    {
                        const float vol_db = pipedal_cache::pending_input_volume_db.value_or(
                            pipedal_cache::input_volume_db);
                        const float nudged_vol_db = std::clamp(
                            vol_db + nudge_by, RANGE_INPUT_VOL.TRUE_MIN, RANGE_INPUT_VOL.TRUE_MAX);
                        preview_input_vol(nudged_vol_db);
                    }
                    else if (current_mode == Mode::NoiseGate)
                    {
                        const std::optional<float> ng_threshold =
                            pipedal_cache::pending_threshold_db.has_value()
                                ? *pipedal_cache::pending_threshold_db
                                : pipedal_cache::noise_gate_db.threshold_db;
                        if (!ng_threshold.has_value())
                            return;
                        const float nudged_ng =
                            std::clamp(ng_threshold.value() + nudge_by, RANGE_NOISE_GATE.TRUE_MIN,
                                       RANGE_NOISE_GATE.TRUE_MAX);
                        preview_noise_gate(nudged_ng);
                    }
                }
            }
        }

        static void handle_pot_event(const PotPositionEvent& e, std::vector<event_t>& current_batch)
        {
            if (controls_disabled())
                return;

            if (e.pot == EventPot::Input)
            {
                if (config::get_analog_needs_mode_held())
                {
                    auto mode_btn_state = gpio::btn_mode.get_state();
                    if (!(mode_btn_state.pressed && mode_btn_state.duration_pressed >= LONG_PRESS))
                        return;

                    // abort the mode button's ISR and nullify any ISR events it may have generated
                    gpio::btn_mode.abort_isr_event();
                    events::nullify_events<PotPositionEvent>(
                        &current_batch,
                        [](const PotPositionEvent& o) { return o.pot == EventPot::Input; });
                }

                auto analog_to_range = [](float normalized, float range_min, float range_max) {
                    return std::clamp(normalized, 0.0f, 1.0f) * (range_max - range_min) + range_min;
                };

                const float normalized_position = static_cast<float>(e.position);
                if (current_mode == Mode::InputGain)
                {
                    const float vol_value_db = analog_to_range(
                        normalized_position, RANGE_INPUT_VOL.RANGE_MIN, RANGE_INPUT_VOL.RANGE_MAX);
                    preview_input_vol(vol_value_db);
                }
                else
                {
                    const float gate_threshold_db =
                        analog_to_range(normalized_position, RANGE_NOISE_GATE.RANGE_MIN,
                                        RANGE_NOISE_GATE.RANGE_MAX);
                    preview_noise_gate(gate_threshold_db);
                }
            }
        }

        static void handle_update_event(const UpdateAvailableEvent& e)
        {
        }

        static void handle_pedalboard_changed_event(const PedalboardChangedEvent& e)
        {
        }

        static void handle_pedal_value_event(const PedalValueChangedEvent& e)
        {
        }

        static void handle_battery_event(const BatteryStateEvent& e)
        {
        }

        static void worker_fn() noexcept
        {
            try
            {
                sensors::init();
                epd::init();

                // events currently being processed by the worker loop
                std::vector<event_t> current_batch;

                for (;;)
                {
                    {
                        std::unique_lock lock(events_mtx);

                        events_cv.wait_until(lock, next_wake_at(),
                                             [] { return teardown_flag.load() || has_events(); });

                        if (teardown_flag.load())
                            break;

                        current_batch.clear();
                        current_batch.swap(events_queue);
                    }

                    update_screen = false;

                    for (auto& event : current_batch)
                    {
                        if (auto* btn_evt = std::get_if<ButtonPressedEvent>(&event))
                            handle_btn_event(*btn_evt, current_batch);
                        else if (auto* pot_evt = std::get_if<PotPositionEvent>(&event))
                            handle_pot_event(*pot_evt, current_batch);
                        else if (auto* update_evt = std::get_if<UpdateAvailableEvent>(&event))
                            handle_update_event(*update_evt);
                        else if (auto* pb_changed_evt = std::get_if<PedalboardChangedEvent>(&event))
                            handle_pedalboard_changed_event(*pb_changed_evt);
                        else if (auto* pedal_val_evt = std::get_if<PedalValueChangedEvent>(&event))
                            handle_pedal_value_event(*pedal_val_evt);
                        else if (auto* bat_evt = std::get_if<BatteryStateEvent>(&event))
                            handle_battery_event(*bat_evt);
                    }

                    if (update_screen)
                    {
                    }
                }
            }
            catch (...)
            {
                logging::error("Main worker thread quit unexpectedly ({})", fmt::ex_what());
            }

            module_teardown();
        }
    } // namespace events

    //============================
    // PiPedal->Pitar Interface
    //============================

    void start(pipedal::PiPedalModel& pipedal_model_, std::recursive_mutex& pipedal_mtx_) noexcept
    {
        if (started_flag.load())
            return;

        std::lock_guard lock(events::events_mtx);

        events::pipedal_model = &pipedal_model_;
        events::pipedal_mtx = &pipedal_mtx_;

        config::try_load_config();

        if (!config::get_pitar_enabled())
        {
            logging::info("Pitar disabled per {}", io_config::CONFIG_PATH.c_str());
            return;
        }

        try
        {
            main_thread = std::thread(events::worker_fn);
        }
        catch (...)
        {
            logging::error("Failed to start worker thread ({})", fmt::ex_what());
            return;
        }

        started_flag.store(true);
    }

    void close(bool join_worker) noexcept
    {
        std::unique_lock lock(events::events_mtx);

        teardown_flag.store(true);

        if (join_worker && main_thread.joinable())
        {
            try
            {
                lock.unlock();
                events::events_cv.notify_one();
                main_thread.join();
                lock.lock();
            }
            catch (...)
            {
                logging::error("Failed to join worker thread. Aborting PiPedal ({})",
                               fmt::ex_what());
                try
                {
                    if (!lock.owns_lock())
                        lock.lock();
                }
                catch (...)
                {
                }
                module_teardown();
                std::abort();
            }
        }

        events::pipedal_model = nullptr;
        events::pipedal_mtx = nullptr;
    }

    void pedalboard_changed() noexcept
    {
        if (!started_flag.load() || teardown_flag.load())
            return;

        events::add_event(events::PedalboardChangedEvent{});
    }

    void pedal_value_changed() noexcept
    {
        if (!started_flag.load() || teardown_flag.load())
            return;

        events::add_event(events::PedalValueChangedEvent{});
    }

    void on_update_status_changed(const pipedal::UpdateStatus& pipedal_upgrade_status) noexcept
    {
        if (!started_flag.load() || teardown_flag.load())
            return;

        try
        {
            // extract the latest PiPedal version from pipedal_upgrade_status and pass it to the
            // worker
            if (pipedal_upgrade_status.IsValid())
            {
                // follow PiPedal's update policy. (UpdateStatus::UpdateAvailable() isn't used: in
                // PiPedal v2.0.111 its ReleaseOrBeta case falls through to false)
                const pipedal::UpdateRelease* release = nullptr;
                switch (pipedal_upgrade_status.UpdatePolicy())
                {
                case pipedal::UpdatePolicyT::ReleaseOnly:
                    release = &pipedal_upgrade_status.ReleaseOnlyRelease();
                    break;
                case pipedal::UpdatePolicyT::ReleaseOrBeta:
                    release = &pipedal_upgrade_status.ReleaseOrBetaRelease();
                    break;
                case pipedal::UpdatePolicyT::Development:
                    release = &pipedal_upgrade_status.DevRelease();
                    break;
                case pipedal::UpdatePolicyT::Disabled:
                    // update notices are turned off
                    break;
                }

                if (release && release->UpdateAvailable())
                    events::add_event(events::UpdateAvailableEvent{release->UpgradeVersion()});
            }
        }
        catch (...)
        {
            logging::error("Failed to handle PiPedal upgrade notice ({})", fmt::ex_what());
        }
    }
} // namespace pitar
