#include "../runtime/common/guest_arena.h"
#include "../runtime/common/win32_common.h"
#include "../runtime/tb/audiow32_shim.h"
#include "../runtime/tb/gl1_shim.h"
#include "../runtime/tb/tb_bootstrap.h"

#include <algorithm>
#include <chrono>
#include <cmath>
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

struct AudioCapture {
    bool recordPcm = false;
    std::vector<int16_t> pcm;
    double sumSq = 0.0;
    double diffSq = 0.0;
    float peak = 0.0f;
    float prevL = 0.0f;
    bool hasPrev = false;
    uint64_t totalFrames = 0;
    uint64_t activeFrames = 0;
    uint64_t nanCount = 0;

    void ingest(const float* interleavedStereo, uint32_t frameCount) {
        for (uint32_t i = 0; i < frameCount; ++i) {
            float l = interleavedStereo[i * 2 + 0];
            float r = interleavedStereo[i * 2 + 1];
            if (!std::isfinite(l) || !std::isfinite(r)) {
                ++nanCount;
                l = r = 0.0f;
            }
            float a = std::max(std::fabs(l), std::fabs(r));
            if (a > peak) peak = a;
            if (a > 1e-4f) {
                sumSq += static_cast<double>(l) * l;
                if (hasPrev) {
                    double d = static_cast<double>(l) - prevL;
                    diffSq += d * d;
                }
                ++activeFrames;
            }
            prevL = l;
            hasPrev = true;
            ++totalFrames;
            if (recordPcm) {
                pcm.push_back(static_cast<int16_t>(std::clamp(l, -1.0f, 1.0f) * 32767.0f));
                pcm.push_back(static_cast<int16_t>(std::clamp(r, -1.0f, 1.0f) * 32767.0f));
            }
        }
    }

    bool writeWav(const std::string& path) const {
        FILE* f = std::fopen(path.c_str(), "wb");
        if (!f) return false;
        const uint32_t dataBytes = static_cast<uint32_t>(pcm.size() * sizeof(int16_t));
        const uint32_t riffSize = 36u + dataBytes;
        const uint16_t audioFmt = 1u, channels = 2u, bits = 16u;
        const uint32_t sampleRate = 44100u;
        const uint32_t byteRate = sampleRate * channels * (bits / 8u);
        const uint16_t blockAlign = channels * (bits / 8u);
        std::fwrite("RIFF", 1, 4, f); std::fwrite(&riffSize, 4, 1, f);
        std::fwrite("WAVEfmt ", 1, 8, f);
        uint32_t fmtSize = 16u;
        std::fwrite(&fmtSize, 4, 1, f);
        std::fwrite(&audioFmt, 2, 1, f);
        std::fwrite(&channels, 2, 1, f);
        std::fwrite(&sampleRate, 4, 1, f);
        std::fwrite(&byteRate, 4, 1, f);
        std::fwrite(&blockAlign, 2, 1, f);
        std::fwrite(&bits, 2, 1, f);
        std::fwrite("data", 1, 4, f);
        std::fwrite(&dataBytes, 4, 1, f);
        if (!pcm.empty()) std::fwrite(pcm.data(), sizeof(int16_t), pcm.size(), f);
        std::fclose(f);
        return true;
    }
};

static AudioCapture g_audioCap;

