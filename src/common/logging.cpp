#include <algorithm>
#include <chrono>
#include <iostream>
#include <mutex>
#include <optional>
#include <ostream>
#include <source_location>
#include <unordered_map>

#include "fmt.h"
#include "logging.h"

namespace pitar
{
    namespace logging
    {
        static void logging_error(const std::source_location& loc) noexcept
        {
            std::cerr << "Pitar [" << detail::location_str(loc) << "]: Logging error ("
                      << fmt::ex_what() << ")\n";
        }

        class LogEntry
        {
            friend struct LogEntryHash;

            LogLevel level;
            std::string msg;
            std::source_location loc;
            mutable std::optional<std::size_t> cached_hash = std::nullopt;

        public:
            LogEntry(LogLevel level_, const std::string& msg_,
                     const std::source_location& loc_ = std::source_location::current())
                : level(level_), msg(msg_), loc(loc_)
            {
            }

            bool operator==(const LogEntry& other) const
            {
                if (cached_hash.has_value() && other.cached_hash.has_value() &&
                    (cached_hash.value() != other.cached_hash.value()))
                    // fast path - hashes differ->LogEntries can't be equal
                    return false;

                // compare file names by content, as LogEntryHash hashes them
                return (other.level == level && other.msg == msg &&
                        std::string_view(other.loc.file_name()) == loc.file_name() &&
                        other.loc.line() == loc.line());
            }

            LogLevel get_level() const
            {
                return level;
            }

            const std::string& get_msg() const
            {
                return msg;
            }

            const std::source_location& get_loc() const
            {
                return loc;
            }
        };

        struct LogEntryHash
        {
            std::size_t operator()(const LogEntry& log_entry) const noexcept
            {
                if (log_entry.cached_hash.has_value())
                    return log_entry.cached_hash.value();

                auto hash_combine = [](std::size_t a, std::size_t b) {
                    return a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6) + (a >> 2));
                };

                std::size_t h1 = std::hash<LogLevel>{}(log_entry.level);
                std::size_t h2 = std::hash<std::string>{}(log_entry.msg);
                std::size_t h3 = std::hash<std::string>{}(log_entry.loc.file_name());
                std::size_t h4 = std::hash<std::size_t>{}(log_entry.loc.line());

