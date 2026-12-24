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
            using clock = std::chrono::steady_clock;
            inline bool initialized = false;
            inline bool teardown_requested = false;

            inline std::mutex sensors_mtx;
            inline std::thread& sensors_thread = *new std::thread;
            inline std::condition_variable& sensors_cv = *new std::condition_variable;

            inline constexpr auto GPIO_POLL_PERIOD = std::chrono::milliseconds{25};
            inline constexpr auto BATTERY_READ_PERIOD = std::chrono::seconds{15};

            inline auto next_wake = clock::now();
            inline auto next_gpio_poll = next_wake;
            inline auto next_battery_read = next_wake;

#ifdef PITAR_DEBUG
            namespace gpio_bench
            {
                inline constexpr auto RESULTS_PERIOD = std::chrono::seconds{15};
                inline clock::time_point bench_start = clock::now();
                inline std::uint64_t loop_count = 0;
                inline clock::duration time_spent{0};
            } // namespace gpio_bench
#endif

            inline void poll_sensors() noexcept
            {
                auto now = clock::now();

                if (now >= next_gpio_poll)
                {
                    gpio::poll_channels();
                    next_gpio_poll += GPIO_POLL_PERIOD;
#ifdef PITAR_DEBUG
                    auto loop_end = clock::now();
                    gpio_bench::time_spent += loop_end - now;
                    ++gpio_bench::loop_count;
                    auto since_last = loop_end - gpio_bench::bench_start;
                    if (since_last >= gpio_bench::RESULTS_PERIOD)
                    {
                        // log the results
                        constexpr auto n_channels =
                            gpio::detail::gpio_handler.buttons.size() +
                            gpio::detail::gpio_handler.potentiometers.size();
                        const auto channels_polled = gpio_bench::loop_count * n_channels;
                        const auto time_per_channel = gpio_bench::time_spent / channels_polled;
                        const auto frac_in_poll_channels =
                            static_cast<double>(
                                std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    gpio_bench::time_spent)
                                    .count()) /
                            static_cast<double>(
                                std::chrono::duration_cast<std::chrono::nanoseconds>(since_last)
                                    .count());
                        const auto exec_percentage =
                            std::format("{:.1f}", frac_in_poll_channels * 100.0);
                        logging::debug(
                            "GPIO benchmark results:\n"
                            "  Time since last results: {}\n"
                            "  Channels polled: {}\n"
                            "  Time per channel poll: {}\n"
                            "  Time spent calling gpio::poll_channels: {}\n"
                            "  Percent time spent in gpio::poll_channels: {}%",
                            std::chrono::duration_cast<std::chrono::seconds>(since_last),
                            channels_polled,
                            std::chrono::duration_cast<std::chrono::microseconds>(time_per_channel),
                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                gpio_bench::time_spent),
                            exec_percentage);
                        // reset the perf benchmark's state
                        gpio_bench::bench_start = loop_end;
                        gpio_bench::loop_count = 0;
                        gpio_bench::time_spent = clock::duration{0};
                    }
#endif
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
