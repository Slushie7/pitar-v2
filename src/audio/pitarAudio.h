#pragma once
#include <vector>

namespace pitar
{
    namespace audio
    {
        void apply_differential_audio(std::vector<float*> const& deviceCaptureBuffers,
                                      int framesRead) noexcept;
    }
} // namespace pitar