                log_entry.cached_hash = hash_combine(h1, hash_combine(h2, hash_combine(h3, h4)));
                return log_entry.cached_hash.value();
            }
        };

        static void log(const LogEntry& entry, bool flush) noexcept
        {
            try
            {
                switch (entry.get_level())
                {
                case LogLevel::Info:
                    std::cout << std::format("Info: {}\n", entry.get_msg());
                    break;
                case LogLevel::Warning:
                    std::cout << std::format("Warning: {}\n", entry.get_msg());
                    break;
                case LogLevel::Error:
                    std::cout << std::format(
                        "Error [{}]: {}\n", detail::location_str(entry.get_loc()), entry.get_msg());
                    break;
                case LogLevel::Debug:
                    if (fmt::DEBUG)
                        std::cout << std::format("Debug [{}]: {}\n",
                                                 detail::location_str(entry.get_loc()),
                                                 entry.get_msg());
                    break;
                }
            }
            catch (...)
            {
                logging_error(entry.get_loc());
                flush = true;
            }

            if (flush)
                std::cout << std::flush;
        }

        constexpr auto BASE_SUPPRESSION_PERIOD = std::chrono::seconds(5);
        constexpr auto MAX_SUPPRESSION_PERIOD = std::chrono::seconds(60);

        struct LogEntryMeta
        {
            std::chrono::steady_clock::time_point last_reported;
            unsigned long suppressed_err_count = 0;
            std::chrono::seconds suppression_period = BASE_SUPPRESSION_PERIOD;
        };

        // leaked like the TimerManager, so a drain ISR during static destruction can't touch
        // destroyed objects
        static std::mutex& get_log_mtx()
        {
            static auto& log_mtx = *new std::mutex;
            return log_mtx;
        }

        static std::unordered_map<LogEntry, LogEntryMeta, LogEntryHash>& get_logs()
        {
            static auto& logs = *new std::unordered_map<LogEntry, LogEntryMeta, LogEntryHash>;
            return logs;
        }

        std::chrono::steady_clock::time_point tick(std::chrono::steady_clock::time_point now,
                                                   bool force) noexcept
        {
            auto next_check = std::chrono::steady_clock::time_point::max();

            auto& logs = get_logs();
            std::unique_lock lock(get_log_mtx());

            auto log_if_suppressed =
                [&now](const LogEntry& entry, const LogEntryMeta& meta,
                       std::optional<std::chrono::seconds> s_since_last_logged = std::nullopt) {
                    if (meta.suppressed_err_count)
                    {
                        auto msg = std::format(
                            "{} (repeated {} more times in the last {})", entry.get_msg(),
                            meta.suppressed_err_count,
                            s_since_last_logged.value_or(fmt::to_sec(now - meta.last_reported)));
                        log(LogEntry{entry.get_level(), std::move(msg), entry.get_loc()}, false);
                        return true;
                    }
                    return false;
                };

            if (force)
            {
                // forced flush of the log queue
                // log any currently-suppressed entries, clear the queue, and return
                for (auto& [entry, meta] : logs)
                {
                    try
                    {
                        log_if_suppressed(entry, meta);
                    }
                    catch (...)
                    {
                        log(LogEntry{LogLevel::Error, "Failed to log LogEntry (unknown error)"},
                            false);
                    }
                }

                logs.clear();
            }
            else
            {
                auto force_drain = [&lock](std::string_view why = "",
                                           std::source_location loc =
                                               std::source_location::current()) {
                    if (lock.owns_lock())
                        lock.unlock();
                    if (!why.empty())
                        logging_error(loc);
                    return drain_logs();
                };

                try
                {
                    for (auto it = logs.begin(); it != logs.end();)
                    {
                        auto& [entry, meta] = *it;

                        auto s_since_last_logged = fmt::to_sec(now - meta.last_reported);

                        if (s_since_last_logged >= meta.suppression_period)
                        {
                            // LogEntry's suppression period has ended

                            if (log_if_suppressed(entry, meta, s_since_last_logged))
                            {
                                // suppressed entry was logged (suppressed at least once)
                                meta.last_reported = now;
                                meta.suppressed_err_count = 0;
                                meta.suppression_period =
                                    std::min(meta.suppression_period * 2, MAX_SUPPRESSION_PERIOD);
                                next_check = std::min(next_check, now + meta.suppression_period);
                                ++it;
                            }
                            else
                            {
                                // entry's suppression time expired with no new triggerings - remove
                                // its LogEntry
                                it = logs.erase(it);
                                continue;
                            }
                        }
                        else
                        {
                            // entry isn't ready to log yet - update our next_check trigger point
                            next_check =
                                std::min(next_check, meta.last_reported + meta.suppression_period);
                            ++it;
                        }
                    }
                }
                catch (...)
                {
                    next_check = force_drain(fmt::ex_what());
                }
            }

            std::cout << std::flush;

            return next_check;
        }

        std::chrono::steady_clock::time_point drain_logs(
            std::chrono::steady_clock::time_point now) noexcept
        {
            return tick(now, true);
        }

        namespace detail
        {
            void report(LogLevel level, std::string_view msg, std::source_location loc) noexcept
            {
                try
                {
                    LogEntry entry{level, std::string(msg), loc};

                    std::lock_guard lock(get_log_mtx());

                    try
                    {
                        auto& logs = get_logs();

                        if (entry.get_level() == LogLevel::Info)
                            // don't suppress Info-level logs
                            return log(entry, true);

                        auto it = logs.find(entry);
                        if (it != logs.end())
                        {
                            // suppressed LogEntry
                            auto& entry_meta = it->second;
                            entry_meta.suppressed_err_count++;
                        }
                        else
                        {
                            // non-suppressed LogEntry
                            log(entry, true);

                            auto now = std::chrono::steady_clock::now();
                            auto meta = LogEntryMeta{now};
                            logs.insert_or_assign(entry, meta);
                        }
                    }
                    catch (...)
                    {
                        log(entry, true); // unthrottled fallback
                    }
                }
                catch (...)
                {
                    logging_error(std::source_location::current());
                }
            };
        } // namespace detail
    } // namespace logging
} // namespace pitar
