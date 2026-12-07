#pragma once
#include <optional>

namespace pitar
{
    namespace power
    {
        struct BatteryState
        {
            struct TimeRemaining
            {
                int hours;
                int minutes;

                inline bool operator==(const TimeRemaining& other) const = default;
                static constexpr int NO_CHARGE_NO_DISCHARGE = 99999;
            };

            std::optional<int> charge_level = std::nullopt;
            std::optional<bool> is_charging = std::nullopt;
            std::optional<TimeRemaining> time_rem = std::nullopt;

            inline bool operator==(const BatteryState& other) const = default;

            // Checks equality without considering time_rem (for Screens that display the current
            // charge level without displaying the time remaining)
            inline bool eq_without_time_rem(const BatteryState& other) const
            {
                return charge_level == other.charge_level && is_charging == other.is_charging;
            }
        };
    } // namespace power
} // namespace pitar
