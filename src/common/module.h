#pragma once
#include <condition_variable>
#include <cstdlib>
#include <format>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>

#include "fmt.h"
#include "logging.h"

namespace pitar
{
    namespace module
    {
        inline void try_start_worker(std::string_view worker_name, std::thread& worker_thread,
                                     void (*worker_fn)())
        {
            try
            {
                worker_thread = std::thread(worker_fn);
            }
            catch (...)
            {
                throw std::runtime_error(std::format("failed to start \"{}\" worker thread ({})",
                                                     worker_name, fmt::ex_what()));
            }
        }

        inline void log_init_failure(std::string_view worker_name, std::string_view what) noexcept
        {
            logging::error("Failed to initialize \"{}\" module ({})", worker_name, what);
        }

        inline void try_stop_worker(std::string_view worker_name,
                                    std::unique_lock<std::mutex>& lock, bool& teardown_flag,
                                    std::condition_variable& worker_cv,
                                    std::thread& worker_thread) noexcept
        {
            teardown_flag = true;

            if (worker_thread.joinable())
            {
                try
                {
                    lock.unlock();
                    worker_cv.notify_one();
                    worker_thread.join();
                    lock.lock();
                }
                catch (...)
                {
                    logging::error("Failed to join \"{}\" worker thread ({}). Aborting PiPedal (no "
                                   "recovering from failed thread join)",
                                   worker_name, fmt::ex_what());
                    std::abort();
                }
            }
        }

        inline void log_teardown_failure(std::string_view worker_name,
                                         std::string_view what) noexcept
        {
            logging::error("Module teardown for \"{}\" failed ({})", worker_name, what);
        }
    } // namespace module
} // namespace pitar
