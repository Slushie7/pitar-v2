#pragma once
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "common/fmt.h"
#include "common/logging.h"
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

                try
                {
                    detail::sensors_thread = std::thread(detail::worker_fn);
                    // initial poll is done here on the caller's thread (PiPedal) so Pitar's worker
                    // thread starts out with correct sensor data in the event queue
                    detail::poll_sensors();
                    detail::initialized = true;
                }
                catch (...)
                {
                    logging::error("failed to start worker thread ({})", fmt::ex_what());
                }
            }
            catch (...)
            {
                logging::error("Failed to initialize \"sensors\" module ({})", fmt::ex_what());
            }
        }

        inline void teardown() noexcept
        {
            bool abort = false;

            try
            {
                std::unique_lock lock(detail::sensors_mtx);

                detail::teardown_requested = true;

                std::string err;

                if (detail::sensors_thread.joinable())
                {
                    try
                    {
                        lock.unlock();
                        detail::sensors_cv.notify_one();
                        detail::sensors_thread.join();
                        lock.lock();
                    }
                    catch (...)
                    {
                        abort = true;
                        fmt::str_join(
                            err, std::format("failed to join worker thread ({})", fmt::ex_what()));
                    }
                }

                if (!lock.owns_lock())
                    lock.lock();

                gpio::teardown();
                power::teardown();

                if (!err.empty())
                    throw std::runtime_error(err);
            }
            catch (...)
            {
                logging::error("Sensors teardown failed ({})", fmt::ex_what());
                if (abort)
                {
                    logging::error("Aborting PiPedal");
                    std::abort();
                }
            }
        }
    } // namespace sensors
} // namespace pitar
