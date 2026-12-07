#include "PiPedalModel.hpp"

#include "../common/logging.h"
#include "../pitar.h"

namespace pipedal
{
    // PiPedalModel stub
    void PiPedalModel::LoadPreset()
    {
        pedalboard = test_presets[preset_idx];
        FirePedalboardChanged();
        SetPresetChanged();
    }

    void PiPedalModel::FirePedalboardChanged()
    {
        pitar::on_pedalboard_changed(true);
    }

    void PiPedalModel::SetPresetChanged()
    {
        pitar::on_pedalboard_changed(false);
    }

    void PiPedalModel::Post(std::function<void()> fn)
    {
        fn();
    }

    void PiPedalModel::PreviousPreset()
    {
        preset_idx--;
        if (preset_idx < 0)
            preset_idx = (int)(test_presets.size()) - 1;

        pitar::logging::print_debug("Switched to {} (\"{}\")", preset_idx,
                                  test_presets[preset_idx].name());
        LoadPreset();
    }

    void PiPedalModel::NextPreset()

    {
        preset_idx++;
        if (preset_idx >= (int)(test_presets.size()))
            preset_idx = 0;
        pitar::logging::print_debug("Switched to {} (\"{}\")", preset_idx,
                                  test_presets[preset_idx].name());
        LoadPreset();
    }

    bool PiPedalModel::RequestShutdown(bool mode)
    {
        const std::string action = mode ? "reboot" : "shutdown";
        pitar::logging::print_debug("Requested {}", action);
        return true;
    }

    pipedal::Pedalboard& PiPedalModel::GetPedalboard()
    {
        return pedalboard;
    }

    pipedal::Pedalboard PiPedalModel::GetCurrentPedalboardCopy()
    {
        return pedalboard;
    }

    void PiPedalModel::SetInputVolume(float value)
    {
        PreviewInputVolume(value);
        SetPresetChanged();
    }

    void PiPedalModel::PreviewInputVolume(float value)
    {
        this->pedalboard.input_volume_db(value);
    }

    void PiPedalModel::SetControl(int64_t, int64_t, const std::string&, float)
    {
        SetPresetChanged();
    }

    void PiPedalModel::PreviewControl(int64_t, int64_t, const std::string&, float)
    {
    }
} // namespace pipedal
