#pragma once
#include <chrono>
#include <cstddef>
#include <format>
#include <iostream>
#include <source_location>
#include <string_view>
#include <type_traits>

#include "Lv2Log.hpp"

#include "common/fmt.h"

namespace pitar
{
    namespace logging
    {
#ifdef PITAR_DEBUG
        inline constexpr bool DEBUG_ENABLED = true;
#else
        inline constexpr bool DEBUG_ENABLED = false;
#endif

        namespace detail
        {
            // Wraps a format string together with the source location of the call site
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

            // Given a string, returns everything immediately after "/src/"
            inline constexpr std::string_view short_file_name(std::string_view file_name) noexcept
            {
                const size_t src = file_name.find("/src/");
                if (src == std::string_view::npos)
                    return file_name;
                return file_name.substr(src + 5);
            }

            // Returns a formatted file name, line number, and function name for the given
            // source_location. e.g. "common/logging.h:50 (location_str)"
            inline std::string location_str(std::source_location loc) noexcept
            {
                try
                {
                    return std::format("{}:{} ({})", short_file_name(loc.file_name()), loc.line(),
                                       fmt::short_fn(loc.function_name()));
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

            template <void (*LogFn)(const std::string&)> struct Lv2Logger
            {
                const bool show_debug_info; // show the file name, line, and fn name
                const bool debug_only;      // only print when PITAR_DEBUG is set

                explicit Lv2Logger(bool show_debug_info_, bool debug_only_)
                    : show_debug_info(show_debug_info_), debug_only(debug_only_)
                {
                }

                template <typename... Args>
                void operator()(detail::format_with_loc<std::type_identity_t<Args>...> log_fmt,
                                [[maybe_unused]] Args&&... args) const noexcept
                {
                    if (!debug_only || DEBUG_ENABLED)
                    {
                        try
                        {
                            if (show_debug_info)
                                LogFn(std::format(
                                    "Pitar [{}]: {}", detail::location_str(log_fmt.loc),
                                    std::format(log_fmt.fmt_str, std::forward<Args>(args)...)));
                            else
                                LogFn(std::format(
                                    "Pitar: {}",
                                    std::format(log_fmt.fmt_str, std::forward<Args>(args)...)));
                        }
                        catch (...)
                        {
                            detail::logging_error(log_fmt.loc);
                        }
                    }
                }
            };
        } // namespace detail

        inline detail::Lv2Logger<pipedal::Lv2Log::info> info(false, false);
        inline detail::Lv2Logger<pipedal::Lv2Log::warning> warning(false, false);
        inline detail::Lv2Logger<pipedal::Lv2Log::error> error(true, false);
        inline detail::Lv2Logger<pipedal::Lv2Log::info> debug(true, true);

        // If the PITAR_DEBUG flag is set, creates a simple timer that logs the time elapsed between
        // its creation and its stop() call. If `title` is empty, the calling function's name is
        // used instead.
        //
        // If PITAR_DEBUG is not set, the compiler should optimize this away.
        class DebugTimer
        {
            [[maybe_unused]] std::string_view title;
            [[maybe_unused]] std::chrono::steady_clock::time_point start;

        public:
            // If the PITAR_DEBUG flag is set, creates a simple timer that logs the time elapsed
            // between its creation and its stop() call. If `title` is empty, the calling function's
            // name is used instead.
            //
            // If PITAR_DEBUG is not set, the compiler should optimize this away.
            [[maybe_unused]] DebugTimer(
                std::string_view title_ = "",
                [[maybe_unused]] std::source_location loc = std::source_location::current())
            {
                if constexpr (DEBUG_ENABLED)
                {
                    title = title_.length() ? title_ : fmt::short_fn(loc);
                    start = std::chrono::steady_clock::now();
                }
            }

            // If the PITAR_DEBUG flag is set, logs the time elapsed between the DebugTimer's
            // creation and this call.
            //
            // If PITAR_DEBUG is not set, the compiler should optimize this away.
            [[maybe_unused]] void stop(std::string_view message = "") const
            {
                if constexpr (DEBUG_ENABLED)
                {
                    const auto dt = start - std::chrono::steady_clock::now();
                    const std::string prefix = message.length()
                                                   ? std::format("{} ({})", title, message)
                                                   : std::string(title);
                    if (dt < std::chrono::microseconds{1})
                        debug("{}: {}", prefix,
                              std::chrono::duration_cast<std::chrono::nanoseconds>(dt));
                    else if (dt < std::chrono::milliseconds{1})
                        debug("{}: {}", prefix,
                              std::chrono::duration_cast<std::chrono::microseconds>(dt));
                    else if (dt < std::chrono::seconds{1})
                        debug("{}: {}", prefix,
                              std::chrono::duration_cast<std::chrono::milliseconds>(dt));
                    else
                        debug("{}: {}", prefix,
                              std::chrono::duration_cast<std::chrono::seconds>(dt));
                }
            }
        };
    } // namespace logging
} // namespace pitar
