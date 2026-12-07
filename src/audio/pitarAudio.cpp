#include "pitarAudio.h"

namespace pitar
{
    namespace audio
    {
        // Subtract right channel (noise antenna) from left channel (guitar+noise) in place
        void apply_differential_audio(std::vector<float*> const& deviceCaptureBuffers,
                                      int framesRead) noexcept
        {
            if (deviceCaptureBuffers.size() >= 2)
            {
                float* left = deviceCaptureBuffers[0];
                float* right = deviceCaptureBuffers[1];
                for (int i = 0; i < framesRead; ++i)
                {
                    left[i] -= right[i];
                    right[i] = left[i];
                }
            }
        }
    } // namespace audio
} // namespace pitar
