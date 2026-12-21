#ifndef TUMBLEBUGS_GL1_SHIM_H
#define TUMBLEBUGS_GL1_SHIM_H

#include "../common/recomp_runtime.h"
#include <cstdint>
#include <string>

namespace tb {

// Initialize/resize OpenGL 1.1 shim (logical viewport and backing buffer)
void gl1Init(int logicalWidth, int logicalHeight);
void gl1ResizeSurface(int surfWidth, int surfHeight, bool aspectFill);
void gl1Shutdown();

// Resolve opengl32.dll / wglGetProcAddress function name -> guest thunk VA
uint32_t gl1ResolveProc(const char* name);

// Runtime cursor suppression on touchscreens
void gl1SetHideCursor(bool hide);

// Headless host software rasterizer helpers (for CI / automated verification)
bool gl1SaveFramePng(const std::string& path);
bool gl1SaveFramePpm(const std::string& path);
uint32_t gl1NonBlackPixels();
uint64_t gl1DrawCallCount();
void gl1ResetFrameStats();

#ifdef TB_ANDROID_APP
// Must be called on the Android render/game thread once EGLContext is current
void gl1InitGles2();
void gl1DestroyGles2();
void gl1SetSwapCallback(void (*fn)());
#endif

}  // namespace tb

#endif  // TUMBLEBUGS_GL1_SHIM_H
