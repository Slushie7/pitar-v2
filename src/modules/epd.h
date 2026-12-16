#pragma once
#include <chrono>
#include <cmath>
#include <concepts>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

#include "common/fmt.h"
#include "common/ioConfig.h"
#include "common/logging.h"
#include "common/screens.h"
#include "ssd1681/ssd1681.h"

namespace pitar
{
    namespace epd
    {
        namespace detail
        {
            inline std::mutex epd_mtx;
            inline std::thread& epd_thread = *new std::thread;
            inline std::condition_variable& epd_cv = *new std::condition_variable;

            inline ssd1681::EPDDriver display;

            // displayed screens
            inline std::shared_ptr<screen::Screen> current_screen;
            inline std::deque<std::shared_ptr<screen::TextAlert>> alert_queue;
            inline std::shared_ptr<screen::Screen> final_screen = std::make_shared<screen::Blank>();

            // flags
            inline bool teardown_requested = false;
            inline bool screen_updated = false;

            inline constexpr int MAX_PARTIALS = 5; // set to 0 to disable partial renders entirely
            inline constexpr int MAX_ALERT_ITEMS = 5;
            // worker loop will exit after this many failed renders in a row
            inline constexpr int MAX_CONSEC_FAILED_RENDERS = 8;
            // final render has this long to complete before worker aborts (to limit teardown time)
            inline constexpr std::chrono::milliseconds FINAL_TIMEOUT{3000};
            inline constexpr auto RETRY_AFTER_MIN = std::chrono::milliseconds{300};

            inline void worker_fn() noexcept
            {
                try
                {
                    std::optional<std::chrono::milliseconds> retry_after;
                    bool first_render = true;
                    bool last_was_alert = false; // render again immediately after an alert is shown
                    int num_partials = 0;
                    int consec_failed_renders = 0;

                    for (;;)
                    {
                        bool partial;
                        std::shared_ptr<screen::Screen> to_render;
                        bool final_render;
                        bool render_is_alert = false;
                        {
                            std::unique_lock lock(epd_mtx);

                            if (retry_after.has_value())
                                epd_cv.wait_for(lock, retry_after.value(), [] {
                                    return !display.is_initialized() || teardown_requested;
                                });
                            else
                                epd_cv.wait(lock, [&last_was_alert] {
                                    return !display.is_initialized() || teardown_requested ||
                                           !alert_queue.empty() || screen_updated || last_was_alert;
                                });

                            if (!display.is_initialized())
                            {
                                logging::warning(
                                    "Display is not initialized - exiting worker loop");
                                break;
                            }

                            if (consec_failed_renders > MAX_CONSEC_FAILED_RENDERS)
                            {
                                logging::error(
                                    "Render to EPD failed {} times in a row - exiting worker loop",
                                    consec_failed_renders);
                                break;
                            }

                            final_render =
                                teardown_requested; // display the final screen before exiting
                            screen_updated = false;
                            last_was_alert = false;

                            // get the current item to render

                            if (final_render)
                                // display final_screen before tearing down (no retry will be made)
                                to_render = final_screen;
                            else if (!alert_queue.empty())
                            {
                                // get the alert item to display
                                to_render = std::move(alert_queue.front());
                                alert_queue.pop_front();
                                render_is_alert = true;
                            }
                            else
                                // display current_screen
                                to_render = current_screen;

                            if (!to_render)
                                continue;

                            // determine whether or not to do a partial refresh
                            if (first_render || !to_render->allow_partial_refresh ||
                                num_partials >= MAX_PARTIALS || retry_after.has_value())
                            {
                                // full render (screen flashes)
                                partial = false;
                                num_partials = 0;
                            }
                            else
                            {
                                partial = true;
                                ++num_partials;
                            }
                        }

                        try
                        {
                            // try to render the Screen on the EPD
                            logging::debug("Rendering (partial={})", partial);

                            // fill the EPD's display buffer with to_render's content
                            to_render->paint_screen(display);

                            bool sleep_after;
                            {
                                // if another item is still waiting to render, don't put the EPD to
                                // sleep
                                std::lock_guard lock(epd_mtx);
                                sleep_after = final_render || (alert_queue.empty() &&
                                                               !screen_updated && !render_is_alert);
                            }

                            std::optional<std::chrono::milliseconds> timeout;
                            if (final_render)
                                timeout = FINAL_TIMEOUT;

                            // note: don't sleep after first render (it gets pushed twice)
                            display.display(partial, sleep_after && !first_render, timeout);
                            if (first_render)
                            {
                                // first render gets pushed again as a partial - better contrast
                                display.display(true, sleep_after, timeout);
                                first_render = false;
                            }
                            retry_after.reset();
                            consec_failed_renders = 0;

                            if (auto alert = dynamic_cast<screen::TextAlert*>(to_render.get()))
                            {
                                // display the message for the desired amount of time
                                std::unique_lock lock(epd_mtx);
                                epd_cv.wait_for(lock, alert->display_for,
                                                []() { return teardown_requested; });
                                last_was_alert = true;
                            }

                            logging::debug("Rendered:\n  {}", to_render->to_string());
                        }
                        catch (...)
                        {
                            // failed render

                            // tell the EPD to enter sleep mode and log the error
                            std::string err = std::format("failed to render {} on EPD ({})",
                                                          to_render->class_name(), fmt::ex_what());
                            try
                            {
                                display.deepsleep();
                            }
                            catch (...)
                            {
                                fmt::str_join(err,
                                              std::format("failed to activate EPD sleep mode ({})",
                                                          fmt::ex_what()));
                            }
                            logging::error("{}", err);

                            consec_failed_renders++;
                            retry_after =
                                retry_after.has_value() ? retry_after.value() * 2 : RETRY_AFTER_MIN;

                            if (auto alert = dynamic_pointer_cast<screen::TextAlert>(to_render))
                            {
                                // failed to render an alert - put it back at the front of the queue
                                std::lock_guard lock(epd_mtx);
                                alert_queue.push_front(std::move(alert));
                            }
                        }

                        if (final_render)
                            break;
                    }
                }
                catch (...)
                {
                    logging::error("EPD worker thread quit unexpectedly ({})", fmt::ex_what());
                }
            }
        } // namespace detail

