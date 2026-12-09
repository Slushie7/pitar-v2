#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <thread>

#include "PiPedalModel.hpp"

#include "common/config.h"
#include "common/fmt.h"
#include "common/ioConfig.h"
#include "common/logging.h"
#include "pitar.h"

namespace pitar
{
    static std::atomic<bool> started = false;
    static std::atomic<bool> teardown = false;

    static std::mutex worker_mtx;
    static std::thread& worker_thread = *new std::thread;
    static std::condition_variable& worker_cv = *new std::condition_variable;

    static constexpr auto LOOP_PERIOD = std::chrono::milliseconds{25};

    std::string pipedal_upgrade_version;
    static std::atomic<bool> pedalboard_changed{false};

    static void worker_fn(config_file::Config config, pipedal::PiPedalModel* pipedal_model,
                          std::recursive_mutex* pipedal_mtx) noexcept
    {
        
        
        
        try
        {
            for (;;)
            {
                if (teardown.load())
                    break;

                auto now = std::chrono::steady_clock::now();

                auto wake_at = now + LOOP_PERIOD;

                std::unique_lock lock(worker_mtx);

                worker_cv.wait_until(lock, wake_at, [] { return teardown.load(); });
            }
        }
        catch (...)
        {
            logging::error("Pitar's worker loop quit unexpectedly ({})", fmt::ex_what());
        }

        close(false);
    }

    void start(pipedal::PiPedalModel& pipedal_model_, std::recursive_mutex& pipedal_mtx_) noexcept
    {
        if (started.load())
            return;

        auto config = config_file::try_load_config();

        if (!config.get_pitar_enabled())
        {
            logging::info("Pitar disabled per {}", io_config::CONFIG_PATH.c_str());
            return;
        }

        try
        {
            worker_thread = std::thread(worker_fn, config, &pipedal_model_, &pipedal_mtx_);
        }
        catch (...)
        {
            logging::error("Failed to start worker thread ({})", fmt::ex_what());
        }

        started.store(true);
    }

    void close(bool join_worker) noexcept
    {
        teardown.store(true);

        if (join_worker && worker_thread.joinable())
        {
            try
            {
                worker_thread.join();
            }
            catch (...)
            {
                logging::error("Failed to join worker thread ({})", fmt::ex_what());
                std::abort();
            }
        }

        started.store(false);
    }

    void on_pedalboard_changed() noexcept
    {
        pedalboard_changed.store(true);
        worker_cv.notify_one();
    }

    void on_update_status_changed(const pipedal::UpdateStatus& pipedal_upgrade_status) noexcept
    {
        if (!started.load() || teardown.load())
            return;

        try
        {
            // extract the latest PiPedal version from pipedal_upgrade_status and pass it to the
            // worker
            if (pipedal_upgrade_status.IsValid())
            {
                // follow PiPedal's update policy. (UpdateStatus::UpdateAvailable() isn't used: in
                // PiPedal v2.0.111 its ReleaseOrBeta case falls through to false)
                const pipedal::UpdateRelease* release = nullptr;
                switch (pipedal_upgrade_status.UpdatePolicy())
                {
                case pipedal::UpdatePolicyT::ReleaseOnly:
                    release = &pipedal_upgrade_status.ReleaseOnlyRelease();
                    break;
                case pipedal::UpdatePolicyT::ReleaseOrBeta:
                    release = &pipedal_upgrade_status.ReleaseOrBetaRelease();
                    break;
                case pipedal::UpdatePolicyT::Development:
                    release = &pipedal_upgrade_status.DevRelease();
                    break;
                case pipedal::UpdatePolicyT::Disabled:
                    // update notices are turned off
                    break;
                }

                if (release && release->UpdateAvailable())
                {
                    try
                    {
                        {
                            std::lock_guard lock(worker_mtx);
                            pipedal_upgrade_version = release->UpgradeVersion();
                        }
                        worker_cv.notify_one();
                    }
                    catch (...)
                    {
                        throw std::runtime_error(std::format(
                            "main_worker::pipedal_upgrade_status failed ({})", fmt::ex_what()));
                    }
                }
            }
        }
        catch (...)
        {
            logging::error("Failed to handle PiPedal upgrade notice ({})", fmt::ex_what());
        }
    }
} // namespace pitar
