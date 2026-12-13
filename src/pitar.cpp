#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <variant>

#include "PiPedalModel.hpp"

#include "common/config.h"
#include "common/events.h"
#include "common/fmt.h"
#include "common/ioConfig.h"
#include "common/logging.h"
#include "modules/epd.h"
#include "modules/sensors.h"
#include "pitar.h"

namespace pitar
{
    static bool started = false;
    static bool teardown = false;

    static std::mutex main_mtx;
    static std::thread& main_thread = *new std::thread;
    static std::condition_variable& worker_cv = *new std::condition_variable;

    static void module_teardown() noexcept
    {
        epd::teardown();
        sensors::teardown();
    }

    static void worker_fn(pipedal::PiPedalModel* pipedal_model,
                          std::recursive_mutex* pipedal_mtx) noexcept
    {
        try
        {
            sensors::init();
            epd::init();

            for (;;)
            {
                {
                    std::unique_lock lock(main_mtx);

                    worker_cv.wait(lock, [] { return teardown || events::has_events(); });

                    if (teardown)
                        break;
                }

                bool update_screen = false;
                auto events = events::drain_events();
                for (auto& event : events)
                {
                    if (std::holds_alternative<events::ButtonPressedEvent>(event))
                    {
                    }
                    else if (std::holds_alternative<events::PotPositionEvent>(event))
                    {
                    }
                    else if (std::holds_alternative<events::UpdateAvailableEvent>(event))
                    {
                    }
                    else if (std::holds_alternative<events::PedalboardChangedEvent>(event))
                    {
                    }
                    else if (std::holds_alternative<events::PedalValueChangedEvent>(event))
                    {
                    }
                    else if (std::holds_alternative<events::BatteryStateEvent>(event))
                    {
                    }
                }

                if (update_screen)
                {
                }
            }
        }
        catch (...)
        {
            logging::error("Main worker thread quit unexpectedly ({})", fmt::ex_what());
        }

        module_teardown();
    }

    void start(pipedal::PiPedalModel& pipedal_model_, std::recursive_mutex& pipedal_mtx_) noexcept
    {
        std::lock_guard lock(main_mtx);

        if (started)
            return;

        config::try_load_config();

        if (!config::get_pitar_enabled())
        {
            logging::info("Pitar disabled per {}", io_config::CONFIG_PATH.c_str());
            return;
        }

        try
        {
            main_thread = std::thread(worker_fn, &pipedal_model_, &pipedal_mtx_);
        }
        catch (...)
        {
            logging::error("Failed to start worker thread ({})", fmt::ex_what());
            return;
        }

        started = true;
    }

    void close(bool join_worker) noexcept
    {
        std::unique_lock lock(main_mtx);

        teardown = true;

        if (join_worker && main_thread.joinable())
        {
            worker_cv.notify_one();
            try
            {
                lock.unlock();
                main_thread.join();
                lock.lock();
            }
            catch (...)
            {
                logging::error("Failed to join worker thread. Aborting PiPedal ({})",
                               fmt::ex_what());
                try
                {
                    if (!lock.owns_lock())
                        lock.lock();
                }
                catch (...)
                {
                }
                module_teardown();
                std::abort();
            }
        }
    }

    void pedalboard_changed() noexcept
    {
        if (!started || teardown)
            return;

        events::add_event(events::PedalboardChangedEvent{});
    }

    void pedal_value_changed() noexcept
    {
        if (!started || teardown)
            return;

        events::add_event(events::PedalValueChangedEvent{});
    }

    void on_update_status_changed(const pipedal::UpdateStatus& pipedal_upgrade_status) noexcept
    {
        if (!started || teardown)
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
                    events::add_event(events::UpdateAvailableEvent{release->UpgradeVersion()});
            }
        }
        catch (...)
        {
            logging::error("Failed to handle PiPedal upgrade notice ({})", fmt::ex_what());
        }
    }
} // namespace pitar
