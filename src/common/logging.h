#pragma once
#include "Lv2Log.hpp"
#include "common/fmt.h"
#include <cstddef>
#include <format>
#include <iostream>
#include <source_location>
#include <string_view>
#include <type_traits>

namespace pitar
{
    namespace logging
    {
        namespace detail
        {
            // Wraps a format string together with the source location of the call site.
            // The converting constructor is what captures the location - default arguments
            // are evaluated at the point of call, which is the whole trick.
            template <typename... Args> struct format_with_loc
            {
                std::format_string<Args...> fmt_str;
                std::source_location loc;

                template <typename T>
                consteval format_with_loc(const T& s,
                                          std::source_location l = std::source_location::current())
                    : fmt_str(s), loc(l)
                {
                }
            };

            // Trims full function signature down to just the qualified function name
            inline constexpr std::string_view short_fn(std::string_view sig) noexcept
            {
                // extract everything up to the first parenthesis
                const size_t paren = sig.find('(');
                if (paren == std::string_view::npos)
                    return sig;
                sig = sig.substr(0, paren);
                // extract everything after the return type
                const size_t space = sig.rfind(' ');
                if (space == std::string_view::npos)
                    return sig;
                return sig.substr(space + 1);
            }

            inline constexpr std::string_view short_file_name(std::string_view file_name) noexcept
            {
                const size_t src = file_name.find("/src/");
                if (src == std::string_view::npos)
                    return file_name;
                return file_name.substr(src + 5);
            }

            inline std::string location_str(std::source_location loc) noexcept
            {
                try
                {
                    return std::format("{}:{} ({})", short_file_name(loc.file_name()), loc.line(),
                                       short_fn(loc.function_name()));
                }
                catch (...)
                {
                    std::cerr << "string allocation failure in logging::location_str" << std::endl;
                    return {};
                }
            }

            inline void logging_error(
                std::source_location loc = std::source_location::current()) noexcept
            {
                std::cerr << "Pitar [" << detail::location_str(loc) << "]: Logging error ("
                          << fmt::ex_what() << ")\n";
            }
        } // namespace detail

        template <typename... Args>
        inline void info(detail::format_with_loc<std::type_identity_t<Args>...> log_fmt,
                         Args&&... args) noexcept
        {
            try
            {
                pipedal::Lv2Log::info(std::format(
                    "Pitar: {}", std::format(log_fmt.fmt_str, std::forward<Args>(args)...)));
            }
            catch (...)
            {
                detail::logging_error(log_fmt.loc);
            }
        }

        template <typename... Args>
        inline void warning(detail::format_with_loc<std::type_identity_t<Args>...> log_fmt,
                            Args&&... args) noexcept
        {
            try
            {
                pipedal::Lv2Log::warning(std::format(
                    "Pitar: {}", std::format(log_fmt.fmt_str, std::forward<Args>(args)...)));
            }
            catch (...)
            {
                detail::logging_error(log_fmt.loc);
            }
        }

        template <typename... Args>
        inline void error(detail::format_with_loc<std::type_identity_t<Args>...> log_fmt,
                          Args&&... args) noexcept
        {
            try
            {
                pipedal::Lv2Log::error("Pitar [{}]: {}", detail::location_str(log_fmt.loc),
                                       std::format(log_fmt.fmt_str, std::forward<Args>(args)...));
            }
            catch (...)
            {
                detail::logging_error(log_fmt.loc);
            }
        }

        template <typename... Args>
        inline void debug(detail::format_with_loc<std::type_identity_t<Args>...> log_fmt,
                          Args&&... args) noexcept
        {
            if (fmt::DEBUG)
            {
                try
                {
                    pipedal::Lv2Log::info(
                        "Pitar [{}]: {}", detail::location_str(log_fmt.loc),
                        std::format(log_fmt.fmt_str, std::forward<Args>(args)...));
                }
                catch (...)
                {
                    detail::logging_error(log_fmt.loc);
                }
            }
        }
    } // namespace logging
} // namespace pitar
