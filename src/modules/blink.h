#pragma once
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <pwd.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "common/fmt.h"
#include "common/logging.h"

namespace pitar
{
    namespace blink
    {
        struct BlinkSpeed
        {
            const std::string name;
            const std::string trigger;
            const std::string ms_on;
            const std::string ms_off;

            inline bool operator==(const BlinkSpeed& other) const
            {
                return this == &other;
            }
        };

        namespace speed
        {
            inline const BlinkSpeed& None{"None", "none", "", ""};
            inline const BlinkSpeed& Slow{"Slow", "timer", "150", "850"};
            inline const BlinkSpeed& Medium{"Medium", "timer", "150", "350"};
            inline const BlinkSpeed& Fast{"Fast", "timer", "150", "150"};
        } // namespace speed

        namespace detail
        {
            inline bool initialized = false;
            inline bool teardown_requested = false;
            inline bool last_blink_ok = true;
            inline const BlinkSpeed* current_blink_speed = nullptr;

            inline const std::string SYSFS_LED_TRIGGER = "/sys/class/leds/PWR/trigger";
            inline const std::string SYSFS_LED_DELAY_ON = "/sys/class/leds/PWR/delay_on";
            inline const std::string SYSFS_LED_DELAY_OFF = "/sys/class/leds/PWR/delay_off";

            constexpr auto ACCESS_TIMEOUT = std::chrono::milliseconds{150};
            constexpr auto ACCESS_RETRY = std::chrono::milliseconds{5};
        } // namespace detail

        inline void power_led_blink(const BlinkSpeed& blink_speed) noexcept
        {
            if (detail::current_blink_speed == &blink_speed)
                return;

            bool blink_ok = false;
            logging::DebugTimer dbg_timer;

            try
            {
                // Control the Pi's power LED by writing to sysfs
                auto write_led_sysfs = [](const std::string& path, const std::string& payload) {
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

                // writing to the power LED sysfs file as pipedald is possible due to the udev
                // rule installed by Pitar, but writing to it will trigger the kernel to reset
                // its permissions and reload udev rules. For this reason, wait up to 300ms
                // between each power LED sysfs write so the kernel has time to re-apply the
                // udev rules

                auto wait_for_access = [](const std::string& path) {
                    auto max_time = std::chrono::steady_clock::now() + detail::ACCESS_TIMEOUT;
                    while (::access(path.c_str(), W_OK) != 0 &&
                           std::chrono::steady_clock::now() < max_time)
                        std::this_thread::sleep_for(detail::ACCESS_RETRY);
                };

                wait_for_access(detail::SYSFS_LED_TRIGGER);
                write_led_sysfs(detail::SYSFS_LED_TRIGGER, blink_speed.trigger);

                try
                {
                    if (!blink_speed.ms_on.empty())
                    {
                        wait_for_access(detail::SYSFS_LED_DELAY_ON);
                        write_led_sysfs(detail::SYSFS_LED_DELAY_ON, blink_speed.ms_on);
                    }

                    if (!blink_speed.ms_off.empty())
                    {
                        wait_for_access(detail::SYSFS_LED_DELAY_OFF);
                        write_led_sysfs(detail::SYSFS_LED_DELAY_OFF, blink_speed.ms_off);
                    }
                }
                catch (...)
                {
                    // If the write to SYSFS_LED_TRIGGER succeeded, but delay_on/delay_off
                    // failed, power LED is left in an indeterminate state. Make sure the next
                    // power_led_blink call takes effect by clearing current_blink_speed.
                    detail::current_blink_speed = nullptr;
                    throw;
                }

                detail::current_blink_speed = &blink_speed;
                blink_ok = true;

                dbg_timer.stop("success");

                if (!detail::last_blink_ok)
                    logging::info("Power LED blink speed was configured successfully again");
            }
            catch (...)
            {
                blink_ok = false;

                dbg_timer.stop("failure");

                if (detail::last_blink_ok)
                    logging::error("Failed to apply power LED blink speed \"{}\" ({})",
                                   blink_speed.name, fmt::ex_what());
                else
                    logging::debug("Failed to apply power LED blink speed \"{}\" ({})",
                                   blink_speed.name, fmt::ex_what());
            }

            detail::last_blink_ok = blink_ok;
        }

        inline void power_led_reset() noexcept
        {
            power_led_blink(speed::None);
        }

        inline void init() noexcept
        {
            // check if pipedald has access to the Pi's power LED
            if (::access("/sys/class/leds/PWR/trigger", W_OK) == 0)
                power_led_reset(); // ensure we start with speed::None
            else
            {
                // permission denied - log the error

                int err = errno; // save the error code

                // try to retrieve the username the process is running under (for the error
                // message)

                uid_t uid = geteuid();
                // determine the initial buffer size required by sysconf
                long bufsize = sysconf(_SC_GETPW_R_SIZE_MAX);
                if (bufsize == -1)
                    bufsize = 16384; // safe fallback if sysconf returns -1

                std::vector<char> buf(static_cast<size_t>(bufsize));
                passwd pwd{};
                passwd* result = nullptr;
                std::string username;

                const int rc = getpwuid_r(uid, &pwd, buf.data(), buf.size(), &result);
                if (rc != 0 || result == nullptr)
                    username = std::format("{}", uid); // error, or no passwd entry for this UID
                else
                    username = std::string(pwd.pw_name);

                logging::error("Failed to initialize \"Blink\" module (cannot access "
                               "/sys/class/leds/PWR/trigger as current user \"{}\" ({})). "
                               "Pitar will not be able to control the Pi's power LED to signal "
                               "a pending low-battery shutdown. Please reinstall Pitar and "
                               "restart your Raspberry Pi to try again.",
                               username, strerror(err), fmt::ex_what());

                detail::last_blink_ok = false;
            }
        }
    } // namespace blink
} // namespace pitar
