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
    constexpr int NUM_USER_MODES = static_cast<int>(Mode::COUNT); // Number of user-selectable modes

    static auto current_mode = Mode::PresetsTelemetry;
    static bool update_screen = false;
    // overrides config::enable_low_bat_shutdown
    static bool low_bat_shutdown_disabled = false;

    using clock = std::chrono::steady_clock;
    namespace timers
    {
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
    } // namespace timers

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
    static const std::string_view LOW_BAT_SHUTDOWN_DISABLED = "Auto Low-Battery Shutdown Disabled";

    constexpr int MAX_PRESET_LEN = 20; // max number of chars to render from a preset's name

    //==============================
    // Cached PiPedal Data
    //==============================

    namespace pipedal_cache
    {
        struct PiPedalNoiseGate
        {
            int64_t instance_id = 0;
            float threshold_db = RANGE_NOISE_GATE.TRUE_MAX;

            explicit operator bool() const
            {
                return instance_id != 0;
            }

            bool operator==(const PiPedalNoiseGate& other) const
            {
                return instance_id == other.instance_id && threshold_db == other.threshold_db;
            }

            bool exists() const
            {
                return static_cast<bool>(*this);
            }
        };

        static std::string preset_name = "";
        static float input_volume_db = 0.0f;
        static PiPedalNoiseGate noise_gate;

    } // namespace pipedal_cache

    //==============================
    // Pending Pedal Value Commits
    //==============================

    namespace pending
    {
        struct Commit
        {
            float value_db;
            unsigned int generation;
        };

        static std::optional<Commit> input_volume; // previewed (uncommitted) value
        static std::optional<Commit> ng_threshold; // previewed (uncommitted) value
        std::atomic<unsigned int> commit_generation{0};
    } // namespace pending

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
        using namespace timers;
        max_tp(commit_volume_at);
        max_tp(commit_noise_gate_at);
        max_tp(shutdown_pending_wake_at);
        max_tp(shutdown_initiate_at);
        max_tp(shutdown_abandon_at);
        return next_tp;
    };

    static bool controls_disabled() noexcept
    {
        // returns true if a shutdown is pending or a shutdown was initiated
        return timers::shutdown_pending_wake_at.has_value() ||
               timers::shutdown_abandon_at.has_value();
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
    static bool is_charge_low(const int battery_charge) noexcept
    {
        return battery_charge <= pitar::config::get_low_bat_shutdown_threshold();
    }

    static void select_next_mode() noexcept
    {
        current_mode = static_cast<Mode>((static_cast<int>(current_mode) + 1) % NUM_USER_MODES);
        update_screen = true;
    }

    // the first enabled TooB Noise Gate in the pedalboard and its threshold, if any
    static pipedal_cache::PiPedalNoiseGate find_noise_gate(pipedal::Pedalboard& pb)
    {
        for (const auto& pbi : pb.GetAllPlugins())
        {
            if (!pbi->isEnabled() || pbi->pluginName() != "TooB Noise Gate")
                continue;

            for (const auto& cv : pbi->controlValues())
                if (cv.key() == "threshold")
                    return pipedal_cache::PiPedalNoiseGate{pbi->instanceId(), cv.value()};
        }
        return pipedal_cache::PiPedalNoiseGate{};
    }

    static void try_do_preview(float value_db, auto pipedal_action, std::string_view action_fn_name,
                               std::optional<pending::Commit>& pending_var,
                               std::optional<clock::time_point>& timer) noexcept
    {
        try
        {
            std::lock_guard lock(*pipedal_mtx);
            pipedal_action();
        }
        catch (...)
        {
            logging::error("Call to {} failed ({})", action_fn_name, fmt::ex_what());
        }

        pending_var = pending::Commit{value_db, ++pending::commit_generation};
        timer = clock::now() + COMMIT_DELAY;
    }

    static void preview_input_vol(float vol_value_db) noexcept
    {
        try_do_preview(
            vol_value_db, [&vol_value_db] { pipedal_model->PreviewInputVolume(vol_value_db); },
            "PreviewInputVolume", pending::input_volume, timers::commit_volume_at);
    }

    static void preview_noise_gate(float gate_threshold_db) noexcept
    {
        if (!pipedal_cache::noise_gate.exists())
            return;

        try_do_preview(
            gate_threshold_db,
            [&gate_threshold_db] {
                pipedal_model->PreviewControl(-1, pipedal_cache::noise_gate.instance_id,
                                              "threshold", gate_threshold_db);
            },
            "PreviewControl", pending::ng_threshold, timers::commit_noise_gate_at);
    }

    // Event handlers

    using namespace events;

    static void handle_btn_event(const ButtonPressedEvent& e, std::vector<event_t>& current_batch)
    {
        // check for left+right button low bat shutdown override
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
                auto change_preset = [&](std::string_view dir_str, auto pipedal_action) {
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
                };

                if (e.button == EventButton::Left)
                    change_preset("previous", [] { pipedal_model->PreviousPreset(); });
                else
                    change_preset("next", [] { pipedal_model->NextPreset(); });
            }
            else
            {
                // nudge the current pedal value
                auto nudge_by = e.button == EventButton::Left ? -0.1f : 0.1f;

                auto do_nudge = [&nudge_by](float initial_val,
                                            std::optional<pending::Commit>& pending_commit,
                                            const AnalogRange& val_range, auto preview_fn) {
                    // get the value to nudge
                    if (pending_commit.has_value() &&
                        pending_commit->generation == pending::commit_generation.load())
                    {
                        initial_val = pending_commit->value_db;
                    }
                    // nudge and clamp to value's min/max range
                    const float nudged =
                        std::clamp(initial_val + nudge_by, val_range.TRUE_MIN, val_range.TRUE_MAX);
                    // preview the new value and start its commit timer
                    preview_fn(nudged);
                };

                if (current_mode == Mode::InputGain)
                {
                    do_nudge(pipedal_cache::input_volume_db, pending::input_volume, RANGE_INPUT_VOL,
                             preview_input_vol);
                }
                else if (current_mode == Mode::NoiseGate)
                {
                    if (!pipedal_cache::noise_gate.exists())
                        // pedalboard lacks a noise gate plugin
                        return;

                    do_nudge(pipedal_cache::noise_gate.threshold_db, pending::ng_threshold,
                             RANGE_NOISE_GATE, preview_noise_gate);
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
                // map a value from range [0.0, 1.0] to range [range_min, range_max]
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
                const float gate_threshold_db = analog_to_range(
                    normalized_position, RANGE_NOISE_GATE.RANGE_MIN, RANGE_NOISE_GATE.RANGE_MAX);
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

    // timer handlers

    static void try_do_commit(std::optional<pending::Commit>& pending_var, auto pipedal_action,
                              std::string_view action_fn_name,
                              std::optional<clock::time_point>& timer) noexcept
    {
        if (pending_var.has_value() && pending_var->generation == pending::commit_generation.load())
        {
            try
            {
                std::lock_guard lock(*pipedal_mtx);
                pipedal_action();
            }
            catch (...)
            {
                logging::error("Call to {} failed ({})", action_fn_name, fmt::ex_what());
            }
        }

        timer.reset();
    }

    static void do_commit_volume() noexcept
    {
        try_do_commit(
            pending::input_volume,
            [] { pipedal_model->SetInputVolume(pending::input_volume->value_db); },
            "SetInputVolume", timers::commit_volume_at);
    }

    static void do_commit_noise_gate() noexcept
    {
        if (!pipedal_cache::noise_gate.exists())
            return;

        try_do_commit(
            pending::ng_threshold,
            [] {
                pipedal_model->SetControl(-1, pipedal_cache::noise_gate.instance_id, "threshold",
                                          pending::ng_threshold->value_db);
            },
            "SetControl", timers::commit_noise_gate_at);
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

                auto now = clock::now();
                update_screen = false;

                // events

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

                // timers

#define HANDLE_TIMER(timer)                                                                        \
    if (timers::timer##_at.has_value() && timers::timer##_at.value() <= now)                       \
        do_##timer();

                HANDLE_TIMER(commit_volume);
                HANDLE_TIMER(commit_noise_gate);
                HANDLE_TIMER(shutdown_pending_wake);
                HANDLE_TIMER(shutdown_initiate);
                HANDLE_TIMER(shutdown_abandon);

#undef HANDLE_TIMER

                // update the EPD if necessary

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

    //============================
    // PiPedal->Pitar Interface
    //============================

    void start(pipedal::PiPedalModel& pipedal_model_, std::recursive_mutex& pipedal_mtx_) noexcept
    {
        if (started_flag.load())
            return;

        std::lock_guard lock(events::events_mtx);

        pipedal_model = &pipedal_model_;
        pipedal_mtx = &pipedal_mtx_;

        config::try_load_config();

        if (!config::get_pitar_enabled())
        {
            logging::info("Pitar disabled per {}", io_config::CONFIG_PATH.c_str());
            return;
        }

        try
        {
            main_thread = std::thread(worker_fn);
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

        pipedal_model = nullptr;
        pipedal_mtx = nullptr;
    }

    void on_pedalboard_changed() noexcept
    {
        if (!started_flag.load() || teardown_flag.load())
            return;

        // invalidate any pending pedal value commits
        ++pending::commit_generation;

        events::add_event(events::PedalboardChangedEvent{});
    }

    void on_pedal_value_changed() noexcept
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
