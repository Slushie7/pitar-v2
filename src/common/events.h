#pragma once
#include <algorithm>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "fmt.h"
#include "logging.h"

namespace pitar
{
    namespace events
    {
        struct BatteryState
        {
            struct TimeRemaining
            {
                int hours;
                int minutes;

                bool operator==(const TimeRemaining& other) const = default;
            };

            int charge_level;
            bool is_charging;
            std::optional<TimeRemaining> time_rem;

            inline bool operator==(const BatteryState& other) const = default;

            // Checks equality without considering time_rem (for Screens that display the current
            // charge level without displaying the time remaining)
            inline bool eq_without_time_rem(const BatteryState& other) const
            {
                return charge_level == other.charge_level && is_charging == other.is_charging;
            }

            static inline std::string display_charge(
                const std::optional<BatteryState>& battery_state) noexcept
            {
                try
                {
                    if (battery_state.has_value())
                        return std::format("{}%", battery_state->charge_level);
                }
                catch (...)
                {
                    logging::error("Failed to convert BatteryState charge_level to string ({})",
                                   fmt::ex_what());
                }
                return "unknown charge";
            }
        };

        enum class EventButton
        {
            Left,
            Mode,
            Right
        };

        struct ButtonPressedEvent
        {
            EventButton button;
            std::chrono::milliseconds duration_pressed;
            std::chrono::steady_clock::time_point pressed_at;
            std::optional<std::chrono::steady_clock::time_point> released_at;
        };

        enum class EventPot
        {
            Input,
        };

        struct PotPositionEvent
        {
            EventPot pot;
            double position;
        };

        struct UpdateAvailableEvent
        {
            std::string version_string;
        };

        struct PedalboardChangedEvent
        {
        };

        struct PedalValueChangedEvent
        {
        };

        struct BatteryStateEvent
        {
            std::optional<BatteryState> battery_state;
        };

        struct NullEvent
        {
        };

        using event_t = std::variant<ButtonPressedEvent, PotPositionEvent, UpdateAvailableEvent,
                                     PedalboardChangedEvent, PedalValueChangedEvent,
                                     BatteryStateEvent, NullEvent>;

        inline std::mutex events_mtx;
        inline std::condition_variable& events_cv = *new std::condition_variable;
        inline std::vector<event_t> events_queue;

        inline bool has_events()
        {
            return events_queue.size() ? true : false;
        }

        inline void add_event(event_t event) noexcept
        {
            try
            {
                {
                    std::lock_guard lock(events_mtx);
                    events_queue.push_back(std::move(event));
                }
                events_cv.notify_one();
            }
            catch (...)
            {
                logging::error("Failed to add event ({})", fmt::ex_what());
            }
        }

        namespace detail
        {
            inline constexpr auto always_true = [](const auto&) { return true; };
        } // namespace detail

        template <typename T>
        inline bool event_exists(std::vector<event_t>* local_queue = nullptr,
                                 std::predicate<const T&> auto pred = detail::always_true) noexcept
        {
            try
            {
                std::lock_guard lock(events_mtx);

                auto find_pred = [&pred](const event_t& e) {
                    return std::holds_alternative<T>(e) && pred(std::get<T>(e));
                };

                if (std::find_if(events_queue.begin(), events_queue.end(), find_pred) !=
                    events_queue.end())
                    return true;

                if (local_queue && std::find_if(local_queue->begin(), local_queue->end(),
                                                find_pred) != local_queue->end())
                    return true;

                return false;
            }
            catch (...)
            {
                logging::error("Failed to search for event of given type ({})", fmt::ex_what());
                return false;
            }
        }

        template <typename T>
        inline void nullify_events(
            std::vector<event_t>* local_queue = nullptr,
            std::predicate<const T&> auto pred = detail::always_true) noexcept
        {
            try
            {
                std::lock_guard lock(events_mtx);

                auto replace_pred = [&pred](const event_t& e) {
                    return std::holds_alternative<T>(e) && pred(std::get<T>(e));
                };

                std::replace_if(events_queue.begin(), events_queue.end(), replace_pred,
                                NullEvent{});

                if (local_queue)
                    std::replace_if(local_queue->begin(), local_queue->end(), replace_pred,
                                    NullEvent{});
            }
            catch (...)
            {
                logging::error("Failed to remove events of given type ({})", fmt::ex_what());
            }
        }
    } // namespace events
} // namespace pitar
