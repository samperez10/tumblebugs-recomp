#include "tb_bootstrap.h"
#include "audiow32_shim.h"
#include "expat_shim.h"
#include "gl1_shim.h"
#include "host_shim.h"
#include "registry_shim.h"
#include "../common/guest_arena.h"
#include "../common/vfs_win32.h"
#include "../common/win32_common.h"
#include "../../generated/recomp_decls.h"
#include "../../generated/tb_pe_image.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>

namespace tb {

namespace {

CpuContext g_ctx{};
uint32_t g_clientVa = 0;
std::atomic<bool> g_booted{false};
std::atomic<bool> g_quitReq{false};
std::atomic<bool> g_inGameplay{false};

}  // namespace

bool tbBoot(const TbBootOptions& opts) {
    if (g_booted.load(std::memory_order_acquire)) return true;

    audiow32SetHeadless(opts.headlessAudio);
    if (!guestArena().init()) {
        std::fprintf(stderr, "[tbBoot] GuestArena::init failed\n");
        return false;
    }

#if defined(__ANDROID__) && defined(TB_ANDROID_APP)
    if (opts.assetManager) {
        if (!vfs().initAndroid(opts.assetManager, opts.assetSubdir, opts.saveDir)) {
            std::fprintf(stderr, "[tbBoot] VfsWin32::initAndroid failed\n");
            return false;
        }
    } else
#endif
    {
        if (!vfs().init(opts.gameDir, opts.saveDir)) {
            std::fprintf(stderr, "[tbBoot] VfsWin32::init failed\n");
            return false;
        }
    }

    registryInit(opts.saveDir);
    gl1Init(static_cast<int>(opts.width), static_cast<int>(opts.height));

    // Load embedded PE image of game.dll directly at 0x10000000
    std::vector<PeImageChunk> chunks;
    chunks.reserve(g_tb_pe_chunk_count);
    for (size_t i = 0; i < g_tb_pe_chunk_count; ++i) {
        chunks.push_back(PeImageChunk{g_tb_pe_chunks[i].rva, g_tb_pe_chunks[i].data, g_tb_pe_chunks[i].size});
    }
    if (!guestArena().loadPeFromChunks(TB_PE_IMAGE_BASE, TB_PE_SIZE_OF_IMAGE, TB_PE_ENTRY_POINT,
                                       chunks.data(), chunks.size(),
                                       g_tb_pe_iat_slots, g_tb_pe_iat_count)) {
        std::fprintf(stderr, "[tbBoot] loadPeFromChunks failed\n");
        return false;
    }

    Win32Config wcfg;
    wcfg.exeName = "Tumblebugs.exe";
    wcfg.screenWidth = opts.width;
    wcfg.screenHeight = opts.height;
    wcfg.onSwapBuffers = opts.onSwapBuffers;
    auto userOnLog = opts.onLog;
    wcfg.onLog = [userOnLog](const char* msg) {
        if (msg) {
            if (std::strstr(msg, "QueueballRound::start ")) {
                bool isMenu = (std::strstr(msg, "LB_Menu") != nullptr) || (std::strstr(msg, "Physics Bodies 0") != nullptr);
                g_inGameplay.store(!isMenu, std::memory_order_release);
            } else if (std::strstr(msg, "Killing QueueballRound")) {
                g_inGameplay.store(false, std::memory_order_release);
            }
        }
        if (userOnLog) userOnLog(msg);
    };
    wcfg.onResolveOpenGLProc = gl1ResolveProc;
    wcfg.onClientMessage = hostShimDispatchClientMessage;
    win32Init(wcfg);

    uint32_t stackTop = 0, tebVa = 0;
    if (!guestArena().allocThreadSlot(stackTop, tebVa)) {
        std::fprintf(stderr, "[tbBoot] allocThreadSlot failed\n");
        return false;
    }
    g_ctx = CpuContext{};
    g_ctx.mem = guestArena().base();
    g_ctx.esp = stackTop;
    g_ctx.fs0 = 0xFFFFFFFFu;
    g_ctx.teb_self = tebVa;
    g_ctx.fpu_cw = 0x027Fu;

    // 1. Call game.dll DllMain(0x10000000, DLL_PROCESS_ATTACH=1, 0) [stdcall]
    push32(&g_ctx, 0u);
    push32(&g_ctx, 1u);
    push32(&g_ctx, TB_PE_IMAGE_BASE);
    push32(&g_ctx, 0xDEAD0001u);
    recomp_dispatch(&g_ctx, RECOMP_OEP_VA);
    if (g_ctx.eax == 0) {
        std::fprintf(stderr, "[tbBoot] game.dll DllMain returned FALSE!\n");
        return false;
    }

    // 2. Create synthetic HostInterface and call createClient(hostVa) [cdecl]
    uint32_t hostVa = hostShimCreate(win32MainHwnd(), TB_PE_IMAGE_BASE, "C:\\Game\\");
    uint32_t savedEsp = g_ctx.esp;
    push32(&g_ctx, hostVa);
    push32(&g_ctx, 0xDEAD0002u);
    recomp_dispatch(&g_ctx, RECOMP_EXP_CREATECLIENT_VA);
    g_ctx.esp = savedEsp;

    g_clientVa = g_ctx.eax;
    if (!g_clientVa) {
        std::fprintf(stderr, "[tbBoot] createClient() returned NULL!\n");
        return false;
    }
    hostShimSetClient(g_clientVa);

    // 3. Call client->vtable[6] (init) [cdecl: init(client)]
    uint32_t vtVa = mem_rd32(g_ctx.mem, g_clientVa);
    uint32_t initVa = mem_rd32(g_ctx.mem, vtVa + 0x18u);
    savedEsp = g_ctx.esp;
    push32(&g_ctx, g_clientVa);
    push32(&g_ctx, 0xDEAD0003u);
    recomp_dispatch(&g_ctx, initVa);
    g_ctx.esp = savedEsp;

    g_quitReq.store(false, std::memory_order_release);
    g_booted.store(true, std::memory_order_release);
    return true;
}

bool tbStepFrame() {
    if (!g_booted.load(std::memory_order_acquire)) return false;
    if (g_quitReq.load(std::memory_order_acquire) || hostShimExitRequested()) return false;

    if (!win32PumpMessages(&g_ctx)) return false;

    uint32_t vtVa = mem_rd32(g_ctx.mem, g_clientVa);
    uint32_t tickVa = mem_rd32(g_ctx.mem, vtVa + 0x24u);    // vtable[9]: update/tick(client, isActive)
    uint32_t renderVa = mem_rd32(g_ctx.mem, vtVa + 0x2Cu);  // vtable[11]: render(client)
    uint32_t savedEsp = g_ctx.esp;
    push32(&g_ctx, 1u);  // isActive = TRUE
    push32(&g_ctx, g_clientVa);
    push32(&g_ctx, 0xDEAD0004u);
    recomp_dispatch(&g_ctx, tickVa);
    g_ctx.esp = savedEsp;

    if (!g_quitReq.load(std::memory_order_acquire) && !hostShimExitRequested()) {
        savedEsp = g_ctx.esp;
        push32(&g_ctx, g_clientVa);
        push32(&g_ctx, 0xDEAD0007u);
        recomp_dispatch(&g_ctx, renderVa);
        g_ctx.esp = savedEsp;
    }

    return !g_quitReq.load(std::memory_order_acquire) && !hostShimExitRequested();
}

void tbShutdown() {
    if (!g_booted.exchange(false)) return;
    if (g_clientVa) {
        uint32_t vtVa = mem_rd32(g_ctx.mem, g_clientVa);
        uint32_t shutVa = mem_rd32(g_ctx.mem, vtVa + 0x1Cu);  // vtable[7]
        uint32_t savedEsp = g_ctx.esp;
        push32(&g_ctx, 0u);  // errorFlag = 0
        push32(&g_ctx, g_clientVa);
        push32(&g_ctx, 0xDEAD0005u);
        recomp_dispatch(&g_ctx, shutVa);
        g_ctx.esp = savedEsp;

        savedEsp = g_ctx.esp;
        push32(&g_ctx, g_clientVa);
        push32(&g_ctx, 0xDEAD0006u);
        recomp_dispatch(&g_ctx, RECOMP_EXP_DESTROYCLIENT_VA);
        g_ctx.esp = savedEsp;
        g_clientVa = 0;
    }
    tbFlushSaves();
    audiow32Shutdown();
    gl1Shutdown();
    expatResetAll();
}

static bool isGuiWindowVisible(uint32_t guiMgr, uint32_t slotOffset) {
    if (!guiMgr || !guestArena().isReadable(guiMgr + slotOffset, 4u)) return false;
    uint32_t ref = mem_rd32(g_ctx.mem, guiMgr + slotOffset);
    if (!ref || !guestArena().isReadable(ref, 4u)) return false;
    uint32_t win = mem_rd32(g_ctx.mem, ref);
    if (!win || !guestArena().isReadable(win + 0xA4u, 4u)) return false;
    return mem_rd32(g_ctx.mem, win + 0xA4u) != 0u;
}

bool tbIsInMenu() {
    if (!g_booted.load(std::memory_order_acquire) || !g_clientVa) return true;
    uint32_t state = mem_rd32(g_ctx.mem, g_clientVa + 0x24u);
    if (state != 3u) return true;  // still loading / transitioning
    if (!g_inGameplay.load(std::memory_order_acquire)) return true;

    uint32_t gamePtr = mem_rd32(g_ctx.mem, 0x10197ffcu);
    if (gamePtr && guestArena().isReadable(gamePtr + 0x268u, 4u)) {
        if (mem_rd32(g_ctx.mem, gamePtr + 0x268u) == 2u) return true;  // Menu attract mode
    }

    // Check if any modal/menu/overlay window (everything except +0x98 HUD) is visible
    uint32_t guiMgr = mem_rd32(g_ctx.mem, 0x10198920u);
    if (guiMgr) {
        static constexpr uint32_t kMenuWindowSlots[] = {
            0x80u,  // TumblebugsDialogWindow
            0x84u,  // TumblebugsDialogEditWindow
            0x88u,  // TumblebugsMainMenuWindow
            0x8Cu,  // TumblebugsGameMenuWindow (in-game pause MENU)
            0x90u,  // TumblebugsOptionsWindow (Music/SFX sliders)
            0x94u,  // TumblebugsLevelSelectWindow
            0x9Cu,  // TumblebugsRoundStatsWindow
            0xA0u,  // TumblebugsBonusStatsWindow
            0xA4u,  // TumblebugsHighScoresWindow
            0xA8u,  // TumblebugsGameOverWindow
        };
        for (uint32_t off : kMenuWindowSlots) {
            if (isGuiWindowVisible(guiMgr, off)) return true;
        }
    }
    return false;
}

bool tbIsMainMenuVisible() {
    if (!g_booted.load(std::memory_order_acquire) || !g_clientVa) return false;
    uint32_t state = mem_rd32(g_ctx.mem, g_clientVa + 0x24u);
    if (state != 3u) return false;

    uint32_t gamePtr = mem_rd32(g_ctx.mem, 0x10197ffcu);
    if (!gamePtr || !guestArena().isReadable(gamePtr + 0x268u, 4u)) return false;
    if (mem_rd32(g_ctx.mem, gamePtr + 0x268u) != 2u) return false;  // Menu attract mode only

    uint32_t guiMgr = mem_rd32(g_ctx.mem, 0x10198920u);
    if (!isGuiWindowVisible(guiMgr, 0x88u)) return false;  // TumblebugsMainMenuWindow must be open

    static constexpr uint32_t kOverlaySlots[] = {
        0x80u,  // TumblebugsDialogWindow
        0x84u,  // TumblebugsDialogEditWindow (Welcome / New Player)
        0x8Cu,  // TumblebugsGameMenuWindow
        0x90u,  // TumblebugsOptionsWindow
        0x94u,  // TumblebugsLevelSelectWindow
        0x9Cu,  // TumblebugsRoundStatsWindow
        0xA0u,  // TumblebugsBonusStatsWindow
        0xA4u,  // TumblebugsHighScoresWindow
        0xA8u,  // TumblebugsGameOverWindow
    };
    for (uint32_t off : kOverlaySlots) {
        if (isGuiWindowVisible(guiMgr, off)) return false;
    }
    return true;
}

bool tbIsTextInputActive() {
    if (!g_booted.load(std::memory_order_acquire) || !g_clientVa) return false;
    uint32_t state = mem_rd32(g_ctx.mem, g_clientVa + 0x24u);
    if (state != 3u) return false;
    uint32_t guiMgr = mem_rd32(g_ctx.mem, 0x10198920u);
    return isGuiWindowVisible(guiMgr, 0x84u);  // TumblebugsDialogEditWindow
}

void tbFlushSaves() {
    vfs().flushAllWritable();
    registryFlush();
}

void tbRequestQuit() {
    g_quitReq.store(true, std::memory_order_release);
    win32PostQuit();
}

}  // namespace tb