        // Show a new screen (nothing happens if it's the same as the current one)
        inline void update_screen(std::shared_ptr<screen::Screen> screen) noexcept
        {
            try
            {
                std::lock_guard lock(detail::epd_mtx);

                // dedup the Screen - only trigger a render when the content has changed or a full
                // refresh is forced
                if (!detail::current_screen || !screen || *detail::current_screen != *screen ||
                    (screen->allow_partial_refresh !=
                     detail::current_screen->allow_partial_refresh))
                {
                    detail::current_screen = std::move(screen);
                    detail::screen_updated = true;
                    detail::epd_cv.notify_one(); // wake the worker thread
                }
            }
            catch (...)
            {
                logging::error("Failed to set EPD's screen ({})", fmt::ex_what());
            }
        }

        // Queue a new alert to be displayed
        inline void show_alert(std::string_view message,
                               std::chrono::milliseconds display_for = std::chrono::seconds{3},
                               bool override_all = false) noexcept
        {
            try
            {
                // create the TextAlert and add it to the queue

                auto alert = std::make_shared<screen::TextAlert>(
                    screen::TextAlert(std::string(message), display_for));

                {
                    std::lock_guard lock(detail::epd_mtx);

                    if (override_all)
                        detail::alert_queue.clear();

                    detail::alert_queue.push_back(std::move(alert));

                    // limit the queue's total size by dropping older alerts
                    while (detail::alert_queue.size() > detail::MAX_ALERT_ITEMS)
                    {
                        auto oldest = detail::alert_queue.front();
                        // make sure any queued full refresh gets done
                        detail::alert_queue.pop_front();
                        if (!oldest->allow_partial_refresh && !detail::alert_queue.empty())
                            detail::alert_queue.front()->allow_partial_refresh = false;
                    }
                }
                detail::epd_cv.notify_one(); // wake the worker thread
            }
            catch (...)
            {
                logging::error("Failed to queue EPD alert ({})", fmt::ex_what());
            }
        }

