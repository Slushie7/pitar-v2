#pragma once
#include <condition_variable>
#include <cstdlib>
#include <format>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include "fmt.h"
#include "logging.h"

namespace pitar
{
    namespace module
    {
        class WorkerModule
        {
            std::string_view name;
            void (*worker_init)(
                std::unique_lock<std::mutex>& lock); // called prior to creating the worker thread
            void (*worker_fn)(); // called by the worker thread after it has started
            void (*worker_teardown)(
                std::unique_lock<std::mutex>& lock); // called after joining the worker thread

        public:
            std::mutex worker_mtx;
            std::thread worker_thread;
            std::condition_variable worker_cv;
            bool initialized = false;
            bool teardown_requested = false;

            WorkerModule(std::string_view name_,
                         void (*worker_init_)(std::unique_lock<std::mutex>& lock),
                         void (*worker_fn_)(),
                         void (*worker_teardown_)(std::unique_lock<std::mutex>& lock))
                : name(name_), worker_init(worker_init_), worker_fn(worker_fn_),
                  worker_teardown(worker_teardown_)
            {
            }

            void init() noexcept
            {
                try
                {
                    std::unique_lock lock(worker_mtx);

                    if (initialized)
                        return;

                    if (worker_init)
                        worker_init(lock);

                    if (worker_fn)
                    {
                        try
                        {
                            worker_thread = std::thread(worker_fn);
                        }
                        catch (...)
                        {
                            throw std::runtime_error(
                                std::format("failed to start worker thread ({})", fmt::ex_what()));
                        }
                    }

                    initialized = true;
                }
                catch (...)
                {
                    logging::error("Failed to initialize \"{}\" module ({})", name, fmt::ex_what());
                }
            }

            void teardown() noexcept
            {
                bool abort = false;

                try
                {
                    std::unique_lock lock(worker_mtx);

                    teardown_requested = true;

                    std::string err;

                    if (worker_thread.joinable())
                    {
                        worker_cv.notify_one();
                        try
                        {
                            lock.unlock();
                            worker_thread.join();
                            lock.lock();
                        }
                        catch (...)
                        {
                            abort = true;
                            fmt::str_join(err, std::format("failed to join worker thread ({})",
                                                           fmt::ex_what()));
                        }
                    }

                    try
                    {
                        if (worker_teardown)
                            worker_teardown(lock);
                    }
                    catch (...)
                    {
                        fmt::str_join(err, fmt::ex_what());
                    }

                    if (!err.empty())
                        throw std::runtime_error(err);
                }
                catch (...)
                {
                    logging::error("Failed to teardown \"{}\" module ({})", name, fmt::ex_what());
                    if (abort)
                    {
                        logging::error(
                            "Aborting PiPedal (no recovering from a failed thread join)");
                        std::abort();
                    }
                }
            }
        };
    } // namespace module
} // namespace pitar
