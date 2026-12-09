#pragma once
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>

#include "common/fmt.h"
#include "common/ioConfig.h"
#include "common/logging.h"
#include "lgpioWrapper/lgpioWrapper.h"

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
        };

        namespace detail
        {
            inline lgpio::I2CDevice max17048;
            inline bool last_power_ok = true;

            inline const int MAX17048_DEV_ID = 0x36;
            inline const int REG_VERSION = 0x08;
            inline const int DEF_VERSION = 0x0010;
            inline const int REG_VCELL = 0x02;
            inline const int REG_SOC = 0x04;
            inline const int REG_CRATE = 0x16;

            // Read a signed 16-bit value from the given MAX17048 register
            inline std::int16_t max_read_reg_signed(int reg_addr)
            {
                // MAX17048 sends bytes MSB first, but SMBus uses LSB-first. Reverse the byte order.
                return static_cast<std::int16_t>(
                    max17048.smb_read_word(reg_addr, lgpio::Endian::Big));
            }

            // Read an unsigned 16-bit value from the given MAX17048 register
            inline std::uint16_t max_read_reg_unsigned(int reg_addr)
            {
                // MAX17048 sends bytes MSB first, but SMBus uses LSB-first. Reverse the byte order.
                return max17048.smb_read_word(reg_addr, lgpio::Endian::Big);
            }

            inline bool max_is_ready()
            {
                const auto ic_ver = max_read_reg_unsigned(REG_VERSION);

                // ic_ver should be 0x001_ (where _ is an undefined bit)
                return (ic_ver & 0xFFF0) == DEF_VERSION;
            }

            class BatteryChargeException : public std::runtime_error
            {
            public:
                explicit BatteryChargeException(const std::string& msg)
                    : std::runtime_error(std::format("BatteryChargeException ({})", msg))
                {
                }
            };
        } // namespace detail

        inline std::optional<BatteryState> read_battery_state() noexcept
        {
            std::optional<BatteryState> current_read;

            try
            {
                std::string err;

                try
                {
                    if (!detail::max17048.is_open())
                        throw detail::BatteryChargeException(
                            "I2C channel for MAX17048 is not open");

                    if (!detail::max_is_ready())
                        throw detail::BatteryChargeException("MAX17048 is not ready");

                    auto throw_failed_reg_read = [](std::string_view reg_name) {
                        throw detail::BatteryChargeException(std::format(
                            "failed to read {} register ({})", reg_name, fmt::ex_what()));
                    };

                    // cell voltage sanity check
                    std::uint16_t vcell;
                    try
                    {
                        vcell = detail::max_read_reg_unsigned(detail::REG_VCELL); // cell voltage
                    }
                    catch (...)
                    {
                        throw_failed_reg_read("VCELL");
                    }

                    const double cell_voltage = static_cast<double>(vcell) * 78.125 * 1e-6;
                    if (cell_voltage < 2.5)
                        // garbage reading - abort
                        throw detail::BatteryChargeException(
                            std::format("VCELL reading is too low ({}V)", cell_voltage));

                    std::uint16_t soc;
                    try
                    {
                        soc = detail::max_read_reg_unsigned(
                            detail::REG_SOC); // state-of-charge register
                    }
                    catch (...)
                    {
                        throw_failed_reg_read("SOC");
                    }

                    int charge_level = static_cast<int>((soc & 0xFF00) >> 8);

                    std::int16_t crate;
                    try
                    {
                        crate = detail::max_read_reg_signed(
                            detail::REG_CRATE); // charge/discharge-rate register
                    }
                    catch (...)
                    {
                        throw_failed_reg_read("CRATE");
                    }

                    bool is_charging = false;
                    std::optional<BatteryState::TimeRemaining> time_rem;

                    if (crate > 0)
                        is_charging = true;
                    else if (crate < 0) // discharging
                    {
                        const double discharge_per_hr =
                            static_cast<double>(crate) * 0.208; // 1 LSb = 0.208% per hour
                        double hrs_rem = static_cast<double>(charge_level) / (-discharge_per_hr);

                        // convert to hours and minutes
                        const double hrs_frac =
                            std::modf(hrs_rem, &hrs_rem); // extract fraction portion of hrs_rem
                        double mins_rem = std::round(hrs_frac * 60);
                        if (mins_rem >= 60.0)
                        { // if mins_rem got rounded up to 60, convert it into an hour
                            hrs_rem += 1.0;
                            mins_rem -= 60.0;
                        }
                        time_rem = BatteryState::TimeRemaining{static_cast<int>(hrs_rem),
                                                               static_cast<int>(mins_rem)};
                    }
                    else // not charging or discharging
                        time_rem = std::nullopt;

                    current_read = BatteryState{charge_level, is_charging, time_rem};
                }
                catch (...)
                {
                    logging::error("MAX17048 fuel gauge could not be read ({})", fmt::ex_what());
                }

                const bool read_ok = err.empty() && current_read.has_value();

                // log a transition from failure to success
                if (read_ok && !detail::last_power_ok)
                    logging::info("MAX17048 fuel gauge was read successfully again");
                detail::last_power_ok = read_ok;
            }
            catch (...)
            {
                logging::error("An unhandled exception occurred ({})", fmt::ex_what());
            }

            return current_read;
        }

        inline void init()
        {
            try
            {
                detail::max17048.open(io_config::MAX17048_I2C_DEV, detail::MAX17048_DEV_ID);
            }
            catch (...)
            {
                throw std::runtime_error(std::format(
                    "failed to open I2C for MAX17048 [addr {:#04x}] ({}) - is I2C "
                    "enabled, and are \"pitar\" and \"pipedal_d\" in the i2c group? See README.md",
                    detail::MAX17048_DEV_ID, fmt::ex_what()));
            }
        }

        inline void teardown() noexcept
        {
            try
            {
                detail::max17048.close();
            }
            catch (...)
            {
                throw std::runtime_error(
                    std::format("failed to close MAX17048 I2C connection ({})", fmt::ex_what()));
            }
        }
    } // namespace power
} // namespace pitar
