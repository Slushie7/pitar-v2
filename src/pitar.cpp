#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <variant>

#include "PiPedalModel.hpp"

#include "common/config.h"
#include "common/events.h"
#include "common/fmt.h"
#include "common/ioConfig.h"
#include "common/logging.h"
#include "common/module.h"
#include "common/screens.h"
#include "modules/blink.h"
#include "modules/epd.h"
#include "modules/sensors.h"
#include "modules/sensors/gpio.h"
#include "modules/sensors/power.h"
#include "pitar.h"

namespace pitar
{
    using clock = std::chrono::steady_clock;

    static std::atomic<bool> started_flag = false;
    static std::atomic<bool> teardown_requested = false;

    static std::thread& main_thread = *new std::thread;

    static void module_teardown() noexcept
    {
        blink::power_led_reset();
        epd::teardown();
        sensors::teardown();
    }

    //============================
    // Worker Loop State
    //============================

    static pipedal::PiPedalModel* pipedal_model;
    static std::recursive_mutex* pipedal_mtx;

    enum class Mode
    {
        PresetsTelemetry,
        InputVolume,
        NoiseGate,
        COUNT
    };
    constexpr static int NUM_USER_MODES =
        static_cast<int>(Mode::COUNT); // Number of user-selectable modes

    // state variables for worker loop
    static auto worker_now = clock::now();
    static auto current_mode = Mode::PresetsTelemetry;
    static bool update_screen = false;
    // overrides config::enable_low_bat_shutdown
    static bool low_bat_shutdown_disabled = false;
    static std::optional<events::BatteryState> battery_state;

    namespace timers
    {
        // time to commit the previewed input volume value
        static std::optional<clock::time_point> commit_volume_at = std::nullopt;
        // time to commit the previewed noise gate threshold
        static std::optional<clock::time_point> commit_noise_gate_at = std::nullopt;

        // automatic low-battery shutdown-related timers
        namespace shutdown
        {
            // for period screen updates showing time until shutdown
            static std::optional<clock::time_point> pending_wake_at = std::nullopt;
            // time to call PiPedalModel::RequestShutdown
            static std::optional<clock::time_point> initiate_at = std::nullopt;
            // if shutdown was initiated and this time elapses, abandon the shutdown request
            static std::optional<clock::time_point> abandon_at = std::nullopt;

            static bool any_are_set() noexcept
            {
                return pending_wake_at.has_value() || initiate_at.has_value() ||
                       abandon_at.has_value();
            }
        } // namespace shutdown

    } // namespace timers

    static constexpr auto LONG_PRESS = std::chrono::milliseconds{1000};
    static constexpr auto COMMIT_DELAY = std::chrono::milliseconds{500};
    static constexpr auto SHUTDOWN_LOOP_PERIOD = std::chrono::seconds{15};
    static constexpr auto SHUTDOWN_ABANDON_AFTER = std::chrono::seconds{30};

    static constexpr std::string_view LOW_BAT_SHUTDOWN_FAILED = "Low-Battery Shutdown Failed!";
    static constexpr std::string_view LOW_BAT_SHUTDOWN_DISABLED =
        "Auto Low-Battery Shutdown Disabled";

    static constexpr int MAX_PRESET_LEN = 20; // max number of chars to render from a preset's name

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

    //==============================
    // Cached PiPedal Data
    //==============================

    namespace pipedal_cache
    {
        struct PiPedalNoiseGate
        {
            int64_t instance_id = 0;
            float threshold_db = 0.0f;
            std::size_t pbi_idx = std::numeric_limits<std::size_t>::max();
            std::size_t cv_idx = std::numeric_limits<std::size_t>::max();

            explicit operator bool() const
            {
                return instance_id != 0;
            }

            bool operator==(const PiPedalNoiseGate& other) const
            {
                return instance_id == other.instance_id && threshold_db == other.threshold_db &&
                       pbi_idx == other.pbi_idx && cv_idx == other.cv_idx;
            }

