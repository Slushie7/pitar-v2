// Stub to allow testing Pitar without linking to PiPedal

#pragma once
#include <functional>
#include <string>

#include "Pedalboard.hpp"

namespace pipedal
{
    inline std::array<pipedal::Pedalboard, 3> test_presets = {pipedal::Pedalboard("Preset A"),
                                                              pipedal::Pedalboard("Preset B"),
                                                              pipedal::Pedalboard("Preset C")};

    class PiPedalModel
    {
    private:
        int preset_idx = 0;

        pipedal::Pedalboard pedalboard = test_presets[0];
        void LoadPreset();
        void FirePresetChanged();
        void FirePedalboardChanged();

    public:
        void Post(std::function<void()> fn);
        void PreviousPreset();
        void NextPreset();
        bool RequestShutdown(bool mode);
        pipedal::Pedalboard& GetPedalboard();
        pipedal::Pedalboard GetCurrentPedalboardCopy();
        void SetInputVolume(float value);
        void PreviewInputVolume(float value);
        void SetControl(int64_t clientId, int64_t pedalItemId, const std::string& symbol,
                        float value);
        void PreviewControl(int64_t clientId, int64_t pedalItemId, const std::string& symbol,
                            float value);
    };
} // namespace pipedal
