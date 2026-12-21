#include "../runtime/common/guest_arena.h"
#include "../runtime/common/win32_common.h"
#include "../runtime/tb/audiow32_shim.h"
#include "../runtime/tb/gl1_shim.h"
#include "../runtime/tb/tb_bootstrap.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <string>
#include <thread>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

static void hostCrashHandler(int sig, siginfo_t* info, void* uctx) {
    uintptr_t addr = info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;
    uintptr_t base = reinterpret_cast<uintptr_t>(tb::guestArena().base());
    uintptr_t pc = 0, lr = 0;
#if defined(__aarch64__)
    if (uctx) {
        pc = static_cast<uintptr_t>(static_cast<ucontext_t*>(uctx)->uc_mcontext.pc);
        lr = static_cast<uintptr_t>(static_cast<ucontext_t*>(uctx)->uc_mcontext.regs[30]);
    }
#endif
    Dl_info dli{};
    dladdr(reinterpret_cast<void*>(pc), &dli);
    uintptr_t fbase = reinterpret_cast<uintptr_t>(dli.dli_fbase);
    std::fprintf(stderr, "\n[CRASH] sig=%d si_addr=0x%lx guest_off=0x%lx rel_pc=0x%lx rel_lr=0x%lx\n",
                 sig, static_cast<unsigned long>(addr),
                 static_cast<unsigned long>(addr - base),
                 static_cast<unsigned long>(pc - fbase),
                 static_cast<unsigned long>(lr - fbase));
    std::fflush(stderr);
    _exit(128 + sig);
}

