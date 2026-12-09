#pragma once
#include <chrono>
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
            constexpr std::string_view short_fn(std::string_view sig) noexcept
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

            constexpr std::string_view short_file_name(std::string_view file_name) noexcept
            {
                const size_t src = file_name.find("/src/");
                if (src == std::string_view::npos)
                    return file_name;
                return file_name.substr(src + 5);
            }

            inline std::string location_str(
                std::source_location loc = std::source_location::current()) noexcept
            {
                try
                {
                    return std::format("{}:{} ({})", short_file_name(loc.file_name()), loc.line(),
                                       short_fn(loc.function_name()));
                }
                catch (...)
                {
                    std::fputs("Pitar: String allocation failure in logging::location_str", stderr);
                    return {};
                }
            }
        } // namespace detail

        enum class LogLevel
        {
            Info,
            Warning,
            Error
        };

        // If the PITAR_DEBUG compiler flag is set, writes msg to stdout, prefixed with the
        // calling function and line. Otherwise, this is a no-op.
        template <typename... Args>
        void print_debug(
            [[maybe_unused]] detail::format_with_loc<std::type_identity_t<Args>...> fmt,
            [[maybe_unused]] Args&&... args) noexcept
        {
#ifdef PITAR_DEBUG
            std::cout << "Pitar [" << location_str(fmt.loc)
                      << "]: Debug: " << std::format(fmt.fmt, std::forward<Args>(args)...)
                      << std::endl;
#endif
        }

        inline void print_location(
            [[maybe_unused]] std::source_location loc = std::source_location::current()) noexcept
        {
            std::cout << detail::location_str(loc) << std::endl;
        }

        std::chrono::steady_clock::time_point tick(std::chrono::steady_clock::time_point now,
                                                   bool force = false) noexcept;
        std::chrono::steady_clock::time_point drain_logs(
            std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) noexcept;

        namespace detail
        {
            extern void report(LogLevel level, std::string_view msg,
                               std::source_location loc) noexcept;

            template <LogLevel Level> struct Logger
            {
                template <typename... Args>
                void operator()(detail::format_with_loc<std::type_identity_t<Args>...> log_fmt,
                                Args&&... args) const noexcept
                {
                    try
                    {
                        report(Level, std::format(log_fmt.fmt_str, std::forward<Args>(args)...),
                               log_fmt.loc);
                    }
                    catch (...)
                    {
                        report(Level, "<log formatting failed>", log_fmt.loc);
                    }
                }
            };
        } // namespace detail

        inline constexpr detail::Logger<LogLevel::Info> info{};
        inline constexpr detail::Logger<LogLevel::Warning> warning{};
        inline constexpr detail::Logger<LogLevel::Error> error{};
    } // namespace logging
} // namespace pitar
