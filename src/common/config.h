#pragma once

namespace pitar
{
    namespace config_file
    {
        struct Config
        {
            bool pitar_enabled = true;
            bool enable_low_bat_shutdown = true;
            int low_bat_shutdown_threshold = 10; // percent of charge remaining
            int shutdown_grace_period_s = 120;
            int analog_ignore_low_bits = 4;
            int analog_consec_readings = 3;
            bool analog_needs_mode_held = true;

#define OPTION_GETTER(opt)                                                                         \
    decltype(opt) get_##opt() const noexcept                                                       \
    {                                                                                              \
        return opt;                                                                                \
    }

            OPTION_GETTER(pitar_enabled);
            OPTION_GETTER(enable_low_bat_shutdown);
            OPTION_GETTER(low_bat_shutdown_threshold);
            OPTION_GETTER(shutdown_grace_period_s);
            OPTION_GETTER(analog_ignore_low_bits);
            OPTION_GETTER(analog_consec_readings);
            OPTION_GETTER(analog_needs_mode_held);

#undef OPTION_GETTER
        };

        // Try to load Pitar's config file. If the file cannot be read, Pitar's default
        // configuration is loaded; a bad line is logged and skipped.
        Config try_load_config() noexcept;
    } // namespace config_file
} // namespace pitar
