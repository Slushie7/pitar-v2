#include <cstdlib>
#include <thread>

#include "PiPedalModel.hpp"

#include "common/fmt.h"
#include "common/logging.h"
#include "pitar.h"

namespace pitar
{
    static bool started = false;
    static std::thread& worker_thread = *new std::thread;
    static pipedal::PiPedalModel* pipedal_model = nullptr;
    static std::recursive_mutex* pipedal_mtx = nullptr;

    static void worker_fn()
    {
    }

    void start(pipedal::PiPedalModel& pipedal_model_, std::recursive_mutex& pipedal_mtx_) noexcept
    {
        if (started)
            return;

        pipedal_model = &pipedal_model_;
        pipedal_mtx = &pipedal_mtx_;

        try
        {
            worker_thread = std::thread(worker_fn);
        }
        catch (...)
        {
            logging::error("Failed to start worker thread ({})", fmt::ex_what());
        }
    }

    void close() noexcept
    {
        if (worker_thread.joinable())
        {
            try
            {
                worker_thread.join();
            }
            catch (...)
            {
                std::abort();
            }
        }

        pipedal_model = nullptr;
        pipedal_mtx = nullptr;
    }
} // namespace pitar
