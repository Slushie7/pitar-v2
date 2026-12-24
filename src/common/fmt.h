#pragma once
#include <algorithm>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <source_location>
#include <stdexcept>
#include <string_view>

namespace pitar
{
    namespace fmt
    {
        namespace detail
        {
            template <typename T> struct DurationConv
            {
                constexpr T operator()(auto duration) noexcept
                {
                    return std::chrono::duration_cast<T>(duration);
                }

                constexpr T operator()(std::integral auto count) noexcept
                {
                    return T{count};
                }
            };
        } // namespace detail

        inline detail::DurationConv<std::chrono::seconds> to_sec;
        inline detail::DurationConv<std::chrono::milliseconds> to_ms;
        inline detail::DurationConv<std::chrono::microseconds> to_us;
        inline detail::DurationConv<std::chrono::nanoseconds> to_ns;

        inline constexpr void str_join(std::string& dest, std::string_view msg,
                                       std::string_view sep = "; ")
        {
            if (msg.empty())
                // nothing to add
                return;

            if (dest.size())
            {
                // append to existing string
                dest.reserve(dest.size() + sep.size() + msg.size());
                dest.append(sep);
                dest.append(msg);
            }
            else
                dest = std::string(msg);
        }

        inline constexpr std::string str_truncate(std::string_view s, std::size_t max_len)
        {
            if (max_len < 3)
                throw std::logic_error("max_len must be >= 3");

            std::string truncated = std::string(s);

            // max length including ellipsis
            if (truncated.length() > max_len)
            {
                // truncate and add ellipsis
                truncated.resize(std::max(static_cast<std::size_t>(0), max_len - 3));
                truncated += "...";
            }

            return truncated;
        }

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

        // Trims full function signature down to just the qualified function name
        inline constexpr std::string_view short_fn(
            std::source_location loc = std::source_location::current()) noexcept
        {
            return short_fn(loc.function_name());
        }
    } // namespace fmt
} // namespace pitar
