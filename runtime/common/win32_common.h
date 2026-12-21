#ifndef TUMBLEBUGS_WIN32_COMMON_H
#define TUMBLEBUGS_WIN32_COMMON_H

#include "recomp_runtime.h"

#include <cstdint>
#include <functional>
#include <string>

namespace tb {

struct WinMsg {
    uint32_t hwnd;
    uint32_t message;
    uint32_t wParam;
    uint32_t lParam;
    uint32_t time;
    int32_t  ptX;
    int32_t  ptY;
    uint32_t extraChar;
};

struct Win32Config {
    std::string exeName = "Tumblebugs.exe";
    uint32_t screenWidth = 1024;
    uint32_t screenHeight = 768;
    uint32_t targetFps = 60;
    std::function<void()> onSwapBuffers;
    std::function<void(int)> onExitProcess;
    std::function<void(const char*)> onLog;
    std::function<uint32_t(const char*)> onResolveOpenGLProc;
    std::function<bool(CpuContext*, uint32_t, uint32_t, uint32_t, uint32_t)> onClientMessage;
};

void win32Init(const Win32Config& cfg);
Win32Config& win32Config();

// Push synthetic Win32 messages from Android touch/keyboard or host tests
void win32PostMessage(uint32_t msg, uint32_t wParam, uint32_t lParam);
void win32PostMouseMove(int32_t x, int32_t y, uint32_t flags = 0);
void win32PostMouseButton(int buttonIndex, bool down, int32_t x, int32_t y);
void win32PostMouseTap(int buttonIndex, int32_t x, int32_t y);
void win32PostKey(uint32_t vk, bool down, uint32_t ch = 0);
void win32PostQuit();

// Drain and dispatch all pending messages (for TumblebugsClient tick loop)
bool win32PumpMessages(CpuContext* ctx);

uint32_t win32MainHwnd();
uint32_t win32MainWndProc();
uint32_t win32TicksMs();
void win32SetPaused(bool paused);
bool win32IsPaused();
void win32NotifyFramePresented();
uint64_t win32FrameCount();

}  // namespace tb

#endif  // TUMBLEBUGS_WIN32_COMMON_H
