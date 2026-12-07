#pragma once
#include <chrono>
#include <concepts>
#include <memory>
#include <string_view>

#include "common/pitarModule.h"
#include "epd/pitarScreens.h"

namespace pitar
{
    namespace epd
    {
        extern module::PitarModule& epd_module;

        // Show a new screen (nothing happens if it's the same as the current one)
        void update_screen(std::shared_ptr<screen::Screen> screen);
        // Queue a new alert to be displayed
        void show_alert(std::string_view message,
                        std::chrono::milliseconds display_for = std::chrono::seconds{3},
                        bool override_all = false);
        void set_final_screen(std::shared_ptr<screen::Screen> screen);
        void clear_final_screen();
        void reset_screens();
        // Forget the current screen without drawing anything. Main calls it when it's disabled, so
        // EPD's next enable has no out-of-date screen to restore
        void forget_current_screen();

        template <std::derived_from<screen::Screen> S> void update_screen(S screen)
        {
            update_screen(std::make_shared<S>(std::move(screen)));
        }

        template <std::derived_from<screen::Screen> S> void set_final_screen(S screen)
        {
            set_final_screen(std::make_shared<S>(std::move(screen)));
        }
    } // namespace epd
} // namespace pitar
