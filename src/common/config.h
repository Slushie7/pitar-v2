#pragma once
#include <array>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <variant>

#include "fmt.h"
#include "ioConfig.h"
#include "logging.h"

namespace pitar
{
    namespace config
    {
        namespace detail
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

            inline Config current_config;

            constexpr int MAX_ANALOG_CONSEC_READINGS = 25;

            struct OptionBounds
            {
                std::optional<int> min = std::nullopt;
                std::optional<int> max = std::nullopt;
            };

            class ConfigOption
            {
                using OptionType = std::variant<bool* const, int* const, std::string* const>;

                std::string name;
                OptionType option;
                std::optional<OptionBounds> bounds;

                std::string type_string()
                {
                    return std::visit(overloaded{
                                          [](bool* const) { return "boolean"; },
                                          [](int* const) { return "integer"; },
                                          [](std::string* const) { return "string"; },
                                      },
                                      option);
                }

                [[noreturn]] void throw_parse_error(std::string_view user_str,
                                                    const std::string& err)
                {
                    throw std::invalid_argument(
                        std::format("failed to parse value \"{}\" as {} for option {} ({})",
                                    fmt::str_truncate(user_str, 20), type_string(), name, err));
                }

                bool parse_bool(std::string_view user_str)
                {
                    // convert user_str to lowercase
                    std::string lowercase = std::string(user_str);
                    for (char& c : lowercase)
                        c = ::tolower((unsigned char)c);

                    if (lowercase == "true" || lowercase == "1" || lowercase == "yes")
                        return true;
                    if (lowercase == "false" || lowercase == "0" || lowercase == "no")
                        return false;

                    throw_parse_error(user_str, "invalid input");
                }

                int parse_int(std::string_view user_str)
                {
                    // digits without any 0b/0x prefix (error messages show user_str, as written)
                    std::string_view digits = user_str;
                    int base;
                    if (digits.starts_with("0b") || digits.starts_with("0B"))
                    {
                        base = 2;
                        digits = digits.substr(2);
                    }
                    else if (digits.starts_with("0x") || digits.starts_with("0X"))
                    {
                        base = 16;
                        digits = digits.substr(2);
                    }
                    else
                        base = 10;

                    const char* first = digits.data();
                    const char* last = digits.data() + digits.size();
                    int parsed = 0;
                    auto [ptr, ec] = std::from_chars(first, last, parsed, base);

                    // handle any parsing errors
                    if (ec != std::errc{})
                    {
                        if (ec == std::errc::result_out_of_range)
                            throw_parse_error(user_str, "out of range");
                        throw_parse_error(user_str, "not a valid number");
                    }
                    if (ptr != last)
                        throw_parse_error(user_str, "not a valid number");

                    return parsed;
                }

            public:
                ConfigOption(std::string name_, OptionType option_,
                             std::optional<OptionBounds> bounds_ = std::nullopt)
                    : name(name_), option(option_), bounds(bounds_)
                {
                }

                const std::string& get_name()
                {
                    return name;
                }

                template <class... Ts> struct overloaded : Ts...
                {
                    using Ts::operator()...;
                };

                void load_value(const std::string& user_str)
                {
                    auto parsed_str = std::visit(
                        overloaded{
                            [&user_str, this](bool* const opt_p) {
                                *opt_p = parse_bool(user_str);
                                return std::format("{}", *opt_p);
                            },
                            [&user_str, this](int* const opt_p) {
                                int user_val = parse_int(user_str);

                                // bounds checks
                                if (bounds && ((bounds->min && user_val < *bounds->min) ||
                                               (bounds->max && user_val > *bounds->max)))
                                {
                                    if (bounds->min && bounds->max)
                                        throw std::invalid_argument(std::format(
                                            "supplied value {} for {} is out of bounds (min={}, "
                                            "max={})",
                                            user_val, name, *bounds->min, *bounds->max));
                                    else if (bounds->min)
                                        throw std::invalid_argument(std::format(
                                            "supplied value {} for {} is out of bounds (min={})",
                                            user_val, name, *bounds->min));
                                    else // (bounds->max)
                                        throw std::invalid_argument(std::format(
                                            "supplied value {} for {} is out of bounds (max={})",
                                            user_val, name, *bounds->max));
                                }
                                *opt_p = user_val;
                                return std::format("{}", *opt_p);
                            },
                            [&user_str](std::string* const opt_p) {
                                *opt_p = user_str;
                                return *opt_p;
                            },
                        },
                        option);

                    logging::info("{} = {}", name, parsed_str);
                }
            };

            template <std::size_t N>
            std::unordered_map<std::string, ConfigOption> index_by_name(
                std::array<ConfigOption, N> config_options_array)
            {
                std::unordered_map<std::string, ConfigOption> map;
                map.reserve(N);
                for (ConfigOption& config_option : config_options_array)
                {
                    [[maybe_unused]] auto [it, inserted] =
                        map.try_emplace(config_option.get_name(), std::move(config_option));
                    assert(inserted && "duplicate name");
                }
                return map;
            }

