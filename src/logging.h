#pragma once
#include <chrono>
#include <cstddef>
#include <format>
#include <iostream>
#include <optional>
#include <source_location>
#include <string_view>
#include <type_traits>

namespace pitar
{
    inline std::chrono::seconds to_sec(auto duration)
    {
        return std::chrono::duration_cast<std::chrono::seconds>(duration);
    }

    inline std::chrono::milliseconds to_ms(auto duration)
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(duration);
    }

    template <typename T>
    std::string val_or_alt(const std::optional<T>& val, std::string_view alt = "unknown")
    {
        if (!val.has_value())
            return std::string(alt);
        return std::format("{}", val.value());
    }

    inline void str_join(std::string& err_accumulator, std::string_view err,
                         std::string_view sep = "; ")
    {
        if (err.empty())
            // nothing to add to err
            return;

        if (!err_accumulator.empty())
            err_accumulator = std::format("{}{}{}", err_accumulator, sep, err);
        else
            err_accumulator = std::string(err);
    }

    inline std::string str_truncate(std::string_view s, std::size_t max_len)
    {
        std::string truncated = std::string(s);

        // max length including ellipsis
        if (truncated.length() > max_len)
        {
            // truncate and add ellipsis
            const auto dots = std::min(max_len, std::size_t{3});
            truncated.resize(max_len - dots);
            truncated.append(dots, '.');
        }

        return truncated;
    }

    namespace logging
    {
        namespace detail
        {
            // Wraps a format string together with the source location of the call site.
            // The converting constructor is what captures the location - default arguments
            // are evaluated at the point of call, which is the whole trick.
            template <typename... Args> struct fmt_with_loc
            {
                std::format_string<Args...> fmt;
                std::source_location loc;

                template <typename T>
                consteval fmt_with_loc(const T& s,
                                       std::source_location l = std::source_location::current())
                    : fmt(s), loc(l)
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

        // Returns the message of the exception currently being handled.
        // Only call from inside a catch block. The returned pointer is valid until that catch block
        // exits.
        inline const char* ex_what() noexcept
        {
            try
            {
                throw;
            }
            catch (const std::exception& e)
            {
                return e.what();
            }
            catch (const std::exception* e)
            {
                return e ? e->what() : "unknown error";
            }
            catch (...)
            {
                return "unknown error";
            }
        }

        inline void print_location(
            [[maybe_unused]] std::source_location loc = std::source_location::current()) noexcept
        {
            std::cout << detail::location_str(loc) << std::endl;
        }

        std::chrono::steady_clock::time_point process_logs(bool force = false) noexcept;
        std::chrono::steady_clock::time_point drain_logs() noexcept;
        extern void report(LogLevel level, std::string_view msg, std::source_location loc) noexcept;

        namespace detail
        {
            template <LogLevel Level> struct Logger
            {
                template <typename... Args>
                void operator()(detail::fmt_with_loc<std::type_identity_t<Args>...> fmt,
                                Args&&... args) const noexcept
                {
                    try
                    {
                        report(Level, std::format(fmt.fmt, std::forward<Args>(args)...), fmt.loc);
                    }
                    catch (...)
                    {
                        report(Level, "<log formatting failed>", fmt.loc);
                    }
                }
            };
        } // namespace detail

        inline constexpr detail::Logger<LogLevel::Info> info{};
        inline constexpr detail::Logger<LogLevel::Warning> warning{};
        inline constexpr detail::Logger<LogLevel::Error> error{};
    } // namespace logging
} // namespace pitar
