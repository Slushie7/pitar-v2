#pragma once
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>

#include "fmt.h"
#include "ioConfig.h"
#include "logging.h"

namespace pitar
{
    namespace config_file
    {
        namespace detail
        {
            constexpr int MAX_ANALOG_CONSEC_READINGS = 25;

            template <typename T> struct OptionBounds
            {
                std::optional<T> min = std::nullopt;
                std::optional<T> max = std::nullopt;

                std::string to_string() const
                {
                    const auto min_str = min.has_value() ? std::format("{}", min.value()) : "any";
                    const auto max_str = max.has_value() ? std::format("{}", max.value()) : "any";
                    return std::format("min={}, max={}", min_str, max_str);
                }
            };

            template <typename T> class ConfigOption
            {
                friend struct Config;
                friend struct ConfigLoader;

                T value;
                std::string_view name;
                std::string_view type_string;
                OptionBounds<T> bounds = {};

            public:
                ~ConfigOption() = default;

                constexpr const T& get() const noexcept
                {
                    return value;
                }

            private:
                constexpr explicit ConfigOption(T value_, std::string_view name_,
                                                std::string_view type_string_,
                                                OptionBounds<T> bounds_ = {})
                    : value(std::move(value_)), name(name_), type_string(type_string_),
                      bounds(bounds_)
                {
                }

                ConfigOption(const ConfigOption&) = default;
                ConfigOption& operator=(const ConfigOption&) = default;
                ConfigOption(ConfigOption&&) noexcept = default;
                ConfigOption& operator=(ConfigOption&&) noexcept = default;

                constexpr const std::string_view& get_name() const noexcept
                {
                    return name;
                }

                constexpr const std::string_view& get_type_string() const noexcept
                {
                    return type_string;
                }

                constexpr const OptionBounds<T>& get_bounds() const noexcept
                {
                    return bounds;
                }

                [[noreturn]] void throw_parse_error(std::string_view parsed_str,
                                                    const std::string_view err)
                {
                    throw std::invalid_argument(
                        std::format("failed to parse value \"{}\" as {} for option {} ({})",
                                    fmt::str_truncate(parsed_str, 20), type_string, name, err));
                }

                void set(T new_value)
                {
                    const auto& bnds = get_bounds();
                    if ((bnds.min.has_value() && new_value < bnds.min.value()) ||
                        (bnds.max.has_value() && new_value > bnds.max.value()))
                        throw std::invalid_argument(
                            std::format("value \"{}\" for {} is out of bounds ({})", new_value,
                                        name, bnds.to_string()));

                    value = std::move(new_value);
                }

                void load(std::string_view value_str)
                {
                    if constexpr (std::is_same_v<T, bool>)
                    {
                        // convert user_str to lowercase
                        std::string lowercase = std::string(value_str);
                        for (char& c : lowercase)
                            c = ::tolower((unsigned char)c);

                        T new_value;
                        if (lowercase == "true" || lowercase == "1" || lowercase == "yes")
                            new_value = true;
                        else if (lowercase == "false" || lowercase == "0" || lowercase == "no")
                            new_value = false;
                        else
                            throw_parse_error(value_str, "invalid input");

                        set(new_value);
                    }
                    else if constexpr (std::is_same_v<T, int>)
                    {
                        std::string_view digits = value_str; // preserve value_str for error logging

                        bool is_negative = false;
                        if (digits.starts_with('-'))
                        {
                            is_negative = true;
                            digits = digits.substr(1);
                        }

                        // extract the base and digits from value_str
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
                        std::int64_t new_value = 0;
                        auto [ptr, ec] = std::from_chars(first, last, new_value, base);

                        // handle any parsing errors
                        if (ec != std::errc{})
                        {
                            if (ec == std::errc::result_out_of_range)
                                throw_parse_error(value_str, "out of range");
                            throw_parse_error(value_str, "not a valid number");
                        }
                        if (ptr != last)
                            throw_parse_error(value_str, "not a valid number");

                        if (is_negative && new_value != std::numeric_limits<std::int64_t>::min())
                            new_value = -new_value;
                        if (!std::in_range<int>(new_value))
                            throw_parse_error(value_str, "out of range");

                        set(static_cast<int>(new_value));
                    }
                    else if constexpr (std::is_same_v<T, std::string>)
                        set(std::string(value_str));
                    else
                        static_assert(false, "ConfigOption::load lacks a handler for this type");
                }
            };

            struct Config
            {
                friend struct ConfigLoader;

#define OPTION(TYPE, NAME, DEFAULT, ...)                                                           \
    ConfigOption<TYPE> NAME{DEFAULT, #NAME, #TYPE, OptionBounds<TYPE>{__VA_ARGS__}};               \
    const TYPE& get_##NAME() const noexcept                                                        \
    {                                                                                              \
        return NAME.get();                                                                         \
    }

                OPTION(bool, pitar_enabled, true)
                OPTION(bool, enable_low_bat_shutdown, true)
                OPTION(int, low_bat_shutdown_threshold, 10, 0, 100)
                OPTION(int, shutdown_grace_period_s, 120, 0)
                OPTION(int, analog_ignore_low_bits, 4, 0, 11)
                OPTION(int, analog_consec_readings, 3, 0, MAX_ANALOG_CONSEC_READINGS)
                OPTION(bool, analog_needs_mode_held, true)
                // note: make sure any newly-added options are added to as_tuple() below
#undef OPTION

            private:
                auto as_tuple()
                {
                    return std::tie(pitar_enabled, enable_low_bat_shutdown,
                                    low_bat_shutdown_threshold, shutdown_grace_period_s,
                                    analog_ignore_low_bits, analog_consec_readings,
                                    analog_needs_mode_held);
                }
            };

        } // namespace detail
    } // namespace config_file

