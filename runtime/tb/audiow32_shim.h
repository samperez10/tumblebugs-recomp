#ifndef TUMBLEBUGS_AUDIOW32_SHIM_H
#define TUMBLEBUGS_AUDIOW32_SHIM_H

#include "../common/recomp_runtime.h"
#include <cstdint>

namespace tb {

// Control audio playback lifecycle (Android onPause/onResume or headless host mode)
void audiow32SetHeadless(bool headless);
void audiow32SetPaused(bool paused);
void audiow32Shutdown();

// Render mixed stereo float32 frames (for headless unit testing & verification)
void audiow32MixFrames(float* outInterleavedStereo, uint32_t frameCount);
uint64_t audiow32NonSilentSamples();

}  // namespace tb

#endif  // TUMBLEBUGS_AUDIOW32_SHIM_H
