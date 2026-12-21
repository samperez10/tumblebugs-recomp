#ifndef TUMBLEBUGS_BOOTSTRAP_H
#define TUMBLEBUGS_BOOTSTRAP_H

#include "../common/recomp_runtime.h"
#include <cstdint>
#include <functional>
#include <string>

#if defined(__ANDROID__) && defined(TB_ANDROID_APP)
#include <android/asset_manager.h>
#endif

namespace tb {

struct TbBootOptions {
    std::string gameDir;       // Host path to game/ directory (non-Android)
    std::string saveDir;       // Writable save directory (Tumblebugs.xml, TBConfig.xml, registry.dat)
    uint32_t width = 1024;
    uint32_t height = 768;
    bool headlessAudio = false;
    std::function<void()> onSwapBuffers;
    std::function<void(const char*)> onLog;
#if defined(__ANDROID__) && defined(TB_ANDROID_APP)
    AAssetManager* assetManager = nullptr;
    std::string assetSubdir = "";
#endif
};

// Initialize arena, map game.dll, run DllMain, createClient, and TumblebugsClient::init.
bool tbBoot(const TbBootOptions& opts);

// Pump Win32 messages and advance one Tumblebugs frame (client->vtable[9]).
// Returns false when the game requests exit.
bool tbStepFrame();

// Gracefully shut down TumblebugsClient, flush saves/registry, and stop audio.
void tbShutdown();

// Runtime state queries for Android touch UX
bool tbIsInMenu();
bool tbIsMainMenuVisible();
bool tbIsTextInputActive();
void tbFlushSaves();
void tbRequestQuit();

}  // namespace tb

#endif  // TUMBLEBUGS_BOOTSTRAP_H