    // Pitar's global Config object
    inline config_file::detail::Config pitar_config;

    namespace config_file
    {
        namespace detail
        {
            struct ConfigLoader
            {
                // Try to load Pitar's config file. If the file cannot be read, Pitar's default
                // configuration is loaded. Bad lines are logged and skipped.
                static bool try_load_config() noexcept
                {
                    logging::DebugTimer dbg_timer;

                    Config new_config;
                    bool success = false;

                    try
                    {
                        // try to open the config file
                        std::ifstream file(io_config::CONFIG_PATH);
                        if (file)
                        {
                            logging::info("Loading Pitar config from {}",
                                          io_config::CONFIG_PATH.c_str());

                            // Find the first instance of c not preceded by a backslash. If an
                            // unescaped c cannot be found, returns string::npos
                            auto find_first_unescaped = [](const std::string& s, const char c) {
                                for (std::size_t i = 0; i < s.size(); ++i)
                                    if (s[i] == c && (i == 0 || s[i - 1] != '\\'))
                                        return i;
                                return std::string::npos;
                            };

                            auto strip_bom = [](std::string s) {
                                if (s.starts_with("\xEF\xBB\xBF"))
                                    s.erase(0, 3);
                                return s;
                            };

                            // Returns a copy of s with leading and trailing whitespace removed
                            auto trim = [](std::string s) {
                                constexpr const char* WHITESPACE = " \t\r";
                                s.erase(0, s.find_first_not_of(WHITESPACE));
                                s.erase(s.find_last_not_of(WHITESPACE) + 1);
                                return s;
                            };

                            auto strip_comments = [find_first_unescaped](std::string s) {
                                std::size_t comment_pos = find_first_unescaped(s, '#');
                                if (comment_pos != std::string::npos)
                                    s.erase(comment_pos);
                                return s;
                            };

                            // Returns a copy of s with the backslash removed from each "\#" and
                            // "\="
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

                            // start with default Config options
                            auto loaded_config = detail::Config{};
                            auto options = loaded_config.as_tuple();

                            // read and parse the config file line-by-line
                            bool first_line = true;
                            std::string line;
                            for (std::size_t line_num = 1; std::getline(file, line); ++line_num)
                            {
                                try
                                {
                                    // try to parse the current line: on error, log and continue

                                    // strip BOM from first line, if present
                                    if (first_line)
                                    {
                                        line = strip_bom(line);
                                        first_line = false;
                                    }

                                    // strip comments; trim leading/trailing whitespace
                                    line = strip_comments(line);
                                    line = trim(line);

                                    // ignore any empty/comment-only lines
                                    if (line.empty())
                                        continue;

                                    // split by '='

                                    std::size_t eq_pos = find_first_unescaped(line, '=');
                                    if (eq_pos == std::string::npos)
                                        throw std::invalid_argument(
                                            "invalid option format (must be of form \"x=y\")");

                                    // string before the '='
                                    auto opt_name = unescape(trim(line.substr(0, eq_pos)));
                                    // string after the '='
                                    auto value_str = unescape(trim(line.substr(eq_pos + 1)));

                                    bool unknown_key = true;
                                    // If the option's name matches, set unknown_key to false, try
                                    // to load the value into it, and return true. Returns false if
                                    // the option's name does not match.
                                    auto load_if_option = [&opt_name, &value_str,
                                                           &unknown_key](auto& opt) {
                                        if (opt.get_name() != opt_name)
                                            return false;
                                        unknown_key = false;
                                        opt.load(value_str);
                                        return true;
                                    };
                                    // try applying load_if_option to each of the Config's options
                                    // in succession; stopping if load_if_option returns true or
                                    // throws
                                    std::apply([&load_if_option](
                                                   auto&... opt) { (load_if_option(opt) || ...); },
                                               options);
                                    // load_if_option returned false for all options
                                    if (unknown_key)
                                        logging::warning(
                                            "Supplied option \"{}\" on line {} does not map to "
                                            "any existing option name - skipping",
                                            fmt::str_truncate(opt_name, 20), line_num);
                                }
                                catch (...)
                                {
                                    // skip the bad line - its setting keeps its default (or an
                                    // earlier valid value)
                                    logging::error("Config error on line {} ({}) - skipping it",
                                                   line_num, fmt::ex_what());
                                }
                            }

                            if (file.bad())
                                throw std::runtime_error("read error");

                            // successfully loaded Pitar config
                            new_config = std::move(loaded_config);
                            success = true;

                            dbg_timer.stop("success");
                        }
                        else
                        {
                            // config file doesn't exist, or failed to open
                            const int err = errno; // save original errno before filesystem::exists
                            if (!std::filesystem::exists(io_config::CONFIG_PATH))
                            {
                                dbg_timer.stop("no file");

                                success = true;
                                logging::info("No Pitar config file found at {} - using default "
                                              "configuration",
                                              io_config::CONFIG_PATH.c_str());
                            }
                            else
                                throw std::runtime_error(std::strerror(err));
                        }
                    }
                    catch (...)
                    {
                        dbg_timer.stop("failure");

                        logging::error(
                            "Failed to load config file at {} ({}) - using default configuration",
                            io_config::CONFIG_PATH.c_str(), fmt::ex_what());
                    }

                    pitar_config = std::move(new_config);
                    return success;
                }
            };
        } // namespace detail

        // Try to load Pitar's config file. If the file cannot be read, Pitar's default
        // configuration is loaded; a bad line is logged and skipped.
        inline bool try_load_config() noexcept
        {
            return detail::ConfigLoader::try_load_config();
        }
    } // namespace config_file
} // namespace pitar
