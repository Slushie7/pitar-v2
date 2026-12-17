#pragma once
#include <chrono>
#include <cstddef>
#include <format>
#include <optional>
#include <source_location>
#include <string_view>

namespace pitar
{
    namespace fmt
    {
#ifdef PITAR_DEBUG
        inline constexpr bool DEBUG = true;
#else
        inline constexpr bool DEBUG = false;
#endif

        inline std::chrono::seconds to_sec(auto duration)
        {
            return std::chrono::duration_cast<std::chrono::seconds>(duration);
        }

        inline std::chrono::milliseconds to_ms(auto duration)
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(duration);
        }

        template <typename T>
        inline std::string val_or_alt(const std::optional<T>& val, std::string_view alt = "unknown")
        {
            if (!val.has_value())
                return std::string(alt);
            return std::format("{}", val.value());
        }

        inline constexpr void str_join(std::string& err_accumulator, std::string_view err,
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

        inline constexpr std::string str_truncate(std::string_view s, std::size_t max_len)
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