            bool exists() const
            {
                return static_cast<bool>(*this);
            }
        };

        static std::string preset_name = "";
        static float input_volume_db = 0.0f;
        static PiPedalNoiseGate noise_gate{};

    } // namespace pipedal_cache

    //==============================
    // Pending Pedal Value Commits
    //==============================

    namespace pending
    {
        struct Commit
        {
            float value_db = 0.0f;
            unsigned int generation = 0;
        };

        static std::optional<Commit> input_volume; // previewed (uncommitted) value
        static std::optional<Commit> noise_gate;   // previewed (uncommitted) value
        static std::atomic<unsigned int> input_volume_generation{0};
        static std::atomic<unsigned int> noise_gate_generation{0};
    } // namespace pending

    //============================
    // Worker Loop Methods
    //============================

    inline clock::time_point next_wake_at()
    {
        auto next_tp = clock::time_point::max();
        auto max_tp = [&next_tp](const std::optional<clock::time_point>& tp) {
            if (tp.has_value())
                next_tp = std::min(next_tp, tp.value());
        };
        using namespace timers;
        max_tp(commit_volume_at);
        max_tp(commit_noise_gate_at);
        max_tp(shutdown::pending_wake_at);
        max_tp(shutdown::initiate_at);
        max_tp(shutdown::abandon_at);
        return next_tp;
    };

    static bool controls_disabled() noexcept
    {
        // returns true if a shutdown is pending or a shutdown was initiated
        return timers::shutdown::any_are_set();
    }

    // Checks whether conditions for a low-battery shutdown are present
    static bool is_charge_low(const int charge_level) noexcept
    {
        return charge_level <= pitar::pitar_config.get_low_bat_shutdown_threshold();
    }

    static void abort_pending_shutdown() noexcept
    {
        timers::shutdown::pending_wake_at.reset();
        timers::shutdown::initiate_at.reset();
        blink::power_led_reset();
    }

    // Sets the low_bat_shutdown_disabled override flag, wakes the worker, and optionally shows
    // an alert on the EPD.
    //
    // The only way to reset the low_bat_shutdown_disabled flag is to restart Pitar
    //
    // Returns true if low_bat_shutdown_disabled's value changed
    static bool disable_low_bat_shutdown(bool show_alert = true) noexcept
    {
        if (low_bat_shutdown_disabled)
            // already disabled - nothing to do
            return false;

        low_bat_shutdown_disabled = true;

        if (show_alert)
            epd::show_alert(LOW_BAT_SHUTDOWN_DISABLED);

        return true;
    }

    static void select_next_mode() noexcept
    {
        current_mode = static_cast<Mode>((static_cast<int>(current_mode) + 1) % NUM_USER_MODES);
        update_screen = true;
    }

    static void cancel_pending_commits() noexcept
    {
        ++pending::input_volume_generation;
        ++pending::noise_gate_generation;
    }

    //==============================
    // PiPedal Control
    //==============================

    inline void change_preset(std::string_view direction) noexcept
    {
        try
        {
            std::lock_guard lock(*pipedal_mtx);

            if (direction == "previous")
                pipedal_model->PreviousPreset();
            else if (direction == "next")
                pipedal_model->NextPreset();
            else
                logging::error("Unknown direction value \"{}\"", direction);
        }
        catch (...)
        {
            logging::error("Failed to select {} PiPedal preset ({})", direction, fmt::ex_what());
        }
    }

