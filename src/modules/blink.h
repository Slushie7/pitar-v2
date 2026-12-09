#pragma once
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <stdexcept>
#include <string>
#include <unistd.h>

#include "common/fmt.h"
#include "common/logging.h"

namespace pitar
{
    namespace blink
    {
        struct BlinkSpeed
        {
            std::string name;
            std::string trigger;
            std::string ms_on;
            std::string ms_off;

            inline bool operator==(const BlinkSpeed& other) const
            {
                return other.name == name;
            }
        };

        namespace speed
        {
            inline const std::array<BlinkSpeed, 4> blink_speeds = {
                BlinkSpeed{"None", "default", "", ""}, BlinkSpeed{"Slow", "timer", "150", "850"},
                BlinkSpeed{"Medium", "timer", "150", "350"},
                BlinkSpeed{"Fast", "timer", "150", "150"}};

            inline const BlinkSpeed& None = blink_speeds[0];
            inline const BlinkSpeed& Slow = blink_speeds[1];
            inline const BlinkSpeed& Medium = blink_speeds[2];
            inline const BlinkSpeed& Fast = blink_speeds[3];
        } // namespace speed

        namespace detail
        {
            inline bool last_blink_ok = true;
            inline std::optional<BlinkSpeed> current_blink_speed = std::nullopt;
        } // namespace detail

        inline void power_led_blink(const BlinkSpeed& blink_speed) noexcept
        {
            if (detail::current_blink_speed == blink_speed)
                return;

            // Control the Pi's power LED by writing to sysfs
            auto write_led_sysfs = [](const std::string& sysfs_filename,
                                      const std::string& payload) {
                const std::string path = "/sys/class/leds/PWR/" + sysfs_filename;
                int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
                if (fd < 0)
                    throw std::runtime_error(
                        std::format("failed to open {} ({})", path, std::strerror(errno)));

                ssize_t chars_written = ::write(fd, payload.c_str(), payload.size());
                ::close(fd);
                if (chars_written != static_cast<ssize_t>(payload.size()))
                    throw std::runtime_error(
                        std::format("failed to write full payload to {} (wrote {} of {} chars)",
                                    path, chars_written, payload.size()));
            };

            auto try_config = [&blink_speed, &write_led_sysfs](const std::string& sysfs_filename,
                                                               const std::string& payload) {
                try
                {
                    write_led_sysfs(sysfs_filename, payload);
                }
                catch (...)
                {
                    logging::error("Failed to apply power LED blink speed \"{}\" ({})",
                                   blink_speed.name, fmt::ex_what());
                    throw;
                }
            };

            bool blink_ok;

            try
            {
                try_config("trigger", blink_speed.trigger);

                if (!blink_speed.ms_on.empty())
                    try_config("delay_on", blink_speed.ms_on);

                if (!blink_speed.ms_off.empty())
                    try_config("delay_off", blink_speed.ms_off);

                detail::current_blink_speed = blink_speed;
                blink_ok = true;
            }
            catch (...)
            {
                blink_ok = false;
            }

            if (blink_ok)
            {
                if (!detail::last_blink_ok)
                    logging::info("Power LED blink speed was configured successfully again");
                logging::debug("Successfully applied power LED blink speed \"{}\"",
                               blink_speed.name);
            }
            else
                logging::error("Failed to apply power LED blink speed \"{}\" ({})",
                               blink_speed.name, fmt::ex_what());

            detail::last_blink_ok = blink_ok;
        }

        inline void power_led_reset() noexcept
        {
            power_led_blink(speed::None);
        }
    } // namespace blink
} // namespace pitar
