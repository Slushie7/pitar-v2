#pragma once
#include <mutex>

#include "PiPedalModel.hpp"
#include "Updater.hpp"

namespace pitar
{
    void start(pipedal::PiPedalModel& pipedal_model_, std::recursive_mutex& pipedal_mtx_) noexcept;
    void close(bool join_worker = true) noexcept;

    void on_pedalboard_changed() noexcept;
    void on_pedal_value_changed() noexcept;
    void on_update_status_changed(const pipedal::UpdateStatus& pipedal_upgrade_status) noexcept;
} // namespace pitar