    // the first enabled TooB Noise Gate in the pedalboard and its threshold, if any
    static pipedal_cache::PiPedalNoiseGate find_noise_gate(pipedal::Pedalboard& pb)
    {
        constexpr std::string_view ng_plugin_name = "TooB Noise Gate";
        constexpr std::string_view ng_cv_key = "threshold";

        const auto& pb_items = pb.GetAllPlugins();

        // fast path: check if the cached noise gate is still valid
        const auto& cached = pipedal_cache::noise_gate;
        if (cached.exists() && cached.pbi_idx < pb_items.size())
        {
            const auto& pbi = pb_items[cached.pbi_idx];
            if (pbi->isEnabled() && pbi->pluginName() == ng_plugin_name)
            {
                const auto& values = pbi->controlValues();
                if (cached.cv_idx < values.size())
                {
                    const auto& cv = values[cached.cv_idx];
                    if (cv.key() == ng_cv_key)
                        return pipedal_cache::PiPedalNoiseGate{pbi->instanceId(), cv.value(),
                                                               cached.pbi_idx, cached.cv_idx};
                }
            }
        }

        // scan all plugins in the pedalboard until a noise gate is found
        for (std::size_t pbi_idx = 0; pbi_idx < pb_items.size(); ++pbi_idx)
        {
            const auto& pbi = pb_items[pbi_idx];
            if (pbi->isEnabled() && pbi->pluginName() == ng_plugin_name)
            {
                const auto& values = pbi->controlValues();
                for (std::size_t cv_idx = 0; cv_idx < values.size(); ++cv_idx)
                {
                    const auto& cv = values[cv_idx];
                    if (cv.key() == ng_cv_key)
                        return pipedal_cache::PiPedalNoiseGate{pbi->instanceId(), cv.value(),
                                                               pbi_idx, cv_idx};
                }
            }
        }

        // no noise gate found - return the default (null) PiPedalNoiseGate
        return pipedal_cache::PiPedalNoiseGate{};
    }

    static void try_do_preview(float value_db, auto pipedal_action, std::string_view action_fn_name,
                               std::optional<pending::Commit>& pending_var,
                               std::atomic<unsigned int>& commit_gen_var,
                               std::optional<clock::time_point>& timer,
                               bool set_commit_timer) noexcept
    {
        try
        {
            {
                std::lock_guard lock(*pipedal_mtx);
                pipedal_action();
            }
            update_screen = true;
        }
        catch (...)
        {
            logging::error("Call to {} failed ({})", action_fn_name, fmt::ex_what());
        }

        if (set_commit_timer)
        {
            pending_var = pending::Commit{value_db, ++commit_gen_var};
            timer = worker_now + COMMIT_DELAY;
        }
    }

    static void preview_input_vol(float vol_value_db, bool set_commit_timer = true) noexcept
    {
        try_do_preview(
            vol_value_db, [&vol_value_db] { pipedal_model->PreviewInputVolume(vol_value_db); },
            "PreviewInputVolume", pending::input_volume, pending::input_volume_generation,
            timers::commit_volume_at, set_commit_timer);
    }

    static void preview_noise_gate(float gate_threshold_db, bool set_commit_timer = true) noexcept
    {
        if (!pipedal_cache::noise_gate.exists())
            return;

        try_do_preview(
            gate_threshold_db,
            [&gate_threshold_db] {
                pipedal_model->PreviewControl(-1, pipedal_cache::noise_gate.instance_id,
                                              "threshold", gate_threshold_db);
            },
            "PreviewControl", pending::noise_gate, pending::noise_gate_generation,
            timers::commit_noise_gate_at, set_commit_timer);
    }

    static void try_do_commit(std::optional<pending::Commit>& pending_var,
                              std::atomic<unsigned int>& commit_gen_var, auto pipedal_action,
                              std::string_view action_fn_name) noexcept
    {
        if (pending_var.has_value())
        {
            try
            {
                std::lock_guard lock(*pipedal_mtx);
                if (pending_var->generation == commit_gen_var.load())
                    pipedal_action();
            }
            catch (...)
            {
                logging::error("Call to {} failed ({})", action_fn_name, fmt::ex_what());
            }

            pending_var.reset();
            update_screen = true;
        }
    }