            inline std::unordered_map<std::string, ConfigOption> create_config_map(Config& config)
            {
                return index_by_name(std::to_array<ConfigOption>({
                    ConfigOption{"pitar_enabled", &config.pitar_enabled},
                    ConfigOption{"enable_low_bat_shutdown", &config.enable_low_bat_shutdown},
                    ConfigOption{"low_bat_shutdown_threshold", &config.low_bat_shutdown_threshold,
                                 OptionBounds{0, 100}},
                    ConfigOption{"shutdown_grace_period_s", &config.shutdown_grace_period_s,
                                 OptionBounds{0}},
                    ConfigOption{"analog_ignore_low_bits", &config.analog_ignore_low_bits,
                                 OptionBounds{0, 11}},
                    // each reading takes one GPIO loop (25 ms), so more than this makes the pot
                    // sluggish
                    ConfigOption{"analog_consec_readings", &config.analog_consec_readings,
                                 OptionBounds{0, MAX_ANALOG_CONSEC_READINGS}},
                    ConfigOption{"analog_needs_mode_held", &config.analog_needs_mode_held},
                }));
            }
        } // namespace detail

        // Try to load Pitar's config file. If the file cannot be read, Pitar's default
        // configuration is loaded; a bad line is logged and skipped.
        inline void try_load_config() noexcept
        {
            detail::Config new_config;

            // try to load and apply config options from the config file
            try
            {
                // try to open the config file
                std::ifstream file(io_config::CONFIG_PATH);
                if (file)
                {
                    logging::info("Loading Pitar config from {}", io_config::CONFIG_PATH.c_str());

                    // Find the first instance of c not preceded by a backslash. If an unescaped c
                    // cannot be found, returns string::npos
                    auto find_first_unescaped = [](const std::string& s, const char c) {
                        for (std::size_t i = 0; i < s.size(); ++i)
                            if (s[i] == c && (i == 0 || s[i - 1] != '\\'))
                                return i;
                        return std::string::npos;
                    };

                    // Returns a copy of s with leading and trailing whitespace removed
                    auto trim = [](std::string s) {
                        constexpr const char* WHITESPACE = " \t\r";
                        s.erase(0, s.find_first_not_of(WHITESPACE));
                        s.erase(s.find_last_not_of(WHITESPACE) + 1);
                        return s;
                    };

                    // Returns a copy of s with the backslash removed from each "\#" and "\="
                    auto unescape = [](const std::string& s) {
                        std::string out;
                        out.reserve(s.size());
                        for (std::size_t i = 0; i < s.size(); ++i)
                        {
                            if (s[i] == '\\' && i + 1 < s.size() &&
                                (s[i + 1] == '#' || s[i + 1] == '='))
                                continue;
                            out += s[i];
                        }
                        return out;
                    };

                    // start with default config options
                    auto loaded_config = detail::Config{};
                    // map option names to PitarConfig member variables
                    auto options_map = create_config_map(loaded_config);

                    // read and parse the config file line-by-line
                    std::string line;
                    for (std::size_t line_num = 1; std::getline(file, line); ++line_num)
                    {
                        try
                        {
                            // strip any comments
                            if (std::size_t comment_pos = find_first_unescaped(line, '#');
                                comment_pos != std::string::npos)
                                line.erase(comment_pos);

                            // trim any leading/trailing whitespace
                            line = trim(line);

                            // ignore any empty/comment-only lines
                            if (line.empty())
                                continue;

                            // split by '='
                            std::size_t eq_pos = find_first_unescaped(line, '=');
                            if (eq_pos == std::string::npos)
                                throw std::invalid_argument(
                                    "invalid option format (must be of form \"x=y\")");

                            auto opt_name = unescape(trim(line.substr(0, eq_pos)));
                            auto value_str = unescape(trim(line.substr(eq_pos + 1)));

                            if (auto it = options_map.find(opt_name); it != options_map.end())
                            {
                                auto& option = it->second;
                                option.load_value(value_str);
                            }
                            else
                            {
                                logging::warning(
                                    "Supplied option \"{}\" on line {} does not map to "
                                    "any existing option name - skipping",
                                    fmt::str_truncate(opt_name, 20), line_num);
                            }
                        }
                        catch (...)
                        {
                            // skip the bad line - its setting keeps its default (or an earlier
                            // valid value)
                            logging::error("Config error on line {} ({}) - skipping it", line_num,
                                           fmt::ex_what());
                        }
                    }

                    // successfully loaded Pitar config
                    new_config = std::move(loaded_config);
                }
                else
                {
                    // config file doesn't exis
                    const int err = errno; // save before any other call
                    if (!std::filesystem::exists(io_config::CONFIG_PATH))
                        logging::info(
                            "No Pitar config file found at {} - using default configuration",
                            io_config::CONFIG_PATH.c_str());
                    else
                        logging::error("Failed to read Pitar config file at {} - using default "
                                       "configuration ({})",
                                       io_config::CONFIG_PATH.c_str(), std::strerror(err));
                }
            }
            catch (...)
            {
                logging::error(
                    "Failed to parse config file at {} ({}) - using default configuration",
                    io_config::CONFIG_PATH.c_str(), fmt::ex_what());
            }

            detail::current_config = new_config;
        }

#define GLOBAL_OPTION_GETTER(opt)                                                                  \
    inline decltype(detail::Config::opt) get_##opt() noexcept                                      \
    {                                                                                              \
        return detail::current_config.opt;                                                         \
    }

        GLOBAL_OPTION_GETTER(pitar_enabled);
        GLOBAL_OPTION_GETTER(enable_low_bat_shutdown);
        GLOBAL_OPTION_GETTER(low_bat_shutdown_threshold);
        GLOBAL_OPTION_GETTER(shutdown_grace_period_s);
        GLOBAL_OPTION_GETTER(analog_ignore_low_bits);
        GLOBAL_OPTION_GETTER(analog_consec_readings);
        GLOBAL_OPTION_GETTER(analog_needs_mode_held);
#undef GLOBAL_OPTION_GETTER

    } // namespace config
} // namespace pitar