static void stepFrames(int count, int sleepMs, float* audioScratch) {
    for (int i = 0; i < count; ++i) {
        if (!tb::tbStepFrame()) break;
        tb::audiow32MixFrames(audioScratch, 735);  // ~1/60s at 44100 Hz
        g_audioCap.ingest(audioScratch, 735);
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

static void logGuiProbe(const char* label, bool expectInMenu, bool expectMainMenu, bool expectTextIn, int& failures) {
    bool inM = tb::tbIsInMenu();
    bool mainM = tb::tbIsMainMenuVisible();
    bool txtI = tb::tbIsTextInputActive();
    bool ok = (inM == expectInMenu) && (mainM == expectMainMenu) && (txtI == expectTextIn);
    if (!ok) ++failures;
    std::printf("[GUI_PROBE %s] inMenu=%d(exp=%d) mainMenu=%d(exp=%d) textIn=%d(exp=%d) %s\n",
                label, inM ? 1 : 0, expectInMenu ? 1 : 0,
                mainM ? 1 : 0, expectMainMenu ? 1 : 0,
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
    std::string dumpWav;
    int maxFrames = 95;
    int sleepMs = 16;
    bool playtest = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--game-dir") == 0 && i + 1 < argc) gameDir = argv[++i];
        else if (std::strcmp(argv[i], "--save-dir") == 0 && i + 1 < argc) saveDir = argv[++i];
        else if (std::strcmp(argv[i], "--dump-png") == 0 && i + 1 < argc) dumpPng = argv[++i];
        else if (std::strcmp(argv[i], "--dump-menu-png") == 0 && i + 1 < argc) dumpMenuPng = argv[++i];
        else if (std::strcmp(argv[i], "--dump-gameplay-png") == 0 && i + 1 < argc) dumpGameplayPng = argv[++i];
        else if (std::strcmp(argv[i], "--dump-wav") == 0 && i + 1 < argc) dumpWav = argv[++i];
        else if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) maxFrames = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--sleep-ms") == 0 && i + 1 < argc) sleepMs = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--playtest") == 0) playtest = true;
    }
    g_audioCap.recordPcm = !dumpWav.empty();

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

    float audioScratch[2048];
    int probeFailures = 0;
    if (!playtest) {
        for (int f = 0; f < maxFrames; ++f) {
            if (!tb::tbStepFrame()) break;
            tb::audiow32MixFrames(audioScratch, 735);
            g_audioCap.ingest(audioScratch, 735);
            if (sleepMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
        }
        if (!dumpPng.empty()) tb::gl1SaveFramePng(dumpPng);
    } else {
        // 1. Boot through loading screen until Welcome / Name Prompt opens (background asset loader thread)
        for (int wait = 0; wait < 240 && !tb::tbIsTextInputActive(); ++wait) {
            stepFrames(1, sleepMs, audioScratch);
        }
        stepFrames(5, sleepMs, audioScratch);
        logGuiProbe("welcome_dialog", true, false, true, probeFailures);
        if (!dumpPng.empty()) tb::gl1SaveFramePng(dumpPng);

        // 2. Type profile name "Hero" & click OK button (~655, 470 in 1024x768)
        typeString("Hero", sleepMs, audioScratch);
        stepFrames(5, sleepMs, audioScratch);
        clickAt(655, 470, sleepMs, audioScratch);
        stepFrames(25, sleepMs, audioScratch);
        logGuiProbe("main_menu", true, true, false, probeFailures);
        if (!dumpMenuPng.empty()) tb::gl1SaveFramePng(dumpMenuPng);

        // 3. Click START GAME (~170, 275) & skip comic / enter Story Mode Level 1-1
        clickAt(170, 275, sleepMs, audioScratch);
        stepFrames(30, sleepMs, audioScratch);
        logGuiProbe("after_start_game", true, false, false, probeFailures);
        // Click NEXT button on Story Intro Comic (~950, 730) and Play / Stage button to enter Level 1-1
        for (int k = 0; k < 4; ++k) {
            clickAt(950, 730, sleepMs, audioScratch);
            stepFrames(20, sleepMs, audioScratch);
        }
        // If "Click to begin" or "OK" overlay appears on Level 1-1, click center too
        clickAt(512, 420, sleepMs, audioScratch);
        stepFrames(25, sleepMs, audioScratch);
        logGuiProbe("gameplay", false, false, false, probeFailures);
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
        logGuiProbe("in_game_menu", true, false, false, probeFailures);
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

    const double rms = g_audioCap.activeFrames ? std::sqrt(g_audioCap.sumSq / g_audioCap.activeFrames) : 0.0;
    const double smoothness = (g_audioCap.activeFrames > 1 && rms > 1e-6)
        ? (std::sqrt(g_audioCap.diffSq / g_audioCap.activeFrames) / rms)
        : 0.0;
    if (!dumpWav.empty()) {
        g_audioCap.writeWav(dumpWav);
    }
    std::printf("[tb_host_test] Audio DSP: activeFrames=%llu rms=%.4f peak=%.4f smooth=%.4f nan=%llu\n",
                static_cast<unsigned long long>(g_audioCap.activeFrames),
                rms, g_audioCap.peak, smoothness,
                static_cast<unsigned long long>(g_audioCap.nanCount));
    std::fflush(stdout);

    bool audioBad = (g_audioCap.nanCount > 0) ||
                    (g_audioCap.activeFrames > 1000 && (rms < 0.005 || smoothness > 0.85));
    if (presented == 0 || draws == 0 || nonBlack < 1000 || probeFailures > 0 || audioBad) {
        std::fprintf(stderr, "[tb_host_test] FAIL: presented=%llu draws=%llu nonBlack=%u probeFailures=%d audioBad=%d\n",
                     static_cast<unsigned long long>(presented),
                     static_cast<unsigned long long>(draws),
                     nonBlack, probeFailures, audioBad ? 1 : 0);
        return 2;
    }
    std::printf("[tb_host_test] PASS!\n");
    return 0;
}