        inline void set_final_screen(std::shared_ptr<screen::Screen> screen) noexcept
        {
            try
            {
                screen->allow_partial_refresh = false;

                std::lock_guard lock(detail::epd_mtx);
                detail::final_screen = std::move(screen);
            }
            catch (...)
            {
                logging::error("Failed to set EPD's final_screen ({})", fmt::ex_what());
            }
        }

        inline void clear_final_screen() noexcept
        {
            try
            {
                set_final_screen(std::make_unique<screen::Blank>());
            }
            catch (...)
            {
                logging::error("Failed to clear EPD's final_screen ({})", fmt::ex_what());
            }
        }

        inline void reset_screens() noexcept
        {
            try
            {
                std::lock_guard lock(detail::epd_mtx);

                detail::current_screen.reset();
                detail::final_screen = std::make_shared<screen::Blank>();
                detail::alert_queue.clear();
            }
            catch (...)
            {
                logging::error("Failed to reset EPD's screens ({})", fmt::ex_what());
            }
        }

        template <std::derived_from<screen::Screen> S> void update_screen(S screen) noexcept
        {
            try
            {
                update_screen(std::make_shared<S>(std::move(screen)));
            }
            catch (...)
            {
                logging::error("Failed to set EPD's screen ({})", fmt::ex_what());
            }
        }

        template <std::derived_from<screen::Screen> S> void set_final_screen(S screen) noexcept
        {
            try
            {
                set_final_screen(std::make_shared<S>(std::move(screen)));
            }
            catch (...)
            {
                logging::error("Failed to set EPD's final_screen ({})", fmt::ex_what());
            }
        }

        inline void init() noexcept
        {
            try
            {
                std::lock_guard lock(detail::epd_mtx);

                try
                {
                    detail::display.init(io_config::EPD_SPI_BUS, io_config::EPD_SPI_CH,
                                         io_config::EPD_SPI_BAUD, io_config::GPIO_DEV_LABEL,
                                         io_config::EPD_BUSY, io_config::EPD_DC, io_config::EPD_RES,
                                         200, 200, io_config::EPD_ROTATION);
                }
                catch (...)
                {
                    throw std::runtime_error(
                        std::format("display initialization failed ({})", fmt::ex_what()));
                }

                try
                {
                    detail::epd_thread = std::thread(detail::worker_fn);
                }
                catch (...)
                {
                    throw std::runtime_error(
                        std::format("failed to start worker thread ({})", fmt::ex_what()));
                }

                // if there's a current_screen, tell the worker to immediately render upon startup
                // (otherwise the display will just retain whatever it was last showing until
                // main_worker updates it)
                detail::screen_updated = (detail::current_screen != nullptr);
            }
            catch (...)
            {
                logging::error("EPD initialization failed ({})", fmt::ex_what());
            }
        }

        inline void teardown() noexcept
        {
            bool abort = false;

            try
            {
                std::unique_lock lock(detail::epd_mtx);

                detail::teardown_requested = true;

                std::string err;

                if (detail::epd_thread.joinable())
                {
                    try
                    {
                        lock.unlock();
                        detail::epd_cv.notify_one();
                        detail::epd_thread.join();
                        lock.lock();
                    }
                    catch (...)
                    {
                        abort = true;
                        fmt::str_join(
                            err, std::format("failed to join worker thread ({})", fmt::ex_what()));
                    }
                }

                try
                {
                    if (!lock.owns_lock())
                        lock.lock();
                    detail::display.teardown(false);
                }
                catch (...)
                {
                    fmt::str_join(err, std::format("display teardown failed ({})", fmt::ex_what()));
                }

                if (!err.empty())
                    throw std::runtime_error(err);
            }
            catch (...)
            {
                logging::error("EPD teardown failed ({})", fmt::ex_what());
                if (abort)
                {
                    logging::error("Aborting PiPedal");
                    std::abort();
                }
            }
        }
    } // namespace epd
} // namespace pitar