    static void pedal_or_pedalboard_changed(bool pedalboard_replaced)
    {
        try
        {
            std::lock_guard lock(*pipedal_mtx);

            // read the new values from the pedalboard
            auto& pb = pipedal_model->GetPedalboard();
            auto new_preset_name = pb.name();
            auto new_input_volume_db = pb.input_volume_db();
            auto new_noise_gate = find_noise_gate(pb);

            const bool preset_name_changed = pipedal_cache::preset_name != new_preset_name;
            const bool input_volume_changed = pipedal_cache::input_volume_db != new_input_volume_db;
            const bool noise_gate_changed = pipedal_cache::noise_gate != new_noise_gate;

            // cancels a pending commit. returns true if there was one
            auto drop_pending = [](std::optional<pending::Commit>& pending,
                                   std::optional<clock::time_point>& timer) {
                const bool had_pending = pending.has_value();
                pending.reset();
                timer.reset();
                return had_pending;
            };

            // only drop a pending value if that value was changed from outside of Pitar, or if the
            // whole pedalboard was replaced. (Pitar's own commits update pipedal_cache, so they
            // don't show up as changes here)
            bool volume_dropped = false;
            bool gate_dropped = false;
            if (pedalboard_replaced || input_volume_changed)
                volume_dropped = drop_pending(pending::input_volume, timers::commit_volume_at);
            if (pedalboard_replaced || noise_gate_changed)
                gate_dropped = drop_pending(pending::noise_gate, timers::commit_noise_gate_at);

            // if the previewed gate is no longer the active one (e.g. it was bypassed), restore its
            // threshold while it's still cached
            if (gate_dropped && !pedalboard_replaced &&
                pipedal_cache::noise_gate.instance_id != new_noise_gate.instance_id)
                preview_noise_gate(pipedal_cache::noise_gate.threshold_db, false);

            // cache the new values
            pipedal_cache::preset_name = new_preset_name;
            pipedal_cache::input_volume_db = new_input_volume_db;
            pipedal_cache::noise_gate = new_noise_gate;

            // resync PiPedal's audio host to wipe out Pitar's previewed pedal values
            if (pedalboard_replaced || volume_dropped)
                preview_input_vol(pipedal_cache::input_volume_db, false);
            if (pedalboard_replaced || gate_dropped)
                preview_noise_gate(pipedal_cache::noise_gate.threshold_db, false);

            if ((current_mode == Mode::PresetsTelemetry && preset_name_changed) ||
                (current_mode == Mode::InputVolume && input_volume_changed) ||
                (current_mode == Mode::NoiseGate && noise_gate_changed))
            {
                // set the flag so the worker will update the EPD before completing its iteration
                update_screen = true;
            }
        }
        catch (...)
        {
            logging::error("Failed to read PiPedal's current pedalboard ({})", fmt::ex_what());
        }
    }

    //==============================
    // Event Handlers
    //==============================

    using namespace events;

