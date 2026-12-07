#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <format>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

#include "io/ioConfig.h"
#include "common/pitarLog.h"
#include "epd/pitarScreens.h"
#include "ssd1681/ssd1681.h"

#include "pitarEPD.h"

namespace pitar
{
    namespace epd
    {
        // module
        static void enable_fn(std::unique_lock<std::mutex>& lock);
        static void disable_fn(std::unique_lock<std::mutex>& lock);
        static void worker_fn();
        module::PitarModule& epd_module = *new module::PitarModule{
            "EPD", false, enable_fn, disable_fn, worker_fn,
        };

        static ssd1681::EPDDriver display;

        // displayed screens
        static std::shared_ptr<screen::Screen> current_screen;
        static std::deque<std::shared_ptr<screen::TextAlert>> alert_queue;
        static std::shared_ptr<screen::Screen> final_screen = std::make_shared<screen::Blank>();

        // flags
        static bool screen_updated = false;

        constexpr int MAX_PARTIALS = 5; // set to 0 to disable partial renders entirely
        constexpr int MAX_ALERT_ITEMS = 5;
        // worker loop will exit after this many failed renders in a row
        constexpr int MAX_CONSEC_FAILED_RENDERS = 8;
        // final render has this long to complete before worker aborts (to limit teardown time)
        constexpr std::chrono::milliseconds FINAL_TIMEOUT{3000};
        constexpr auto RETRY_AFTER_MIN = std::chrono::milliseconds{300};

        void update_screen(std::shared_ptr<screen::Screen> screen)
        {
            std::lock_guard lock(epd_module.mtx);

            // dedup the Screen - only trigger a render when the content has changed or a full
            // refresh is forced
            if (!current_screen || !screen || *current_screen != *screen ||
                (screen->allow_partial_refresh != current_screen->allow_partial_refresh))
            {
                current_screen = std::move(screen);
                screen_updated = true;
                epd_module.worker_cv.notify_one(); // wake the worker thread
            }
        }

        void show_alert(std::string_view message, std::chrono::milliseconds display_for,
                        bool override_all)
        {
            // create the TextAlert and add it to the queue

            auto alert = std::make_shared<screen::TextAlert>(
                screen::TextAlert(std::string(message), display_for));

            {
                std::lock_guard lock(epd_module.mtx);

                if (override_all)
                    alert_queue.clear();

                alert_queue.push_back(std::move(alert));

                // limit the queue's total size by dropping older alerts
                while (alert_queue.size() > MAX_ALERT_ITEMS)
                {
                    auto oldest = alert_queue.front();
                    // make sure any queued full refresh gets done
                    alert_queue.pop_front();
                    if (!oldest->allow_partial_refresh && !alert_queue.empty())
                        alert_queue.front()->allow_partial_refresh = false;
                }
            }
            epd_module.worker_cv.notify_one(); // wake the worker thread
        }

        void set_final_screen(std::shared_ptr<screen::Screen> screen)
        {
            screen->allow_partial_refresh = false;

            std::lock_guard lock(epd_module.mtx);
            final_screen = std::move(screen);
        }

        void clear_final_screen()
        {
            set_final_screen(screen::Blank());
        }

        void reset_screens()
        {
            std::lock_guard lock(epd_module.mtx);

            current_screen.reset();
            try
            {
                final_screen = std::make_shared<screen::Blank>();
            }
            catch (...)
            {
                throw std::runtime_error(
                    std::format("failed to clear final_screen ({})", logging::ex_what()));
            }
            alert_queue.clear();
        }

        void forget_current_screen()
        {
            std::lock_guard lock(epd_module.mtx);
            current_screen.reset();
        }

        static void worker_fn()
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
                    std::unique_lock lock(epd_module.mtx);

                    if (retry_after.has_value())
                        epd_module.worker_cv.wait_for(lock, retry_after.value(), [] {
                            return !display.is_initialized() || epd_module.worker_teardown();
                        });
                    else
                        epd_module.worker_cv.wait(lock, [&last_was_alert] {
                            return !display.is_initialized() || epd_module.worker_teardown() ||
                                   !alert_queue.empty() || screen_updated || last_was_alert;
                        });

                    if (!display.is_initialized())
                    {
                        logging::warning("Display is not initialized - exiting worker loop");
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
                        epd_module.worker_teardown(); // display the final screen before exiting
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
                    debug::print_debug("Rendering (partial={})", partial);

                    // fill the EPD's display buffer with to_render's content
                    to_render->paint_screen(display);

                    bool sleep_after;
                    {
                        // if another item is still waiting to render, don't put the EPD to
                        // sleep
                        std::lock_guard lock(epd_module.mtx);
                        sleep_after = final_render ||
                                      (alert_queue.empty() && !screen_updated && !render_is_alert);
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
                        std::unique_lock lock(epd::epd_module.mtx);
                        epd_module.worker_cv.wait_for(lock, alert->display_for, []() {
                            return epd_module.worker_teardown();
                        });
                        last_was_alert = true;
                    }

                    debug::print_debug("Rendered:\n  {}", to_render->to_string());
                }
                catch (...)
                {
                    // failed render

                    // tell the EPD to enter sleep mode and log the error
                    std::string err = std::format("failed to render {} on EPD ({})",
                                                  to_render->class_name(), logging::ex_what());
                    try
                    {
                        display.deepsleep();
                    }
                    catch (...)
                    {
                        logging::str_join(err, std::format("failed to activate EPD sleep mode ({})",
                                                           logging::ex_what()));
                    }
                    logging::error("{}", err);

                    consec_failed_renders++;
                    retry_after =
                        retry_after.has_value() ? retry_after.value() * 2 : RETRY_AFTER_MIN;

                    if (auto alert = dynamic_pointer_cast<screen::TextAlert>(to_render))
                    {
                        // failed to render an alert - put it back at the front of the queue
                        std::lock_guard lock(epd_module.mtx);
                        alert_queue.push_front(std::move(alert));
                    }
                }

                if (final_render)
                    break;
            }
        }

        static void enable_fn(std::unique_lock<std::mutex>&)
        {
            try
            {
                display.init(io_config::EPD_SPI_BUS, io_config::EPD_SPI_CH, io_config::EPD_SPI_BAUD,
                             io_config::GPIO_DEV_LABEL, io_config::EPD_BUSY, io_config::EPD_DC,
                             io_config::EPD_RES, io_config::EPD_WIDTH_PX, io_config::EPD_HEIGHT_PX,
                             io_config::EPD_ROTATION);
            }
            catch (...)
            {
                throw std::runtime_error(
                    std::format("display initialization failed ({})", logging::ex_what()));
            }

            // if there's a current_screen, tell the worker to immediately render upon startup
            // (otherwise the display will just retain whatever it was last showing until
            // main_worker updates it)
            screen_updated = (current_screen != nullptr);
        }

        static void disable_fn(std::unique_lock<std::mutex>&)
        {
            // note: main_worker is responsible for clearing pitarEPD's screens via
            // reset_screens() after it has been enabled, and forgets the current screen when it's
            // disabled. Since main_worker is the only module that directly uses pitarEPD via
            // update_screen(...), this design ensures that the screens stay correctly synchronized

            // tear down the display
            try
            {
                display.teardown(false);
            }
            catch (...)
            {
                throw std::runtime_error(
                    std::format("display teardown failed ({})", logging::ex_what()));
            }
        }
    } // namespace epd
} // namespace pitar
