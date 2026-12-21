#pragma once
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "common/fmt.h"
#include "common/logging.h"
#include "common/module.h"
#include "sensors/gpio.h"
#include "sensors/power.h"

namespace pitar
{
    namespace sensors
    {
        namespace detail
        {
            inline bool initialized = false;
            inline bool teardown_requested = false;

            inline std::mutex sensors_mtx;
            inline std::thread& sensors_thread = *new std::thread;
            inline std::condition_variable& sensors_cv = *new std::condition_variable;

            inline constexpr auto GPIO_POLL_PERIOD = std::chrono::milliseconds(25);
            inline constexpr auto BATTERY_READ_PERIOD = std::chrono::milliseconds(15000);

            inline auto next_wake = std::chrono::steady_clock::now();
            inline auto next_gpio_poll = next_wake;
            inline auto next_battery_read = next_wake;

            inline void poll_sensors() noexcept
            {
                auto now = std::chrono::steady_clock::now();

                if (now >= next_gpio_poll)
                {
                    gpio::poll_channels();
                    next_gpio_poll += GPIO_POLL_PERIOD;
                }

                if (now >= next_battery_read)
                {
                    power::poll_battery_state();
                    next_battery_read += BATTERY_READ_PERIOD;
                }

                next_wake = std::min(next_gpio_poll, next_battery_read);
            };

            inline void worker_fn() noexcept
            {
                try
                {
                    for (;;)
                    {
                        {
                            std::unique_lock lock(sensors_mtx);

                            sensors_cv.wait_until(lock, next_wake,
                                                  [] { return teardown_requested; });

                            if (teardown_requested)
                                break;
                        }

                        poll_sensors();
                    }
                }
                catch (...)
                {
                    logging::error("Sensors worker thread quit unexpectedly ({})", fmt::ex_what());
                }
            }
        } // namespace detail

        inline void init() noexcept
        {
            try
            {
                std::lock_guard lock(detail::sensors_mtx);

                if (detail::initialized || detail::teardown_requested)
                    return;

                gpio::init();
                power::init();

                module::try_start_worker("Sensors", detail::sensors_thread, detail::worker_fn);

                // initial poll is done here on the caller's thread (PiPedal) so Pitar's worker
                // thread starts out with the correct sensor data in the event queue
                detail::poll_sensors();

                detail::initialized = true;
            }
            catch (...)
            {
                module::log_init_failure("Sensors", fmt::ex_what());
            }
        }

        inline void teardown() noexcept
        {
            try
            {
                std::unique_lock lock(detail::sensors_mtx);

                module::try_stop_worker("Sensors", lock, detail::teardown_requested,
                                        detail::sensors_cv, detail::sensors_thread);

                gpio::teardown();
                power::teardown();
            }
            catch (...)
            {
                module::log_teardown_failure("Sensors", fmt::ex_what());
            }
        }
    } // namespace sensors
} // namespace pitar