    static void handle_btn_event(const ButtonPressedEvent& e, std::vector<event_t>& current_batch)
    {
        // check for left+right button low bat shutdown override
        if (e.button == EventButton::Left || e.button == EventButton::Right)
        {
            // check for overlapping button presses
            auto& opposite = e.button == EventButton::Left ? gpio::btn_right : gpio::btn_left;

            auto opposite_overlapping = [&opposite, &e](const ButtonPressedEvent& o) {
                // checks whether ButtonPressedEvent is `opposite` and overlaps temporally with `e`
                return o.button == opposite.get_event_button() &&
                       (o.released_at.has_value() && e.pressed_at < o.released_at.value()) &&
                       o.pressed_at < e.released_at.value();
            };

            if (e.released_at.has_value() &&
                (opposite.pressed_before(e.released_at.value()) ||
                 // check if a ButtonPressedEvent for `opposite` exists in the queue with an
                 // overlapping press/release time
                 events::event_exists<ButtonPressedEvent>(&current_batch, opposite_overlapping)))
            {
                // disable automatic low-battery shutdown
                abort_pending_shutdown();
                disable_low_bat_shutdown();

                // abort the other button's ISR and nullify any overlapping press events it may have
                // generated
                opposite.abort_isr_event();
                events::nullify_events<ButtonPressedEvent>(&current_batch, opposite_overlapping);
                return;
            }
        }

        if (controls_disabled())
            return;

        if (e.button == EventButton::Mode)
        {
            if (!pitar_config.get_analog_needs_mode_held() || e.duration_pressed < LONG_PRESS)
                select_next_mode();
        }
        else
        {
            // left/right buttons
            if (current_mode == Mode::PresetsTelemetry)
            {
                // change the current preset
                if (e.button == EventButton::Left)
                    change_preset("previous");
                else
                    change_preset("next");
            }
            else
            {
                // nudge the current pedal value
                auto nudge_by = e.button == EventButton::Left ? -0.1f : 0.1f;

                auto do_nudge = [&nudge_by](float initial_val,
                                            std::optional<pending::Commit>& pending_commit,
                                            std::atomic<unsigned int>& gen,
                                            const AnalogRange& val_range, auto preview_fn) {
                    // get the value to nudge
                    if (pending_commit.has_value() && pending_commit->generation == gen.load())
                        initial_val = pending_commit->value_db;
                    // nudge and clamp to value's min/max range
                    const float nudged =
                        std::clamp(initial_val + nudge_by, val_range.TRUE_MIN, val_range.TRUE_MAX);
                    // preview the new value and start its commit timer
                    preview_fn(nudged, true);
                };

                if (current_mode == Mode::InputVolume)
                {
                    do_nudge(pipedal_cache::input_volume_db, pending::input_volume,
                             pending::input_volume_generation, RANGE_INPUT_VOL, preview_input_vol);
                }
                else if (current_mode == Mode::NoiseGate)
                {
                    if (!pipedal_cache::noise_gate.exists())
                        // pedalboard lacks a noise gate plugin
                        return;

                    do_nudge(pipedal_cache::noise_gate.threshold_db, pending::noise_gate,
                             pending::noise_gate_generation, RANGE_NOISE_GATE, preview_noise_gate);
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
            if (pitar_config.get_analog_needs_mode_held())
            {
                auto mode_btn_state = gpio::btn_mode.get_state();
                if (!(mode_btn_state.pressed && mode_btn_state.duration_pressed >= LONG_PRESS))
                    return;

                // abort the mode button's ISR and nullify any ISR events it may have generated
                gpio::btn_mode.abort_isr_event();
                events::nullify_events<ButtonPressedEvent>(
                    &current_batch,
                    [](const ButtonPressedEvent& o) { return o.button == EventButton::Mode; });
            }

            auto analog_to_range = [](float normalized, AnalogRange range) {
                // map a value from range [0.0, 1.0] to range [range_min, range_max]
                return std::clamp(normalized, 0.0f, 1.0f) * (range.RANGE_MAX - range.RANGE_MIN) +
                       range.RANGE_MIN;
            };

            const float normalized_position = static_cast<float>(e.position);
            if (current_mode == Mode::InputVolume)
            {
                const float vol_value_db = analog_to_range(normalized_position, RANGE_INPUT_VOL);
                preview_input_vol(vol_value_db);
            }
            else if (current_mode == Mode::NoiseGate)
            {
                const float gate_threshold_db =
                    analog_to_range(normalized_position, RANGE_NOISE_GATE);
                preview_noise_gate(gate_threshold_db);
            }
        }
    }

    static void handle_update_event(const UpdateAvailableEvent& e)
    {
        epd::show_alert(std::format("PiPedal {} is out. Rebuild Pitar to update.",
                                    std::move(e.version_string)));
    }

    static void handle_pedalboard_changed_event(const PedalboardChangedEvent&)
    {
        pedal_or_pedalboard_changed(true);
    }

    static void handle_pedal_value_event(const PedalValueChangedEvent&)
    {
        pedal_or_pedalboard_changed(false);
    }

    static void handle_battery_event(const BatteryStateEvent& e) noexcept
    {
        battery_state = std::move(e.battery_state);
        update_screen = true;

        if (timers::shutdown::abandon_at.has_value())
            // shutdown already initiated
            return;

        if (!low_bat_shutdown_disabled && pitar_config.get_enable_low_bat_shutdown() &&
            battery_state.has_value())
        {
            // check whether conditions for low-battery shutdown are present

            if (timers::shutdown::initiate_at.has_value())
            {
                // shutdown pending: check whether low-battery conditions are still present
                if ((battery_state->is_charging ||
                     // note: subtracting 1 for hysteresis
                     !is_charge_low(std::max(0, battery_state->charge_level - 1))))
                {
                    // conditions for shutdown are no longer present
                    abort_pending_shutdown();
                    logging::debug("Shutdown aborted (battery charge sufficient)");
                }
                return;
            }

            if (!battery_state->is_charging && is_charge_low(battery_state->charge_level))
            {
                // low battery - queue the pending shutdown
                timers::shutdown::pending_wake_at = worker_now;
                timers::shutdown::initiate_at =
                    worker_now + std::chrono::seconds{pitar_config.get_shutdown_grace_period_s()};
            }
        }
    }

    //==============================
    // Timer Handlers
    //==============================

    static void do_commit_volume() noexcept
    {
        timers::commit_volume_at.reset();

        try_do_commit(
            pending::input_volume, pending::input_volume_generation,
            [] {
                pipedal_model->SetInputVolume(pending::input_volume->value_db);
                pipedal_cache::input_volume_db = pending::input_volume->value_db;
            },
            "SetInputVolume");
    }

    static void do_commit_noise_gate() noexcept
    {
        timers::commit_noise_gate_at.reset();

        if (!pipedal_cache::noise_gate.exists())
            ++pending::noise_gate_generation;

        try_do_commit(
            pending::noise_gate, pending::noise_gate_generation,
            [] {
                pipedal_model->SetControl(-1, pipedal_cache::noise_gate.instance_id, "threshold",
                                          pending::noise_gate->value_db);
                pipedal_cache::noise_gate.threshold_db = pending::noise_gate->value_db;
            },
            "SetControl");
    }

    static void do_shutdown_pending_wake() noexcept
    {
        update_screen = true;

        if (worker_now >= timers::shutdown::initiate_at.value())
        {
            // do_shutdown_initiate will fire immediately after returning - no reason to queue
            // another wakeup
            timers::shutdown::pending_wake_at.reset();
            return;
        }

        timers::shutdown::pending_wake_at.value() += SHUTDOWN_LOOP_PERIOD;

        const int seconds_remaining =
            std::max(0, static_cast<int>(std::chrono::ceil<std::chrono::seconds>(
                                             timers::shutdown::initiate_at.value() - worker_now)
                                             .count()));

        // set the power LED to blink repeatedly
        if (seconds_remaining <= 30)
            blink::power_led_blink(blink::speed::Fast);
        else
            blink::power_led_blink(blink::speed::Medium);

        logging::info("Low battery ({}): shutdown in {} second{}...",
                      events::BatteryState::display_charge(battery_state), seconds_remaining,
                      seconds_remaining == 1 ? "" : "s");

        // update the EPD to show the time remaining
        epd::update_screen(screen::ShutdownPending(seconds_remaining, battery_state));
    }

    static void do_shutdown_abandon() noexcept
    {
        // cancel all shutdown-related timers
        timers::shutdown::abandon_at.reset();

        // clear the "please recharge" message from the EPD's final_screen
        epd::clear_final_screen();

        update_screen = true;

        std::string message{LOW_BAT_SHUTDOWN_FAILED};

        // if low-bat shutdown wasn't already disabled, add a line to the alert message
        if (disable_low_bat_shutdown(false))
            fmt::str_join(message, LOW_BAT_SHUTDOWN_DISABLED);

        epd::show_alert(message);

        logging::info("Low-battery shutdown aborted");
    }

    static void do_shutdown_initiate() noexcept
    {
        battery_state = power::read_battery_state();
        if (battery_state.has_value() && battery_state->is_charging)
        {
            // charger was plugging in prior to initiating shutdown
            update_screen = true;
            abort_pending_shutdown();
            logging::info("Low-battery shutdown aborted (charger was plugged in)");
            return;
        }

        timers::shutdown::pending_wake_at.reset();
        timers::shutdown::initiate_at.reset();

        logging::info("Low-battery shutdown via pipedaladmind ({} remaining)",
                      events::BatteryState::display_charge(battery_state));

        // show the "Shutdown Imminent" message on the EPD
        epd::update_screen(screen::ShutdownPending(0, battery_state));
        epd::set_final_screen(screen::PleaseRecharge(battery_state));

        // reset the Pi's power LED so it isn't still blinking when it gets turned back on
        blink::power_led_reset();

        try
        {
            // tell pipedald/pipedaladmind to signal a shutdown
            if (!pipedal_model->RequestShutdown(false))
                throw std::runtime_error("pipedaladmind refused or failed the request");
            timers::shutdown::abandon_at = clock::now() + SHUTDOWN_ABANDON_AFTER;
        }
        catch (...)
        {
            logging::error("Call to PiPedalModel::RequestShutdown failed ({})", fmt::ex_what());
            do_shutdown_abandon();
        }
    }

    //==============================
    // Mode Handlers
    //==============================

    static void mode_telemetry() noexcept
    {
        try
        {
            auto preset_name = fmt::str_truncate(pipedal_cache::preset_name, MAX_PRESET_LEN);
            epd::update_screen(screen::TelemetryScreen{preset_name, battery_state});
        }
        catch (...)
        {
            logging::error("\"Telemetry\" mode handler failed ({})", fmt::ex_what());
        }
    }

    static void mode_input_volume() noexcept
    {
        try
        {
            float value_db = pending::input_volume.has_value() ? pending::input_volume->value_db
                                                               : pipedal_cache::input_volume_db;
            bool partial = pending::input_volume.has_value();
            epd::update_screen(
                screen::AnalogScreen{"Input Volume", value_db, RANGE_INPUT_VOL.RANGE_MIN,
                                     RANGE_INPUT_VOL.RANGE_MAX, partial, battery_state});
        }
        catch (...)
        {
            logging::error("\"Input Volume\" mode handler failed ({})", fmt::ex_what());
        }
    }

    static void mode_noise_gate() noexcept
    {
        try
        {
            if (pipedal_cache::noise_gate.exists())
            {
                float value_db;
                bool partial = false;

                if (pending::noise_gate.has_value())
                {
                    value_db = pending::noise_gate->value_db;
                    partial = true;
                }
                else
                    value_db = pipedal_cache::noise_gate.threshold_db;

                epd::update_screen(
                    screen::AnalogScreen{"Noise Gate", value_db, RANGE_NOISE_GATE.RANGE_MIN,
                                         RANGE_NOISE_GATE.RANGE_MAX, partial, battery_state});
            }
            else
                epd::update_screen(screen::TextScreen{"TooB Noise Gate Not Found", battery_state});
        }
        catch (...)
        {
            logging::error("\"Noise Gate\" mode handler failed ({})", fmt::ex_what());
        }
    }

    //==============================
    // Main Worker Function
    //==============================

    static void worker_fn() noexcept
    {
        try
        {
            // initialize the other modules before continuing
            blink::init();
            sensors::init();
            epd::init();

            // events currently being processed by the worker loop
            std::vector<event_t> current_batch;

            for (;;)
            {
                {
                    std::unique_lock lock(events_mtx);

                    events_cv.wait_until(lock, next_wake_at(),
                                         [] { return teardown_requested.load() || has_events(); });

                    if (teardown_requested.load())
                        break;

                    current_batch.clear();
                    current_batch.swap(events_queue);
                }

                worker_now = clock::now();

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

                auto handle_timer = [](std::optional<clock::time_point>& timer, auto handler_fn) {
                    if (timer.has_value() && timer.value() <= worker_now)
                        handler_fn();
                };

                handle_timer(timers::commit_volume_at, do_commit_volume);
                handle_timer(timers::commit_noise_gate_at, do_commit_noise_gate);
                handle_timer(timers::shutdown::pending_wake_at, do_shutdown_pending_wake);
                handle_timer(timers::shutdown::initiate_at, do_shutdown_initiate);
                handle_timer(timers::shutdown::abandon_at, do_shutdown_abandon);

                if (timers::shutdown::any_are_set())
                    continue;

                // update the EPD if necessary

                if (update_screen)
                {
                    update_screen = false;

                    switch (current_mode)
                    {
                    case Mode::PresetsTelemetry:
                        mode_telemetry();
                        break;
                    case Mode::InputVolume:
                        mode_input_volume();
                        break;
                    case Mode::NoiseGate:
                        mode_noise_gate();
                        break;
                    case Mode::COUNT:
                        mode_telemetry();
                        logging::error("Main worker function encountered Mode::COUNT. This should "
                                       "not have happened. Defaulting to Mode::PresetsTelemetry");
                        break;
                    }
                }
            }
        }
        catch (...)
        {
            logging::error("Main worker thread quit unexpectedly ({})", fmt::ex_what());
        }

        module_teardown();
    }

    //==============================
    // PiPedal->Pitar Interface
    //==============================

    void start(pipedal::PiPedalModel& pipedal_model_, std::recursive_mutex& pipedal_mtx_) noexcept
    {
        if (started_flag.load())
            return;

        config_file::try_load_config();

        if (!pitar_config.get_pitar_enabled())
        {
            logging::info("Pitar disabled per {}", io_config::CONFIG_PATH.c_str());
            return;
        }

        try
        {
            // queue a PedalboardChangedEvent so Pitar loads the current pedalboard
            events::events_queue.push_back(events::PedalboardChangedEvent{});

            std::lock_guard lock(events::events_mtx);

            pipedal_model = &pipedal_model_;
            pipedal_mtx = &pipedal_mtx_;

            module::try_start_worker("Main", main_thread, worker_fn);

            started_flag.store(true);
        }
        catch (...)
        {
            module::log_init_failure("Main", fmt::ex_what());
        }
    }

    void close(bool join_worker) noexcept
    {
        try
        {
            std::unique_lock lock(events::events_mtx);

            teardown_requested.store(true);

            if (join_worker)
            {
                bool t; // temp bool for try_stop_worker (main thread uses an atomic
                        // teardown_requested instead of module's bool)
                if (!module::try_stop_worker("Main", lock, t, events::events_cv, main_thread))
                    return;
            }

            pipedal_model = nullptr;
            pipedal_mtx = nullptr;
        }
        catch (...)
        {
            module::log_teardown_failure("Main", fmt::ex_what());
        }
    }

    void on_pedalboard_changed() noexcept
    {
        if (!started_flag.load() || teardown_requested.load())
            return;

        // invalidate any pending pedal value commits
        cancel_pending_commits();

        events::add_event(events::PedalboardChangedEvent{});
    }

    void on_pedal_value_changed() noexcept
    {
        if (!started_flag.load() || teardown_requested.load())
            return;

        events::add_event(events::PedalValueChangedEvent{});
    }

    void on_update_status_changed(const pipedal::UpdateStatus& pipedal_upgrade_status) noexcept
    {
        if (!started_flag.load() || teardown_requested.load())
            return;

        try
        {
            // extract the latest PiPedal version from pipedal_upgrade_status and pass it to the
            // worker
            if (pipedal_upgrade_status.IsValid())
            {
                // follow PiPedal's update policy. (UpdateStatus::UpdateAvailable() isn't used:
                // in PiPedal v2.0.111 its ReleaseOrBeta case falls through to false)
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