static void stepFrames(int count, int sleepMs, float* audioScratch) {
    for (int i = 0; i < count; ++i) {
        if (!tb::tbStepFrame()) break;
        tb::audiow32MixFrames(audioScratch, 512);
        if (sleepMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
    }
}

static void clickAt(int x, int y, int sleepMs, float* audioScratch) {
    tb::win32PostMouseMove(x, y, 0);
    stepFrames(2, sleepMs, audioScratch);
    tb::win32PostMouseButton(0, true, x, y);
    stepFrames(2, sleepMs, audioScratch);
    tb::win32PostMouseButton(0, false, x, y);
    stepFrames(4, sleepMs, audioScratch);
}

static void typeString(const char* text, int sleepMs, float* audioScratch) {
    for (const char* p = text; *p; ++p) {
        unsigned char ch = static_cast<unsigned char>(*p);
        uint32_t vk = (ch >= 'a' && ch <= 'z') ? (ch - 32u) : ch;
        tb::win32PostKey(vk, true, ch);
        stepFrames(1, sleepMs, audioScratch);
        tb::win32PostKey(vk, false, 0);
        stepFrames(1, sleepMs, audioScratch);
    }
}

static void logGuiProbe(const char* label, bool expectInMenu, bool expectTextIn, int& failures) {
    bool inM = tb::tbIsInMenu();
    bool txtI = tb::tbIsTextInputActive();
    bool ok = (inM == expectInMenu) && (txtI == expectTextIn);
    if (!ok) ++failures;
    std::printf("[GUI_PROBE %s] inMenu=%d(exp=%d) textIn=%d(exp=%d) %s\n",
                label, inM ? 1 : 0, expectInMenu ? 1 : 0,
                txtI ? 1 : 0, expectTextIn ? 1 : 0,
                ok ? "OK" : "MISMATCH");
    std::fflush(stdout);
}

int main(int argc, char** argv) {
    struct sigaction sa {};
    sa.sa_sigaction = hostCrashHandler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);

    std::string gameDir = "game";
    std::string saveDir = "work/host_test_save";
    std::string dumpPng;
    std::string dumpMenuPng;
    std::string dumpGameplayPng;
    int maxFrames = 95;
    int sleepMs = 16;
    bool playtest = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--game-dir") == 0 && i + 1 < argc) gameDir = argv[++i];
        else if (std::strcmp(argv[i], "--save-dir") == 0 && i + 1 < argc) saveDir = argv[++i];
        else if (std::strcmp(argv[i], "--dump-png") == 0 && i + 1 < argc) dumpPng = argv[++i];
        else if (std::strcmp(argv[i], "--dump-menu-png") == 0 && i + 1 < argc) dumpMenuPng = argv[++i];
        else if (std::strcmp(argv[i], "--dump-gameplay-png") == 0 && i + 1 < argc) dumpGameplayPng = argv[++i];
        else if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) maxFrames = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--sleep-ms") == 0 && i + 1 < argc) sleepMs = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--playtest") == 0) playtest = true;
    }

    std::printf("[tb_host_test] Booting Tumblebugs: gameDir=%s saveDir=%s frames=%d sleepMs=%d playtest=%d\n",
                gameDir.c_str(), saveDir.c_str(), maxFrames, sleepMs, playtest ? 1 : 0);
    std::fflush(stdout);

    tb::TbBootOptions opts;
    opts.gameDir = gameDir;
    opts.saveDir = saveDir;
    opts.width = 1024;
    opts.height = 768;
    opts.headlessAudio = true;

    if (!tb::tbBoot(opts)) {
        std::fprintf(stderr, "[tb_host_test] tbBoot FAILED!\n");
        return 1;
    }

    float audioScratch[1024];
    int probeFailures = 0;
    if (!playtest) {
        for (int f = 0; f < maxFrames; ++f) {
            if (!tb::tbStepFrame()) break;
            tb::audiow32MixFrames(audioScratch, 512);
            if (sleepMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
        }
        if (!dumpPng.empty()) tb::gl1SaveFramePng(dumpPng);
    } else {
        // 1. Boot through loading screen to Welcome / Name Prompt
        stepFrames(90, sleepMs, audioScratch);
        logGuiProbe("welcome_dialog", true, true, probeFailures);
        if (!dumpPng.empty()) tb::gl1SaveFramePng(dumpPng);

        // 2. Type profile name "Hero" & click OK button (~655, 470 in 1024x768)
        typeString("Hero", sleepMs, audioScratch);
        stepFrames(5, sleepMs, audioScratch);
        clickAt(655, 470, sleepMs, audioScratch);
        stepFrames(25, sleepMs, audioScratch);
        logGuiProbe("main_menu", true, false, probeFailures);
        if (!dumpMenuPng.empty()) tb::gl1SaveFramePng(dumpMenuPng);

        // 3. Click START GAME (~170, 275) & skip comic / enter Story Mode Level 1-1
        clickAt(170, 275, sleepMs, audioScratch);
        stepFrames(30, sleepMs, audioScratch);
        logGuiProbe("after_start_game", true, false, probeFailures);
        // Click NEXT button on Story Intro Comic (~950, 730) and Play / Stage button to enter Level 1-1
        for (int k = 0; k < 4; ++k) {
            clickAt(950, 730, sleepMs, audioScratch);
            stepFrames(20, sleepMs, audioScratch);
        }
        // If "Click to begin" or "OK" overlay appears on Level 1-1, click center too
        clickAt(512, 420, sleepMs, audioScratch);
        stepFrames(25, sleepMs, audioScratch);
        logGuiProbe("gameplay", false, false, probeFailures);
        // Verify rapid deterministic 1-frame mouse taps (LMB fire + RMB swap at current aim)
        tb::win32PostMouseMove(540, 240, 0);
        stepFrames(4, sleepMs, audioScratch);
        tb::win32PostMouseTap(0, 540, 240);
        stepFrames(4, sleepMs, audioScratch);
        tb::win32PostMouseTap(1, -1, -1);
        stepFrames(6, sleepMs, audioScratch);
        tb::win32PostMouseTap(0, 480, 220);
        stepFrames(10, sleepMs, audioScratch);
        if (!dumpGameplayPng.empty()) tb::gl1SaveFramePng(dumpGameplayPng);

        // Verify opening top-right MENU (~960, 28) switches tbIsInMenu() -> 1 so Options sliders drag natively
        clickAt(960, 28, sleepMs, audioScratch);
        stepFrames(15, sleepMs, audioScratch);
        logGuiProbe("in_game_menu", true, false, probeFailures);
    }

    uint32_t nonBlack = tb::gl1NonBlackPixels();
    uint64_t draws = tb::gl1DrawCallCount();
    uint64_t presented = tb::win32FrameCount();
    uint64_t audioSamples = tb::audiow32NonSilentSamples();

    std::printf("[tb_host_test] Done: presented=%llu drawCalls=%llu nonBlackPx=%u audioNonSilent=%llu\n",
                static_cast<unsigned long long>(presented),
                static_cast<unsigned long long>(draws),
                nonBlack,
                static_cast<unsigned long long>(audioSamples));
    std::fflush(stdout);

    tb::tbShutdown();

    if (playtest) {
        std::ifstream cfg(saveDir + "/TBConfig.xml");
        std::string xml((std::istreambuf_iterator<char>(cfg)), std::istreambuf_iterator<char>());
        bool hasHero = (xml.find("Hero") != std::string::npos);
        std::printf("[tb_host_test] Save check: TBConfig.xml size=%zu contains_Hero=%d\n",
                    xml.size(), hasHero ? 1 : 0);
        if (!hasHero) {
            std::fprintf(stderr, "[tb_host_test] WARN: profile 'Hero' not yet found in TBConfig.xml\n");
        }
    }

    if (presented == 0 || draws == 0 || nonBlack < 1000 || probeFailures > 0) {
        std::fprintf(stderr, "[tb_host_test] FAIL: presented=%llu draws=%llu nonBlack=%u probeFailures=%d\n",
                     static_cast<unsigned long long>(presented),
                     static_cast<unsigned long long>(draws),
                     nonBlack, probeFailures);
        return 2;
    }
    std::printf("[tb_host_test] PASS!\n");
    return 0;
}
