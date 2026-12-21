#include "win32_common.h"
#include "guest_arena.h"
#include "msvc_eh.h"
#include "vfs_win32.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace tb {

namespace {

constexpr uint32_t kFakeMainHwnd    = 0x00010001u;
constexpr uint32_t kFakeHdc         = 0x00020001u;
constexpr uint32_t kFakeProcessHeap = 0x00030001u;
constexpr uint32_t kFakeOpenGLMod   = 0x6F000000u;

struct FindSession {
    std::vector<std::string> files;
    size_t index = 0;
};

struct FileMapping {
    uint32_t fileHandle = 0;
    size_t maxSize = 0;
};

struct GuestThreadCtrl {
    std::mutex mu;
    std::condition_variable cv;
    bool resumed = true;
    bool finished = false;
};

struct Win32State {
    Win32Config cfg;
    std::mutex mu;
    std::deque<WinMsg> msgQueue;
    std::deque<WinMsg> nextFrameQueue;
    uint8_t keyState[256] = {};
    int32_t cursorX = 512;
    int32_t cursorY = 384;
    uint32_t mainHwnd = kFakeMainHwnd;
    uint32_t wndProcVa = 0;
    uint32_t windowStyle = 0x10CA0000u;
    uint32_t windowUserData = 0;
    std::unordered_map<std::string, uint32_t> classProcs;
    std::atomic<uint32_t> nextTls{1};
    std::unordered_map<uint32_t, std::shared_ptr<std::recursive_mutex>> critSecs;
    std::mutex interlockedMu;
    std::mutex wfdMu;
    std::unordered_map<uint32_t, FindSession> findSessions;
    uint32_t nextFind = 0x30001u;
    std::unordered_map<uint32_t, FileMapping> mappings;
    uint32_t nextMapping = 0x40001u;
    std::unordered_map<uint32_t, std::shared_ptr<GuestThreadCtrl>> threadCtrls;
    uint32_t nextThreadHandle = 0x50001u;
    std::unordered_map<std::string, uint32_t> mutexes;
    uint32_t nextMutex = 0x58001u;
    std::string currentDir = "C:\\Game";
    std::atomic<bool> paused{false};
    std::atomic<bool> quitPosted{false};
    std::atomic<uint64_t> frameCount{0};
    std::chrono::steady_clock::time_point startTime = std::chrono::steady_clock::now();
};

thread_local std::unordered_map<uint32_t, uint32_t> t_tlsValues;

Win32State& w32() {
    static Win32State s;
    return s;
}

std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

void logMsg(const char* s) {
    std::fprintf(stderr, "%s\n", s);
    if (w32().cfg.onLog) w32().cfg.onLog(s);
}

uint32_t packLParam(int32_t x, int32_t y) {
    return (static_cast<uint32_t>(static_cast<uint16_t>(y)) << 16) |
           static_cast<uint32_t>(static_cast<uint16_t>(x));
}

void fillFindData(uint8_t* mem, uint32_t fdVa, const std::string& name) {
    std::memset(mem + fdVa, 0, 320);
    mem_wr32(mem, fdVa + 0, 0x80u);  // FILE_ATTRIBUTE_NORMAL
    size_t n = std::min<size_t>(name.size(), 259);
    std::memcpy(mem + fdVa + 44, name.c_str(), n);
    mem[fdVa + 44 + n] = '\0';
}

void dispatchOneMessage(CpuContext* ctx, const WinMsg& m) {
    uint32_t proc = w32().wndProcVa;
    bool handled = false;
    if (w32().cfg.onClientMessage) {
        handled = w32().cfg.onClientMessage(ctx, m.hwnd, m.message, m.wParam, m.lParam);
    }
    if (!handled && proc != 0) {
        uint32_t savedEsp = ctx->esp;
        push32(ctx, m.lParam);
        push32(ctx, m.wParam);
        push32(ctx, m.message);
        push32(ctx, m.hwnd);
        push32(ctx, 0xDEAD00D1u);
        recomp_dispatch(ctx, proc);
        ctx->esp = savedEsp;
    }
}

void fillSystemTime(uint8_t* mem, uint32_t va, bool local) {
    if (!va) return;
    std::time_t now = std::time(nullptr);
    std::tm tmBuf{};
    if (local) localtime_r(&now, &tmBuf);
    else gmtime_r(&now, &tmBuf);
    mem_wr16(mem, va + 0, static_cast<uint16_t>(tmBuf.tm_year + 1900));
    mem_wr16(mem, va + 2, static_cast<uint16_t>(tmBuf.tm_mon + 1));
    mem_wr16(mem, va + 4, static_cast<uint16_t>(tmBuf.tm_wday));
    mem_wr16(mem, va + 6, static_cast<uint16_t>(tmBuf.tm_mday));
    mem_wr16(mem, va + 8, static_cast<uint16_t>(tmBuf.tm_hour));
    mem_wr16(mem, va + 10, static_cast<uint16_t>(tmBuf.tm_min));
    mem_wr16(mem, va + 12, static_cast<uint16_t>(tmBuf.tm_sec));
    mem_wr16(mem, va + 14, 0u);
}

}  // namespace

void win32Init(const Win32Config& cfg) {
    auto& s = w32();
    std::lock_guard<std::mutex> lk(s.mu);
    s.cfg = cfg;
    s.msgQueue.clear();
    s.nextFrameQueue.clear();
    std::memset(s.keyState, 0, sizeof(s.keyState));
    s.cursorX = static_cast<int32_t>(cfg.screenWidth / 2);
    s.cursorY = static_cast<int32_t>(cfg.screenHeight / 2);
    s.wndProcVa = 0;
    s.paused.store(false, std::memory_order_release);
    s.quitPosted.store(false, std::memory_order_release);
    s.frameCount.store(0, std::memory_order_release);
    s.startTime = std::chrono::steady_clock::now();
}

Win32Config& win32Config() { return w32().cfg; }

void win32PostMessage(uint32_t msg, uint32_t wParam, uint32_t lParam) {
    auto& s = w32();
    std::lock_guard<std::mutex> lk(s.mu);
    if (msg == 0x0012u) s.quitPosted.store(true, std::memory_order_release);
    s.msgQueue.push_back(WinMsg{s.mainHwnd, msg, wParam, lParam, win32TicksMs(), s.cursorX, s.cursorY});
}

void win32PostMouseMove(int32_t x, int32_t y, uint32_t flags) {
    auto& s = w32();
    std::lock_guard<std::mutex> lk(s.mu);
    s.cursorX = x;
    s.cursorY = y;
    s.msgQueue.push_back(WinMsg{s.mainHwnd, 0x0200u, flags, packLParam(x, y), win32TicksMs(), x, y});
}

void win32PostMouseButton(int buttonIndex, bool down, int32_t x, int32_t y) {
    auto& s = w32();
    std::lock_guard<std::mutex> lk(s.mu);
    uint32_t msg = 0;
    uint32_t wp = 0;
    if (buttonIndex == 0) {
        msg = down ? 0x0201u : 0x0202u;
        wp = down ? 1u : 0u;
    } else if (buttonIndex == 1) {
        msg = down ? 0x0204u : 0x0205u;
        wp = down ? 2u : 0u;
    } else {
        return;
    }
    int32_t mx = (x >= 0) ? x : s.cursorX;
    int32_t my = (y >= 0) ? y : s.cursorY;
    if (down) {
        s.cursorX = mx;
        s.cursorY = my;
        s.msgQueue.push_back(WinMsg{s.mainHwnd, 0x0200u, wp, packLParam(mx, my), win32TicksMs(), mx, my, 0u});
    }
    s.msgQueue.push_back(WinMsg{s.mainHwnd, msg, wp, packLParam(mx, my), win32TicksMs(), mx, my, 0u});
}

void win32PostMouseTap(int buttonIndex, int32_t x, int32_t y) {
    auto& s = w32();
    std::lock_guard<std::mutex> lk(s.mu);
    uint32_t downMsg = 0, upMsg = 0, downWp = 0;
    if (buttonIndex == 0) {
        downMsg = 0x0201u; upMsg = 0x0202u; downWp = 1u;
    } else if (buttonIndex == 1) {
        downMsg = 0x0204u; upMsg = 0x0205u; downWp = 2u;
    } else {
        return;
    }
    int32_t mx = (x >= 0) ? x : s.cursorX;
    int32_t my = (y >= 0) ? y : s.cursorY;
    uint32_t t = win32TicksMs();
    if (x >= 0 && y >= 0) {
        s.cursorX = mx;
        s.cursorY = my;
        s.msgQueue.push_back(WinMsg{s.mainHwnd, 0x0200u, 0u, packLParam(mx, my), t, mx, my, 0u});
    }
    s.msgQueue.push_back(WinMsg{s.mainHwnd, downMsg, downWp, packLParam(mx, my), t, mx, my, 0u});
    s.nextFrameQueue.push_back(WinMsg{s.mainHwnd, upMsg, 0u, packLParam(mx, my), t, mx, my, 0u});
}

void win32PostKey(uint32_t vk, bool down, uint32_t ch) {
    auto& s = w32();
    std::lock_guard<std::mutex> lk(s.mu);
    uint32_t msg = down ? 0x0100u : 0x0101u;
    uint32_t lp = down ? 1u : 0xC0000001u;
    s.msgQueue.push_back(WinMsg{s.mainHwnd, msg, vk, lp, win32TicksMs(), s.cursorX, s.cursorY, ch});
    if (down && ch != 0) {
        s.msgQueue.push_back(WinMsg{s.mainHwnd, 0x0102u /* WM_CHAR */, ch, 1u, win32TicksMs(), s.cursorX, s.cursorY, ch});
    }
}

void win32PostQuit() { win32PostMessage(0x0012u, 0, 0); }

bool win32PumpMessages(CpuContext* ctx) {
    std::deque<WinMsg> batch;
    {
        auto& s = w32();
        std::lock_guard<std::mutex> lk(s.mu);
        batch.swap(s.msgQueue);
        while (!s.nextFrameQueue.empty()) {
            s.msgQueue.push_back(s.nextFrameQueue.front());
            s.nextFrameQueue.pop_front();
        }
    }
    for (const auto& m : batch) {
        {
            auto& s = w32();
            std::lock_guard<std::mutex> lk(s.mu);
            if (m.message == 0x0100u || m.message == 0x0101u) {
                bool down = (m.message == 0x0100u);
                if (m.wParam < 256) s.keyState[m.wParam] = down ? 0x80u : 0x00u;
                if (down && m.extraChar >= 'A' && m.extraChar <= 'Z') {
                    s.keyState[0x10] = 0x80u;
                } else if (down && m.extraChar >= 'a' && m.extraChar <= 'z') {
                    s.keyState[0x10] = 0x00u;
                }
            } else if (m.message == 0x0201u || m.message == 0x0202u) {
                s.keyState[0x01] = (m.message == 0x0201u) ? 0x80u : 0x00u;
            } else if (m.message == 0x0204u || m.message == 0x0205u) {
                s.keyState[0x02] = (m.message == 0x0204u) ? 0x80u : 0x00u;
            }
        }
        if (m.message == 0x0012u) return false;
        dispatchOneMessage(ctx, m);
    }
    return !w32().quitPosted.load(std::memory_order_acquire);
}

uint32_t win32MainHwnd() { return w32().mainHwnd; }
uint32_t win32MainWndProc() { return w32().wndProcVa; }

uint32_t win32TicksMs() {
    auto now = std::chrono::steady_clock::now();
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now - w32().startTime).count());
}

void win32SetPaused(bool paused) { w32().paused.store(paused, std::memory_order_release); }
bool win32IsPaused() { return w32().paused.load(std::memory_order_acquire); }
void win32NotifyFramePresented() { w32().frameCount.fetch_add(1, std::memory_order_relaxed); }
uint64_t win32FrameCount() { return w32().frameCount.load(std::memory_order_relaxed); }

}  // namespace tb

extern "C" {

using namespace tb;

void recomp_import_call(CpuContext* ctx, uint32_t iat_va, const char* dll, const char* sym) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "[FATAL] Unimplemented import %s!%s (iat=0x%08x)", dll, sym, iat_va);
    logMsg(buf);
    std::abort();
}

void recomp_unimplemented(CpuContext* ctx, uint32_t va, const char* msg) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "[FATAL] recomp_unimplemented @ 0x%08x: %s (esp=0x%08x)",
                  va, msg ? msg : "", ctx ? ctx->esp : 0u);
    logMsg(buf);
    std::abort();
}

// ==================== DDRAW.dll (intentionally fail -> OpenGL fallback) ====================

void imp_DDRAW_DirectDrawEnumerateExA(CpuContext* ctx) { w32_ret(ctx, 3, 0x80004005u); }
void imp_DDRAW_DirectDrawCreateEx(CpuContext* ctx)     { w32_ret(ctx, 4, 0x80004005u); }

// ==================== KERNEL32.dll ====================

void imp_KERNEL32_GetVersion(CpuContext* ctx) { w32_ret(ctx, 0, 0x0A280105u); }  // WinXP 5.1.2600
void imp_KERNEL32_GetVersionExA(CpuContext* ctx) {
    uint32_t p = w32_arg(ctx, 0);
    if (p) {
        uint32_t sz = mem_rd32(ctx->mem, p);
        if (sz >= 148) {
            std::memset(ctx->mem + p + 4, 0, sz - 4);
            mem_wr32(ctx->mem, p + 4, 5u);
            mem_wr32(ctx->mem, p + 8, 1u);
            mem_wr32(ctx->mem, p + 12, 2600u);
            mem_wr32(ctx->mem, p + 16, 2u);
        }
    }
    w32_ret(ctx, 1, 1u);
}

void imp_KERNEL32_GetCommandLineA(CpuContext* ctx) { w32_ret(ctx, 0, guestArena().cmdLineVa()); }
void imp_KERNEL32_GetEnvironmentStrings(CpuContext* ctx) { w32_ret(ctx, 0, guestArena().envAVa()); }
void imp_KERNEL32_GetEnvironmentStringsW(CpuContext* ctx) { w32_ret(ctx, 0, guestArena().envWVa()); }
void imp_KERNEL32_FreeEnvironmentStringsA(CpuContext* ctx) { w32_ret(ctx, 1, 1u); }
void imp_KERNEL32_FreeEnvironmentStringsW(CpuContext* ctx) { w32_ret(ctx, 1, 1u); }
void imp_KERNEL32_SetEnvironmentVariableA(CpuContext* ctx) { w32_ret(ctx, 2, 1u); }
void imp_KERNEL32_GetStartupInfoA(CpuContext* ctx) {
    uint32_t p = w32_arg(ctx, 0);
    if (p) { std::memset(ctx->mem + p, 0, 68); mem_wr32(ctx->mem, p, 68u); }
    w32_ret(ctx, 1, 0u);
}
void imp_KERNEL32_GetModuleHandleA(CpuContext* ctx) {
    uint32_t nameVa = w32_arg(ctx, 0);
    if (nameVa == 0) { w32_ret(ctx, 1, kGuestImageBase); return; }
    std::string nm = toLower(w32_read_cstr(ctx->mem, nameVa));
    if (nm.find("opengl32") != std::string::npos) { w32_ret(ctx, 1, kFakeOpenGLMod); return; }
    w32_ret(ctx, 1, kGuestImageBase);
}
void imp_KERNEL32_GetModuleFileNameA(CpuContext* ctx) {
    uint32_t buf = w32_arg(ctx, 1);
    uint32_t cap = w32_arg(ctx, 2);
    std::string path = "C:\\Game\\" + w32().cfg.exeName;
    uint32_t n = static_cast<uint32_t>(std::min<size_t>(path.size(), cap ? cap - 1 : 0));
    if (buf && cap) { std::memcpy(ctx->mem + buf, path.c_str(), n); ctx->mem[buf + n] = '\0'; }
    w32_ret(ctx, 3, n);
}
void imp_KERNEL32_GetWindowsDirectoryA(CpuContext* ctx) {
    uint32_t buf = w32_arg(ctx, 0), cap = w32_arg(ctx, 1);
    const char* s = "C:\\Windows";
    uint32_t n = static_cast<uint32_t>(std::min<size_t>(std::strlen(s), cap ? cap - 1 : 0));
    if (buf && cap) { std::memcpy(ctx->mem + buf, s, n); ctx->mem[buf + n] = '\0'; }
    w32_ret(ctx, 2, static_cast<uint32_t>(std::strlen(s)));
}
void imp_KERNEL32_SetCurrentDirectoryA(CpuContext* ctx) {
    std::string d = w32_read_cstr(ctx->mem, w32_arg(ctx, 0));
    if (!d.empty()) w32().currentDir = d;
    w32_ret(ctx, 1, 1u);
}

void imp_KERNEL32_LoadLibraryA(CpuContext* ctx) {
    std::string nm = toLower(w32_read_cstr(ctx->mem, w32_arg(ctx, 0)));
    if (nm.find("opengl32") != std::string::npos) { w32_ret(ctx, 1, kFakeOpenGLMod); return; }
    if (nm.find("ddraw") != std::string::npos || nm.find("d3d") != std::string::npos) {
        w32_ret(ctx, 1, 0u);  // Force OpenGL renderer
        return;
    }
    w32_ret(ctx, 1, 0x6E000000u);
}
void imp_KERNEL32_FreeLibrary(CpuContext* ctx) { w32_ret(ctx, 1, 1u); }
void imp_KERNEL32_GetProcAddress(CpuContext* ctx) {
    uint32_t hMod = w32_arg(ctx, 0);
    uint32_t procArg = w32_arg(ctx, 1);
    if (procArg < 0x10000u) { w32_ret(ctx, 2, 0u); return; }
    std::string sym = w32_read_cstr(ctx->mem, procArg);
    if (hMod == kFakeOpenGLMod || sym.rfind("gl", 0) == 0 || sym.rfind("wgl", 0) == 0) {
        if (w32().cfg.onResolveOpenGLProc) {
            w32_ret(ctx, 2, w32().cfg.onResolveOpenGLProc(sym.c_str()));
            return;
        }
    }
    w32_ret(ctx, 2, 0u);
}
void imp_KERNEL32_DisableThreadLibraryCalls(CpuContext* ctx) { w32_ret(ctx, 1, 1u); }

void imp_KERNEL32_GetProcessHeap(CpuContext* ctx) { w32_ret(ctx, 0, kFakeProcessHeap); }
void imp_KERNEL32_HeapCreate(CpuContext* ctx)     { w32_ret(ctx, 3, kFakeProcessHeap); }
void imp_KERNEL32_HeapDestroy(CpuContext* ctx)    { w32_ret(ctx, 1, 1u); }
void imp_KERNEL32_HeapAlloc(CpuContext* ctx) {
    uint32_t flags = w32_arg(ctx, 1), sz = w32_arg(ctx, 2);
    w32_ret(ctx, 3, guestArena().alloc(sz, (flags & 8u) != 0));
}
void imp_KERNEL32_HeapReAlloc(CpuContext* ctx) {
    uint32_t flags = w32_arg(ctx, 1), ptr = w32_arg(ctx, 2), sz = w32_arg(ctx, 3);
    w32_ret(ctx, 4, guestArena().realloc(ptr, sz, (flags & 8u) != 0));
}
void imp_KERNEL32_HeapFree(CpuContext* ctx) {
    w32_ret(ctx, 3, guestArena().free(w32_arg(ctx, 2)) ? 1u : 0u);
}
void imp_KERNEL32_HeapSize(CpuContext* ctx) {
    w32_ret(ctx, 3, static_cast<uint32_t>(guestArena().blockSize(w32_arg(ctx, 2))));
}
void imp_KERNEL32_GlobalAlloc(CpuContext* ctx) {
    uint32_t flags = w32_arg(ctx, 0), sz = w32_arg(ctx, 1);
    w32_ret(ctx, 2, guestArena().alloc(sz, (flags & 0x40u) != 0));
}
void imp_KERNEL32_GlobalFree(CpuContext* ctx) {
    guestArena().free(w32_arg(ctx, 0));
    w32_ret(ctx, 1, 0u);
}
void imp_KERNEL32_LocalAlloc(CpuContext* ctx) {
    uint32_t flags = w32_arg(ctx, 0), sz = w32_arg(ctx, 1);
    w32_ret(ctx, 2, guestArena().alloc(sz, (flags & 0x40u) != 0));
}
void imp_KERNEL32_LocalFree(CpuContext* ctx) {
    guestArena().free(w32_arg(ctx, 0));
    w32_ret(ctx, 1, 0u);
}
void imp_KERNEL32_VirtualAlloc(CpuContext* ctx) {
    w32_ret(ctx, 4, guestArena().virtualAlloc(w32_arg(ctx, 0), w32_arg(ctx, 1)));
}
void imp_KERNEL32_VirtualFree(CpuContext* ctx) {
    w32_ret(ctx, 3, guestArena().virtualFree(w32_arg(ctx, 0)) ? 1u : 0u);
}

void imp_KERNEL32_IsBadReadPtr(CpuContext* ctx)  { w32_ret(ctx, 2, guestArena().isReadable(w32_arg(ctx, 0), w32_arg(ctx, 1)) ? 0u : 1u); }
void imp_KERNEL32_IsBadWritePtr(CpuContext* ctx) { w32_ret(ctx, 2, guestArena().isWritable(w32_arg(ctx, 0), w32_arg(ctx, 1)) ? 0u : 1u); }
void imp_KERNEL32_IsBadCodePtr(CpuContext* ctx)  { w32_ret(ctx, 1, w32_arg(ctx, 0) == 0 ? 1u : 0u); }

static std::shared_ptr<std::recursive_mutex> getOrCreateCritSec(uint32_t csVa) {
    auto& s = w32();
    std::lock_guard<std::mutex> lk(s.mu);
    auto& ptr = s.critSecs[csVa];
    if (!ptr) ptr = std::make_shared<std::recursive_mutex>();
    return ptr;
}

void imp_KERNEL32_InitializeCriticalSection(CpuContext* ctx) {
    uint32_t csVa = w32_arg(ctx, 0);
    if (csVa) (void)getOrCreateCritSec(csVa);
    w32_ret(ctx, 1, 0u);
}
void imp_KERNEL32_DeleteCriticalSection(CpuContext* ctx) {
    uint32_t csVa = w32_arg(ctx, 0);
    if (csVa) {
        auto& s = w32();
        std::lock_guard<std::mutex> lk(s.mu);
        s.critSecs.erase(csVa);
    }
    w32_ret(ctx, 1, 0u);
}
void imp_KERNEL32_EnterCriticalSection(CpuContext* ctx) {
    uint32_t csVa = w32_arg(ctx, 0);
    if (csVa) {
        auto mtx = getOrCreateCritSec(csVa);
        mtx->lock();
    }
    w32_ret(ctx, 1, 0u);
}
void imp_KERNEL32_LeaveCriticalSection(CpuContext* ctx) {
    uint32_t csVa = w32_arg(ctx, 0);
    if (csVa) {
        std::shared_ptr<std::recursive_mutex> mtx;
        {
            auto& s = w32();
            std::lock_guard<std::mutex> lk(s.mu);
            auto it = s.critSecs.find(csVa);
            if (it != s.critSecs.end()) mtx = it->second;
        }
        if (mtx) mtx->unlock();
    }
    w32_ret(ctx, 1, 0u);
}

void imp_KERNEL32_InterlockedIncrement(CpuContext* ctx) {
    uint32_t va = w32_arg(ctx, 0);
    int32_t v = 0;
    if ((va & 3u) == 0u) {
        v = static_cast<int32_t>(__atomic_add_fetch(reinterpret_cast<uint32_t*>(ctx->mem + va), 1u, __ATOMIC_SEQ_CST));
    } else {
        std::lock_guard<std::mutex> lk(w32().interlockedMu);
        v = static_cast<int32_t>(mem_rd32(ctx->mem, va)) + 1;
        mem_wr32(ctx->mem, va, static_cast<uint32_t>(v));
    }
    w32_ret(ctx, 1, static_cast<uint32_t>(v));
}
void imp_KERNEL32_InterlockedDecrement(CpuContext* ctx) {
    uint32_t va = w32_arg(ctx, 0);
    int32_t v = 0;
    if ((va & 3u) == 0u) {
        v = static_cast<int32_t>(__atomic_sub_fetch(reinterpret_cast<uint32_t*>(ctx->mem + va), 1u, __ATOMIC_SEQ_CST));
    } else {
        std::lock_guard<std::mutex> lk(w32().interlockedMu);
        v = static_cast<int32_t>(mem_rd32(ctx->mem, va)) - 1;
        mem_wr32(ctx->mem, va, static_cast<uint32_t>(v));
    }
    w32_ret(ctx, 1, static_cast<uint32_t>(v));
}
void imp_KERNEL32_InterlockedExchange(CpuContext* ctx) {
    uint32_t va = w32_arg(ctx, 0), nv = w32_arg(ctx, 1);
    uint32_t old = 0;
    if ((va & 3u) == 0u) {
        old = __atomic_exchange_n(reinterpret_cast<uint32_t*>(ctx->mem + va), nv, __ATOMIC_SEQ_CST);
    } else {
        std::lock_guard<std::mutex> lk(w32().interlockedMu);
        old = mem_rd32(ctx->mem, va);
        mem_wr32(ctx->mem, va, nv);
    }
    w32_ret(ctx, 2, old);
}

void imp_KERNEL32_TlsAlloc(CpuContext* ctx) {
    uint32_t idx = w32().nextTls.fetch_add(1u, std::memory_order_relaxed);
    t_tlsValues[idx] = 0u;
    w32_ret(ctx, 0, idx);
}
void imp_KERNEL32_TlsFree(CpuContext* ctx) {
    t_tlsValues.erase(w32_arg(ctx, 0));
    w32_ret(ctx, 1, 1u);
}
void imp_KERNEL32_TlsGetValue(CpuContext* ctx) {
    auto it = t_tlsValues.find(w32_arg(ctx, 0));
    ctx->last_error = 0u;
    w32_ret(ctx, 1, it != t_tlsValues.end() ? it->second : 0u);
}
void imp_KERNEL32_TlsSetValue(CpuContext* ctx) {
    t_tlsValues[w32_arg(ctx, 0)] = w32_arg(ctx, 1);
    w32_ret(ctx, 2, 1u);
}

void imp_KERNEL32_GetLastError(CpuContext* ctx) { w32_ret(ctx, 0, ctx->last_error); }
void imp_KERNEL32_SetLastError(CpuContext* ctx) { ctx->last_error = w32_arg(ctx, 0); w32_ret(ctx, 1, 0u); }
void imp_KERNEL32_GetCurrentProcess(CpuContext* ctx)  { w32_ret(ctx, 0, 0xFFFFFFFFu); }
void imp_KERNEL32_GetCurrentThread(CpuContext* ctx)   { w32_ret(ctx, 0, 0xFFFFFFFEu); }
void imp_KERNEL32_GetCurrentThreadId(CpuContext* ctx) {
    static thread_local uint32_t tid = []() {
        static std::atomic<uint32_t> nxt{1001u};
        return nxt.fetch_add(1u);
    }();
    w32_ret(ctx, 0, tid);
}

void imp_KERNEL32_CreateThread(CpuContext* ctx) {
    uint32_t startVa = w32_arg(ctx, 2);
    uint32_t param = w32_arg(ctx, 3);
    uint32_t flags = w32_arg(ctx, 4);
    uint32_t tidOut = w32_arg(ctx, 5);
    uint32_t stackTop = 0, tebVa = 0;
    if (!guestArena().allocThreadSlot(stackTop, tebVa)) {
        w32_ret(ctx, 6, 0u);
        return;
    }
    auto ctrl = std::make_shared<GuestThreadCtrl>();
    ctrl->resumed = ((flags & 0x00000004u) == 0u);  // CREATE_SUSPENDED
    uint32_t h = 0;
    {
        auto& s = w32(); std::lock_guard<std::mutex> lk(s.mu);
        h = s.nextThreadHandle++;
        if (tidOut) mem_wr32(ctx->mem, tidOut, h);
        s.threadCtrls[h] = ctrl;
    }
    std::thread([startVa, param, stackTop, tebVa, ctrl]() {
        {
            std::unique_lock<std::mutex> lk(ctrl->mu);
            ctrl->cv.wait(lk, [&]() { return ctrl->resumed; });
        }
        CpuContext tctx{};
        tctx.mem = guestArena().base();
        tctx.esp = stackTop;
        tctx.fs0 = 0xFFFFFFFFu;
        tctx.teb_self = tebVa;
        tctx.fpu_cw = 0x027Fu;
        push32(&tctx, param);
        push32(&tctx, 0xDEAD0077u);
        recomp_dispatch(&tctx, startVa);
        {
            std::lock_guard<std::mutex> lk(ctrl->mu);
            ctrl->finished = true;
        }
        ctrl->cv.notify_all();
    }).detach();
    w32_ret(ctx, 6, h);
}
void imp_KERNEL32_ResumeThread(CpuContext* ctx) {
    uint32_t h = w32_arg(ctx, 0);
    std::shared_ptr<GuestThreadCtrl> ctrl;
    {
        auto& s = w32(); std::lock_guard<std::mutex> lk(s.mu);
        auto it = s.threadCtrls.find(h);
        if (it != s.threadCtrls.end()) ctrl = it->second;
    }
    if (ctrl) {
        {
            std::lock_guard<std::mutex> lk(ctrl->mu);
            ctrl->resumed = true;
        }
        ctrl->cv.notify_all();
    }
    w32_ret(ctx, 1, 1u);
}
void imp_KERNEL32_ExitThread(CpuContext* ctx)   { w32_ret(ctx, 1, 0u); }

void imp_KERNEL32_CreateMutexA(CpuContext* ctx) {
    std::string nm = w32_read_cstr(ctx->mem, w32_arg(ctx, 2));
    auto& s = w32(); std::lock_guard<std::mutex> lk(s.mu);
    if (!nm.empty() && s.mutexes.count(nm)) {
        ctx->last_error = 183u;  // ERROR_ALREADY_EXISTS
        w32_ret(ctx, 3, s.mutexes[nm]);
        return;
    }
    uint32_t h = s.nextMutex++;
    if (!nm.empty()) s.mutexes[nm] = h;
    ctx->last_error = 0u;
    w32_ret(ctx, 3, h);
}
void imp_KERNEL32_OpenMutexA(CpuContext* ctx) {
    std::string nm = w32_read_cstr(ctx->mem, w32_arg(ctx, 2));
    auto& s = w32(); std::lock_guard<std::mutex> lk(s.mu);
    auto it = s.mutexes.find(nm);
    if (it == s.mutexes.end()) { ctx->last_error = 2u; w32_ret(ctx, 3, 0u); return; }
    w32_ret(ctx, 3, it->second);
}

void imp_KERNEL32_Sleep(CpuContext* ctx) {
    uint32_t ms = w32_arg(ctx, 0);
    if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(std::min<uint32_t>(ms, 50u)));
    w32_ret(ctx, 1, 0u);
}

void imp_KERNEL32_QueryPerformanceFrequency(CpuContext* ctx) {
    uint32_t va = w32_arg(ctx, 0);
    if (va) mem_wr64(ctx->mem, va, 1000000ULL);
    w32_ret(ctx, 1, 1u);
}
void imp_KERNEL32_QueryPerformanceCounter(CpuContext* ctx) {
    uint32_t va = w32_arg(ctx, 0);
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - w32().startTime).count();
    if (va) mem_wr64(ctx->mem, va, static_cast<uint64_t>(us));
    w32_ret(ctx, 1, 1u);
}
void imp_KERNEL32_GetSystemTime(CpuContext* ctx) { fillSystemTime(ctx->mem, w32_arg(ctx, 0), false); w32_ret(ctx, 1, 0u); }
void imp_KERNEL32_GetLocalTime(CpuContext* ctx)  { fillSystemTime(ctx->mem, w32_arg(ctx, 0), true);  w32_ret(ctx, 1, 0u); }
void imp_KERNEL32_GetTimeZoneInformation(CpuContext* ctx) {
    uint32_t p = w32_arg(ctx, 0);
    if (p) std::memset(ctx->mem + p, 0, 172);
    w32_ret(ctx, 1, 0u);
}
void imp_KERNEL32_FileTimeToLocalFileTime(CpuContext* ctx) {
    uint32_t in = w32_arg(ctx, 0), out = w32_arg(ctx, 1);
    if (in && out) mem_wr64(ctx->mem, out, mem_rd64(ctx->mem, in));
    w32_ret(ctx, 2, 1u);
}
void imp_KERNEL32_FileTimeToSystemTime(CpuContext* ctx) {
    fillSystemTime(ctx->mem, w32_arg(ctx, 1), true);
    w32_ret(ctx, 2, 1u);
}

// File I/O (routed through VfsWin32)
void imp_KERNEL32_GetStdHandle(CpuContext* ctx)   { w32_ret(ctx, 1, 0x10u); }
void imp_KERNEL32_SetStdHandle(CpuContext* ctx)   { w32_ret(ctx, 2, 1u); }
void imp_KERNEL32_SetHandleCount(CpuContext* ctx) { w32_ret(ctx, 1, w32_arg(ctx, 0)); }
void imp_KERNEL32_GetFileType(CpuContext* ctx)    { w32_ret(ctx, 1, 1u); /* FILE_TYPE_DISK */ }

void imp_KERNEL32_CreateFileA(CpuContext* ctx) {
    std::string path = w32_read_cstr(ctx->mem, w32_arg(ctx, 0));
    uint32_t access = w32_arg(ctx, 1);
    uint32_t disp = w32_arg(ctx, 4);
    uint32_t h = vfs().openFile(path, access, disp);
    if (h == 0xFFFFFFFFu) ctx->last_error = 2u;
    else ctx->last_error = 0u;
    w32_ret(ctx, 7, h);
}
void imp_KERNEL32_ReadFile(CpuContext* ctx) {
    uint32_t h = w32_arg(ctx, 0), buf = w32_arg(ctx, 1), n = w32_arg(ctx, 2), outN = w32_arg(ctx, 3);
    uint32_t got = 0;
    bool ok = vfs().readFile(h, ctx->mem + buf, n, got);
    if (outN) mem_wr32(ctx->mem, outN, got);
    w32_ret(ctx, 5, ok ? 1u : 0u);
}
void imp_KERNEL32_WriteFile(CpuContext* ctx) {
    uint32_t h = w32_arg(ctx, 0), buf = w32_arg(ctx, 1), n = w32_arg(ctx, 2), outN = w32_arg(ctx, 3);
    if (h == 0x10u) {
        if (outN) mem_wr32(ctx->mem, outN, n);
        w32_ret(ctx, 5, 1u);
        return;
    }
    uint32_t wr = 0;
    bool ok = vfs().writeFile(h, ctx->mem + buf, n, wr);
    if (outN) mem_wr32(ctx->mem, outN, wr);
    w32_ret(ctx, 5, ok ? 1u : 0u);
}
void imp_KERNEL32_SetFilePointer(CpuContext* ctx) {
    uint32_t h = w32_arg(ctx, 0);
    int32_t lo = static_cast<int32_t>(w32_arg(ctx, 1));
    uint32_t hiVa = w32_arg(ctx, 2);
    uint32_t method = w32_arg(ctx, 3);
    int64_t off = lo;
    if (hiVa) {
        int32_t hi = static_cast<int32_t>(mem_rd32(ctx->mem, hiVa));
        off = (static_cast<int64_t>(hi) << 32) | static_cast<uint32_t>(lo);
    }
    int64_t res = vfs().seekFile(h, off, method);
    if (res < 0) { w32_ret(ctx, 4, 0xFFFFFFFFu); return; }
    if (hiVa) mem_wr32(ctx->mem, hiVa, static_cast<uint32_t>(static_cast<uint64_t>(res) >> 32));
    w32_ret(ctx, 4, static_cast<uint32_t>(res & 0xFFFFFFFFu));
}
void imp_KERNEL32_GetFileSize(CpuContext* ctx) {
    uint32_t h = w32_arg(ctx, 0), hiVa = w32_arg(ctx, 1);
    int64_t sz = vfs().fileSize(h);
    if (sz < 0) { w32_ret(ctx, 2, 0xFFFFFFFFu); return; }
    if (hiVa) mem_wr32(ctx->mem, hiVa, static_cast<uint32_t>(static_cast<uint64_t>(sz) >> 32));
    w32_ret(ctx, 2, static_cast<uint32_t>(sz & 0xFFFFFFFFu));
}
void imp_KERNEL32_SetEndOfFile(CpuContext* ctx) {
    w32_ret(ctx, 1, vfs().setEndOfFile(w32_arg(ctx, 0)) ? 1u : 0u);
}
void imp_KERNEL32_FlushFileBuffers(CpuContext* ctx) {
    vfs().flushFile(w32_arg(ctx, 0));
    w32_ret(ctx, 1, 1u);
}
void imp_KERNEL32_CloseHandle(CpuContext* ctx) {
    uint32_t h = w32_arg(ctx, 0);
    if (h >= 0x40000u && h < 0x50000u) {
        std::lock_guard<std::mutex> lk(w32().mu);
        w32().mappings.erase(h);
        w32_ret(ctx, 1, 1u);
        return;
    }
    vfs().closeFile(h);
    w32_ret(ctx, 1, 1u);
}
void imp_KERNEL32_DeleteFileA(CpuContext* ctx) {
    w32_ret(ctx, 1, vfs().deleteFile(w32_read_cstr(ctx->mem, w32_arg(ctx, 0))) ? 1u : 0u);
}
void imp_KERNEL32_CreateDirectoryA(CpuContext* ctx) {
    w32_ret(ctx, 2, vfs().createDirectory(w32_read_cstr(ctx->mem, w32_arg(ctx, 0))) ? 1u : 0u);
}

void imp_KERNEL32_CreateFileMappingA(CpuContext* ctx) {
    uint32_t hFile = w32_arg(ctx, 0);
    uint32_t maxLo = w32_arg(ctx, 4);
    auto& s = w32(); std::lock_guard<std::mutex> lk(s.mu);
    uint32_t mh = s.nextMapping++;
    s.mappings[mh] = FileMapping{hFile, maxLo};
    w32_ret(ctx, 6, mh);
}
void imp_KERNEL32_MapViewOfFile(CpuContext* ctx) {
    uint32_t mh = w32_arg(ctx, 0);
    uint32_t offHi = w32_arg(ctx, 2), offLo = w32_arg(ctx, 3);
    uint32_t nBytes = w32_arg(ctx, 4);
    uint32_t hFile = 0;
    {
        auto& s = w32(); std::lock_guard<std::mutex> lk(s.mu);
        auto it = s.mappings.find(mh);
        if (it == s.mappings.end()) { w32_ret(ctx, 5, 0u); return; }
        hFile = it->second.fileHandle;
    }
    int fd = -1; int64_t baseOff = 0, len = 0;
    if (!vfs().getFileMmapInfo(hFile, fd, baseOff, len)) { w32_ret(ctx, 5, 0u); return; }
    int64_t reqOff = (static_cast<int64_t>(offHi) << 32) | offLo;
    size_t mapLen = (nBytes == 0) ? static_cast<size_t>(std::max<int64_t>(0, len - reqOff)) : nBytes;
    w32_ret(ctx, 5, guestArena().mapFileReadOnly(fd, baseOff + reqOff, mapLen));
}
void imp_KERNEL32_UnmapViewOfFile(CpuContext* ctx) {
    w32_ret(ctx, 1, guestArena().unmapFileView(w32_arg(ctx, 0)) ? 1u : 0u);
}

void imp_KERNEL32_FindFirstFileA(CpuContext* ctx) {
    std::string pat = w32_read_cstr(ctx->mem, w32_arg(ctx, 0));
    uint32_t fdVa = w32_arg(ctx, 1);
    auto matches = vfs().findMatching(pat);
    if (matches.empty()) { ctx->last_error = 2u; w32_ret(ctx, 2, 0xFFFFFFFFu); return; }
    fillFindData(ctx->mem, fdVa, matches[0]);
    auto& s = w32(); std::lock_guard<std::mutex> lk(s.mu);
    uint32_t h = s.nextFind++;
    s.findSessions[h] = FindSession{std::move(matches), 1};
    w32_ret(ctx, 2, h);
}
void imp_KERNEL32_FindNextFileA(CpuContext* ctx) {
    uint32_t h = w32_arg(ctx, 0), fdVa = w32_arg(ctx, 1);
    auto& s = w32(); std::lock_guard<std::mutex> lk(s.mu);
    auto it = s.findSessions.find(h);
    if (it == s.findSessions.end() || it->second.index >= it->second.files.size()) {
        ctx->last_error = 18u;
        w32_ret(ctx, 2, 0u);
        return;
    }
    fillFindData(ctx->mem, fdVa, it->second.files[it->second.index++]);
    w32_ret(ctx, 2, 1u);
}
void imp_KERNEL32_FindClose(CpuContext* ctx) {
    auto& s = w32(); std::lock_guard<std::mutex> lk(s.mu);
    s.findSessions.erase(w32_arg(ctx, 0));
    w32_ret(ctx, 1, 1u);
}

// Resources (stubbed safely if not needed)
void imp_KERNEL32_FindResourceA(CpuContext* ctx)  { w32_ret(ctx, 3, 0u); }
void imp_KERNEL32_LoadResource(CpuContext* ctx)   { w32_ret(ctx, 2, 0u); }
void imp_KERNEL32_LockResource(CpuContext* ctx)   { w32_ret(ctx, 1, 0u); }
void imp_KERNEL32_SizeofResource(CpuContext* ctx) { w32_ret(ctx, 2, 0u); }

// Process & Exceptions
void imp_KERNEL32_CreateProcessA(CpuContext* ctx)     { w32_ret(ctx, 10, 0u); }
void imp_KERNEL32_GetExitCodeProcess(CpuContext* ctx) {
    uint32_t out = w32_arg(ctx, 1);
    if (out) mem_wr32(ctx->mem, out, 0u);
    w32_ret(ctx, 2, 1u);
}
void imp_KERNEL32_SetConsoleCtrlHandler(CpuContext* ctx)      { w32_ret(ctx, 2, 1u); }
void imp_KERNEL32_SetUnhandledExceptionFilter(CpuContext* ctx){ w32_ret(ctx, 1, 0u); }
void imp_KERNEL32_UnhandledExceptionFilter(CpuContext* ctx)   { w32_ret(ctx, 1, 1u); }
void imp_KERNEL32_RtlUnwind(CpuContext* ctx)                  { w32_ret(ctx, 4, 0u); }
void imp_KERNEL32_DebugBreak(CpuContext* ctx)                 { w32_ret(ctx, 0, 0u); }
void imp_KERNEL32_FatalAppExitA(CpuContext* ctx) {
    std::string msg = w32_read_cstr(ctx->mem, w32_arg(ctx, 1));
    logMsg(("[FatalAppExitA] " + msg).c_str());
    std::abort();
}
void imp_KERNEL32_RaiseException(CpuContext* ctx) {
    uint32_t code = w32_arg(ctx, 0);
    uint32_t numArgs = w32_arg(ctx, 2);
    uint32_t argsVa = w32_arg(ctx, 3);
    if (code == 0xE06D7363u) {
        if (handleMsvcCxxException(ctx, numArgs, argsVa)) return;
        std::abort();
    }
    char buf[128];
    std::snprintf(buf, sizeof(buf), "[Win32] Non-C++ RaiseException(0x%08x)", code);
    logMsg(buf);
    w32_ret(ctx, 4, 0u);
}
void imp_KERNEL32_OutputDebugStringA(CpuContext* ctx) {
    std::string msg = w32_read_cstr(ctx->mem, w32_arg(ctx, 0));
    if (!msg.empty()) std::fprintf(stderr, "[DBG] %s", msg.c_str());
    w32_ret(ctx, 1, 0u);
}
void imp_KERNEL32_ExitProcess(CpuContext* ctx) {
    int code = static_cast<int>(w32_arg(ctx, 0));
    if (w32().cfg.onExitProcess) w32().cfg.onExitProcess(code);
    std::exit(code);
}
void imp_KERNEL32_TerminateProcess(CpuContext* ctx) { imp_KERNEL32_ExitProcess(ctx); }

// Locale / Codepage / String helpers
void imp_KERNEL32_GetACP(CpuContext* ctx)            { w32_ret(ctx, 0, 1252u); }
void imp_KERNEL32_GetOEMCP(CpuContext* ctx)          { w32_ret(ctx, 0, 437u); }
void imp_KERNEL32_GetUserDefaultLCID(CpuContext* ctx){ w32_ret(ctx, 0, 0x0409u); }
void imp_KERNEL32_IsValidLocale(CpuContext* ctx)     { w32_ret(ctx, 2, 1u); }
void imp_KERNEL32_IsValidCodePage(CpuContext* ctx)   { w32_ret(ctx, 1, 1u); }
void imp_KERNEL32_EnumSystemLocalesA(CpuContext* ctx){ w32_ret(ctx, 2, 1u); }
void imp_KERNEL32_GetCPInfo(CpuContext* ctx) {
    uint32_t p = w32_arg(ctx, 1);
    if (p) { std::memset(ctx->mem + p, 0, 20); mem_wr32(ctx->mem, p, 1u); ctx->mem[p + 4] = '?'; }
    w32_ret(ctx, 2, 1u);
}
void imp_KERNEL32_GetLocaleInfoA(CpuContext* ctx) {
    uint32_t buf = w32_arg(ctx, 2), cap = w32_arg(ctx, 3);
    const char* s = "1252";
    if (buf && cap > 4) std::memcpy(ctx->mem + buf, s, 5);
    w32_ret(ctx, 4, 5u);
}
void imp_KERNEL32_GetLocaleInfoW(CpuContext* ctx) {
    uint32_t buf = w32_arg(ctx, 2), cap = w32_arg(ctx, 3);
    if (buf && cap > 0) mem_wr16(ctx->mem, buf, 0);
    w32_ret(ctx, 4, 1u);
}
void imp_KERNEL32_MultiByteToWideChar(CpuContext* ctx) {
    uint32_t src = w32_arg(ctx, 2); int32_t cb = static_cast<int32_t>(w32_arg(ctx, 3));
    uint32_t dst = w32_arg(ctx, 4); int32_t cch = static_cast<int32_t>(w32_arg(ctx, 5));
    int32_t len = (cb < 0) ? static_cast<int32_t>(std::strlen(reinterpret_cast<const char*>(ctx->mem + src)) + 1) : cb;
    if (dst && cch > 0) {
        int32_t n = std::min(len, cch);
        for (int32_t i = 0; i < n; ++i) mem_wr16(ctx->mem, dst + static_cast<uint32_t>(i * 2), ctx->mem[src + i]);
        w32_ret(ctx, 6, static_cast<uint32_t>(n));
    } else {
        w32_ret(ctx, 6, static_cast<uint32_t>(len));
    }
}
void imp_KERNEL32_WideCharToMultiByte(CpuContext* ctx) {
    uint32_t src = w32_arg(ctx, 2); int32_t cch = static_cast<int32_t>(w32_arg(ctx, 3));
    uint32_t dst = w32_arg(ctx, 4); int32_t cb = static_cast<int32_t>(w32_arg(ctx, 5));
    int32_t len = cch;
    if (len < 0) { len = 0; while (mem_rd16(ctx->mem, src + static_cast<uint32_t>(len * 2)) != 0) ++len; ++len; }
    if (dst && cb > 0) {
        int32_t n = std::min(len, cb);
        for (int32_t i = 0; i < n; ++i) ctx->mem[dst + i] = static_cast<uint8_t>(mem_rd16(ctx->mem, src + static_cast<uint32_t>(i * 2)) & 0xFFu);
        w32_ret(ctx, 8, static_cast<uint32_t>(n));
    } else {
        w32_ret(ctx, 8, static_cast<uint32_t>(len));
    }
}
void imp_KERNEL32_LCMapStringA(CpuContext* ctx) {
    uint32_t flags = w32_arg(ctx, 1), src = w32_arg(ctx, 2);
    int32_t cchSrc = static_cast<int32_t>(w32_arg(ctx, 3));
    uint32_t dst = w32_arg(ctx, 4); int32_t cchDst = static_cast<int32_t>(w32_arg(ctx, 5));
    int32_t len = (cchSrc < 0) ? static_cast<int32_t>(std::strlen(reinterpret_cast<const char*>(ctx->mem + src)) + 1) : cchSrc;
    if (dst && cchDst > 0) {
        int32_t n = std::min(len, cchDst);
        for (int32_t i = 0; i < n; ++i) {
            unsigned char c = ctx->mem[src + i];
            if (flags & 0x100u) c = static_cast<unsigned char>(std::tolower(c));
            else if (flags & 0x200u) c = static_cast<unsigned char>(std::toupper(c));
            ctx->mem[dst + i] = c;
        }
        w32_ret(ctx, 6, static_cast<uint32_t>(n));
    } else {
        w32_ret(ctx, 6, static_cast<uint32_t>(len));
    }
}
void imp_KERNEL32_LCMapStringW(CpuContext* ctx) { w32_ret(ctx, 6, 0u); }
void imp_KERNEL32_GetStringTypeA(CpuContext* ctx) {
    uint32_t src = w32_arg(ctx, 2); int32_t cch = static_cast<int32_t>(w32_arg(ctx, 3));
    uint32_t out = w32_arg(ctx, 4);
    int32_t len = (cch < 0) ? static_cast<int32_t>(std::strlen(reinterpret_cast<const char*>(ctx->mem + src)) + 1) : cch;
    for (int32_t i = 0; i < len; ++i) {
        unsigned char c = ctx->mem[src + i];
        uint16_t t = 0;
        if (std::isupper(c)) t |= 0x0001u;
        if (std::islower(c)) t |= 0x0002u;
        if (std::isdigit(c)) t |= 0x0004u;
        if (std::isspace(c)) t |= 0x0008u;
        if (std::ispunct(c)) t |= 0x0010u;
        if (std::iscntrl(c)) t |= 0x0020u;
        if (c == ' ' || c == '\t') t |= 0x0040u;
        if (std::isxdigit(c)) t |= 0x0080u;
        if (std::isalpha(c)) t |= 0x0100u;
        mem_wr16(ctx->mem, out + static_cast<uint32_t>(i * 2), t);
    }
    w32_ret(ctx, 7, 1u);
}
void imp_KERNEL32_GetStringTypeW(CpuContext* ctx) {
    uint32_t src = w32_arg(ctx, 1); int32_t cch = static_cast<int32_t>(w32_arg(ctx, 2));
    uint32_t out = w32_arg(ctx, 3);
    int32_t len = (cch < 0) ? 1 : cch;
    for (int32_t i = 0; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(mem_rd16(ctx->mem, src + static_cast<uint32_t>(i * 2)) & 0xFFu);
        uint16_t t = 0;
        if (std::isupper(c)) t |= 0x0001u;
        if (std::islower(c)) t |= 0x0002u;
        if (std::isdigit(c)) t |= 0x0004u;
        if (std::isspace(c)) t |= 0x0008u;
        if (std::ispunct(c)) t |= 0x0010u;
        if (std::iscntrl(c)) t |= 0x0020u;
        if (std::isalpha(c)) t |= 0x0100u;
        mem_wr16(ctx->mem, out + static_cast<uint32_t>(i * 2), t);
    }
    w32_ret(ctx, 4, 1u);
}
void imp_KERNEL32_CompareStringA(CpuContext* ctx) {
    uint32_t flags = w32_arg(ctx, 1), s1 = w32_arg(ctx, 2);
    int32_t c1 = static_cast<int32_t>(w32_arg(ctx, 3));
    uint32_t s2 = w32_arg(ctx, 4); int32_t c2 = static_cast<int32_t>(w32_arg(ctx, 5));
    std::string a = (c1 < 0) ? w32_read_cstr(ctx->mem, s1) : std::string(reinterpret_cast<const char*>(ctx->mem + s1), static_cast<size_t>(c1));
    std::string b = (c2 < 0) ? w32_read_cstr(ctx->mem, s2) : std::string(reinterpret_cast<const char*>(ctx->mem + s2), static_cast<size_t>(c2));
    if (flags & 1u) { a = toLower(a); b = toLower(b); }
    int cmp = a.compare(b);
    w32_ret(ctx, 6, cmp < 0 ? 1u : (cmp > 0 ? 3u : 2u));
}
void imp_KERNEL32_CompareStringW(CpuContext* ctx) { w32_ret(ctx, 6, 2u); }
void imp_KERNEL32_lstrlenA(CpuContext* ctx) { w32_ret(ctx, 1, static_cast<uint32_t>(w32_read_cstr(ctx->mem, w32_arg(ctx, 0)).size())); }
void imp_KERNEL32_lstrcatA(CpuContext* ctx) {
    uint32_t d = w32_arg(ctx, 0), s = w32_arg(ctx, 1);
    std::string ds = w32_read_cstr(ctx->mem, d) + w32_read_cstr(ctx->mem, s);
    std::memcpy(ctx->mem + d, ds.c_str(), ds.size() + 1);
    w32_ret(ctx, 2, d);
}
void imp_KERNEL32_lstrcmpiA(CpuContext* ctx) {
    std::string a = toLower(w32_read_cstr(ctx->mem, w32_arg(ctx, 0)));
    std::string b = toLower(w32_read_cstr(ctx->mem, w32_arg(ctx, 1)));
    w32_ret(ctx, 2, static_cast<uint32_t>(a.compare(b)));
}

// ==================== USER32.dll ====================

void imp_USER32_RegisterClassA(CpuContext* ctx) {
    uint32_t wc = w32_arg(ctx, 0);
    if (wc) {
        uint32_t proc = mem_rd32(ctx->mem, wc + 4);
        std::string cls = toLower(w32_read_cstr(ctx->mem, mem_rd32(ctx->mem, wc + 36)));
        w32().classProcs[cls] = proc;
        if (proc) w32().wndProcVa = proc;
    }
    w32_ret(ctx, 1, 1u);
}
void imp_USER32_UnregisterClassA(CpuContext* ctx) { w32_ret(ctx, 2, 1u); }
void imp_USER32_GetClassInfoA(CpuContext* ctx)    { w32_ret(ctx, 3, 0u); }
void imp_USER32_CreateWindowExA(CpuContext* ctx)  { w32_ret(ctx, 12, kFakeMainHwnd); }
void imp_USER32_DestroyWindow(CpuContext* ctx)    { w32_ret(ctx, 1, 1u); }
void imp_USER32_ShowWindow(CpuContext* ctx)       { w32_ret(ctx, 2, 1u); }
void imp_USER32_SetFocus(CpuContext* ctx)         { w32_ret(ctx, 1, kFakeMainHwnd); }
void imp_USER32_GetParent(CpuContext* ctx)        { w32_ret(ctx, 1, 0u); }
void imp_USER32_SetWindowPos(CpuContext* ctx)     { w32_ret(ctx, 7, 1u); }
void imp_USER32_MoveWindow(CpuContext* ctx)       { w32_ret(ctx, 6, 1u); }
void imp_USER32_InvalidateRect(CpuContext* ctx)   { w32_ret(ctx, 3, 1u); }
void imp_USER32_AdjustWindowRectEx(CpuContext* ctx){ w32_ret(ctx, 4, 1u); }
void imp_USER32_GetClientRect(CpuContext* ctx) {
    uint32_t r = w32_arg(ctx, 1);
    if (r) {
        mem_wr32(ctx->mem, r + 0, 0u);
        mem_wr32(ctx->mem, r + 4, 0u);
        mem_wr32(ctx->mem, r + 8, w32().cfg.screenWidth);
        mem_wr32(ctx->mem, r + 12, w32().cfg.screenHeight);
    }
    w32_ret(ctx, 2, 1u);
}
void imp_USER32_GetWindowRect(CpuContext* ctx) { imp_USER32_GetClientRect(ctx); }
void imp_USER32_ClientToScreen(CpuContext* ctx) { w32_ret(ctx, 2, 1u); }
void imp_USER32_GetDC(CpuContext* ctx)         { w32_ret(ctx, 1, kFakeHdc); }
void imp_USER32_ReleaseDC(CpuContext* ctx)     { w32_ret(ctx, 2, 1u); }
void imp_USER32_LoadIconA(CpuContext* ctx)     { w32_ret(ctx, 2, 1u); }
void imp_USER32_LoadCursorA(CpuContext* ctx)   { w32_ret(ctx, 2, 1u); }
void imp_USER32_SetCursor(CpuContext* ctx)     { w32_ret(ctx, 1, 1u); }
void imp_USER32_LoadImageA(CpuContext* ctx)    { w32_ret(ctx, 6, 0u); }
void imp_USER32_CopyImage(CpuContext* ctx)     { w32_ret(ctx, 5, 0u); }
void imp_USER32_DrawTextA(CpuContext* ctx)     { w32_ret(ctx, 5, 16u); }
void imp_USER32_GetSystemMetrics(CpuContext* ctx) {
    uint32_t idx = w32_arg(ctx, 0);
    uint32_t val = 0;
    if (idx == 0) val = w32().cfg.screenWidth;
    else if (idx == 1) val = w32().cfg.screenHeight;
    w32_ret(ctx, 1, val);
}
void imp_USER32_GetWindowLongA(CpuContext* ctx) {
    int32_t idx = static_cast<int32_t>(w32_arg(ctx, 1));
    uint32_t r = 0;
    if (idx == -4) r = w32().wndProcVa;
    else if (idx == -16) r = w32().windowStyle;
    else if (idx == -21) r = w32().windowUserData;
    w32_ret(ctx, 2, r);
}
void imp_USER32_SetWindowLongA(CpuContext* ctx) {
    int32_t idx = static_cast<int32_t>(w32_arg(ctx, 1));
    uint32_t nv = w32_arg(ctx, 2), old = 0;
    if (idx == -4) { old = w32().wndProcVa; w32().wndProcVa = nv; }
    else if (idx == -16) { old = w32().windowStyle; w32().windowStyle = nv; }
    else if (idx == -21) { old = w32().windowUserData; w32().windowUserData = nv; }
    w32_ret(ctx, 3, old);
}
void imp_USER32_DefWindowProcA(CpuContext* ctx) { w32_ret(ctx, 4, 0u); }
void imp_USER32_CallWindowProcA(CpuContext* ctx) {
    uint32_t prevProc = w32_arg(ctx, 0);
    uint32_t hwnd = w32_arg(ctx, 1), msg = w32_arg(ctx, 2), wp = w32_arg(ctx, 3), lp = w32_arg(ctx, 4);
    uint32_t res = 0;
    if (prevProc >= kGuestImageBase) {
        uint32_t savedEsp = ctx->esp;
        push32(ctx, lp); push32(ctx, wp); push32(ctx, msg); push32(ctx, hwnd);
        push32(ctx, 0xDEAD00D2u);
        recomp_dispatch(ctx, prevProc);
        res = ctx->eax;
        ctx->esp = savedEsp;
    }
    w32_ret(ctx, 5, res);
}
void imp_USER32_MessageBoxA(CpuContext* ctx) {
    std::string text = w32_read_cstr(ctx->mem, w32_arg(ctx, 1));
    std::string cap = w32_read_cstr(ctx->mem, w32_arg(ctx, 2));
    logMsg(("[MessageBoxA] " + cap + ": " + text).c_str());
    w32_ret(ctx, 4, 1u);  // IDOK
}

void imp_USER32_EnumDisplaySettingsA(CpuContext* ctx) {
    uint32_t modeNum = w32_arg(ctx, 1), dmVa = w32_arg(ctx, 2);
    struct Mode { uint32_t w, h, bpp; };
    static const Mode kModes[] = {
        {1024, 768, 32},
        {800, 600, 32},
        {640, 480, 32},
        {1024, 768, 16},
        {800, 600, 16},
    };
    uint32_t idx = (modeNum == 0xFFFFFFFFu || modeNum == 0xFFFFFFFEu) ? 0u : modeNum;
    if (idx >= sizeof(kModes) / sizeof(kModes[0])) { w32_ret(ctx, 3, 0u); return; }
    if (dmVa) {
        std::memset(ctx->mem + dmVa, 0, 156);
        mem_wr16(ctx->mem, dmVa + 36, 156u);           // dmSize
        mem_wr32(ctx->mem, dmVa + 40, 0x001C0000u);    // DM_BITSPERPEL|DM_PELSWIDTH|DM_PELSHEIGHT
        mem_wr32(ctx->mem, dmVa + 104, kModes[idx].bpp);
        mem_wr32(ctx->mem, dmVa + 108, kModes[idx].w);
        mem_wr32(ctx->mem, dmVa + 112, kModes[idx].h);
        mem_wr32(ctx->mem, dmVa + 120, 60u);           // dmDisplayFrequency
    }
    w32_ret(ctx, 3, 1u);
}
void imp_USER32_ChangeDisplaySettingsA(CpuContext* ctx) { w32_ret(ctx, 2, 0u); }  // DISP_CHANGE_SUCCESSFUL

void imp_USER32_GetKeyboardState(CpuContext* ctx) {
    uint32_t va = w32_arg(ctx, 0);
    if (va) {
        std::lock_guard<std::mutex> lk(w32().mu);
        std::memcpy(ctx->mem + va, w32().keyState, 256);
    }
    w32_ret(ctx, 1, 1u);
}
void imp_USER32_ToAscii(CpuContext* ctx) {
    uint32_t vk = w32_arg(ctx, 0);
    uint32_t keyStateVa = w32_arg(ctx, 2);
    uint32_t lpChar = w32_arg(ctx, 3);
    bool shift = keyStateVa && ((ctx->mem[keyStateVa + 0x10] & 0x80u) != 0);
    char ch = 0;
    if (vk >= 'A' && vk <= 'Z') ch = static_cast<char>(shift ? vk : (vk - 'A' + 'a'));
    else if (vk >= '0' && vk <= '9') ch = static_cast<char>(vk);
    else if (vk == 0x20 || vk == 0x08 || vk == 0x0D || vk == 0x1B) ch = static_cast<char>(vk);
    else if (vk == 0xBD) ch = shift ? '_' : '-';
    if (ch && lpChar) {
        mem_wr16(ctx->mem, lpChar, static_cast<uint8_t>(ch));
        w32_ret(ctx, 5, 1u);
        return;
    }
    w32_ret(ctx, 5, 0u);
}

void imp_USER32_PeekMessageA(CpuContext* ctx) {
    uint32_t msgVa = w32_arg(ctx, 0), remove = w32_arg(ctx, 4);
    auto& s = w32();
    std::lock_guard<std::mutex> lk(s.mu);
    if (s.msgQueue.empty()) { w32_ret(ctx, 5, 0u); return; }
    WinMsg m = s.msgQueue.front();
    if (remove & 1u) s.msgQueue.pop_front();
    if (msgVa) {
        mem_wr32(ctx->mem, msgVa + 0, m.hwnd);
        mem_wr32(ctx->mem, msgVa + 4, m.message);
        mem_wr32(ctx->mem, msgVa + 8, m.wParam);
        mem_wr32(ctx->mem, msgVa + 12, m.lParam);
        mem_wr32(ctx->mem, msgVa + 16, m.time);
        mem_wr32(ctx->mem, msgVa + 20, static_cast<uint32_t>(m.ptX));
        mem_wr32(ctx->mem, msgVa + 24, static_cast<uint32_t>(m.ptY));
    }
    w32_ret(ctx, 5, 1u);
}
void imp_USER32_GetMessageA(CpuContext* ctx) {
    uint32_t msgVa = w32_arg(ctx, 0);
    while (true) {
        WinMsg m{};
        bool have = false;
        {
            auto& s = w32(); std::lock_guard<std::mutex> lk(s.mu);
            if (!s.msgQueue.empty()) { m = s.msgQueue.front(); s.msgQueue.pop_front(); have = true; }
        }
        if (have) {
            if (msgVa) {
                mem_wr32(ctx->mem, msgVa + 0, m.hwnd);
                mem_wr32(ctx->mem, msgVa + 4, m.message);
                mem_wr32(ctx->mem, msgVa + 8, m.wParam);
                mem_wr32(ctx->mem, msgVa + 12, m.lParam);
                mem_wr32(ctx->mem, msgVa + 16, m.time);
                mem_wr32(ctx->mem, msgVa + 20, static_cast<uint32_t>(m.ptX));
                mem_wr32(ctx->mem, msgVa + 24, static_cast<uint32_t>(m.ptY));
            }
            w32_ret(ctx, 4, (m.message == 0x0012u) ? 0u : 1u);
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
}
void imp_USER32_TranslateMessage(CpuContext* ctx) { w32_ret(ctx, 1, 1u); }
void imp_USER32_DispatchMessageA(CpuContext* ctx) {
    uint32_t msgVa = w32_arg(ctx, 0);
    if (msgVa) {
        WinMsg m{};
        m.hwnd = mem_rd32(ctx->mem, msgVa + 0);
        m.message = mem_rd32(ctx->mem, msgVa + 4);
        m.wParam = mem_rd32(ctx->mem, msgVa + 8);
        m.lParam = mem_rd32(ctx->mem, msgVa + 12);
        dispatchOneMessage(ctx, m);
    }
    w32_ret(ctx, 1, 0u);
}
void imp_USER32_WaitMessage(CpuContext* ctx) {
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
    w32_ret(ctx, 0, 1u);
}
void imp_USER32_MsgWaitForMultipleObjects(CpuContext* ctx) {
    uint32_t ms = w32_arg(ctx, 3);
    if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(std::min<uint32_t>(ms, 16u)));
    w32_ret(ctx, 5, 258u);  // WAIT_TIMEOUT
}
void imp_USER32_WaitForInputIdle(CpuContext* ctx) { w32_ret(ctx, 2, 0u); }

void imp_USER32_wsprintfA(CpuContext* ctx) {
    // cdecl!
    uint32_t dstVa = w32_arg(ctx, 0);
    std::string fmt = w32_read_cstr(ctx->mem, w32_arg(ctx, 1));
    std::string out;
    uint32_t argIdx = 2;
    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%') { out.push_back(fmt[i]); continue; }
        if (i + 1 < fmt.size() && fmt[i + 1] == '%') { out.push_back('%'); ++i; continue; }
        std::string spec = "%";
        ++i;
        while (i < fmt.size() && (fmt[i] == '-' || fmt[i] == '+' || fmt[i] == ' ' || fmt[i] == '0' ||
                                  fmt[i] == '#' || std::isdigit(static_cast<unsigned char>(fmt[i])) ||
                                  fmt[i] == '.' || fmt[i] == 'l' || fmt[i] == 'h')) {
            if (fmt[i] != 'l' && fmt[i] != 'h') spec.push_back(fmt[i]);
            ++i;
        }
        if (i >= fmt.size()) break;
        char conv = fmt[i];
        spec.push_back(conv);
        char tmp[512] = {};
        uint32_t a = w32_arg(ctx, argIdx++);
        if (conv == 's') {
            std::string s = w32_read_cstr(ctx->mem, a);
            std::snprintf(tmp, sizeof(tmp), spec.c_str(), s.c_str());
        } else if (conv == 'c') {
            std::snprintf(tmp, sizeof(tmp), spec.c_str(), static_cast<int>(a & 0xFFu));
        } else {
            std::snprintf(tmp, sizeof(tmp), spec.c_str(), a);
        }
        out += tmp;
    }
    if (dstVa) std::memcpy(ctx->mem + dstVa, out.c_str(), out.size() + 1);
    cdecl_ret(ctx, static_cast<uint32_t>(out.size()));
}

// ==================== GDI32.dll ====================

void imp_GDI32_DeleteObject(CpuContext* ctx)       { w32_ret(ctx, 1, 1u); }
void imp_GDI32_BitBlt(CpuContext* ctx)             { w32_ret(ctx, 9, 1u); }
void imp_GDI32_StretchBlt(CpuContext* ctx)         { w32_ret(ctx, 11, 1u); }
void imp_GDI32_GetStockObject(CpuContext* ctx)     { w32_ret(ctx, 1, 1u); }
void imp_GDI32_GetObjectA(CpuContext* ctx)         { w32_ret(ctx, 3, 0u); }
void imp_GDI32_SetTextColor(CpuContext* ctx)       { w32_ret(ctx, 2, 0u); }
void imp_GDI32_SetBkMode(CpuContext* ctx)          { w32_ret(ctx, 2, 1u); }
void imp_GDI32_DeleteDC(CpuContext* ctx)           { w32_ret(ctx, 1, 1u); }
void imp_GDI32_SelectObject(CpuContext* ctx)       { w32_ret(ctx, 2, 1u); }
void imp_GDI32_CreateCompatibleDC(CpuContext* ctx) { w32_ret(ctx, 1, kFakeHdc); }
void imp_GDI32_GetDIBits(CpuContext* ctx)          { w32_ret(ctx, 7, 0u); }
void imp_GDI32_GetPaletteEntries(CpuContext* ctx)  { w32_ret(ctx, 4, 0u); }
void imp_GDI32_GetDeviceCaps(CpuContext* ctx) {
    uint32_t idx = w32_arg(ctx, 1);
    uint32_t val = 0;
    if (idx == 8) val = w32().cfg.screenWidth;        // HORZRES
    else if (idx == 10) val = w32().cfg.screenHeight; // VERTRES
    else if (idx == 12) val = 32u;                    // BITSPIXEL
    else if (idx == 14) val = 1u;                     // PLANES
    else if (idx == 116) val = 60u;                   // VREFRESH
    w32_ret(ctx, 2, val);
}
void imp_GDI32_DescribePixelFormat(CpuContext* ctx) {
    uint32_t pfdVa = w32_arg(ctx, 3);
    if (pfdVa) {
        std::memset(ctx->mem + pfdVa, 0, 40);
        mem_wr16(ctx->mem, pfdVa + 0, 40u);         // nSize
        mem_wr16(ctx->mem, pfdVa + 2, 1u);          // nVersion
        mem_wr32(ctx->mem, pfdVa + 4, 0x00000025u); // PFD_DRAW_TO_WINDOW|SUPPORT_OPENGL|DOUBLEBUFFER (ICD HW!)
        ctx->mem[pfdVa + 8] = 0;                    // PFD_TYPE_RGBA
        ctx->mem[pfdVa + 9] = 32;                   // cColorBits
        ctx->mem[pfdVa + 10] = 8; ctx->mem[pfdVa + 12] = 8; ctx->mem[pfdVa + 14] = 8; ctx->mem[pfdVa + 16] = 8;
        ctx->mem[pfdVa + 23] = 24;                  // cDepthBits
        ctx->mem[pfdVa + 24] = 8;                   // cStencilBits
    }
    w32_ret(ctx, 4, 1u);  // 1 pixel format available (hardware accelerated!)
}
void imp_GDI32_SetPixelFormat(CpuContext* ctx) { w32_ret(ctx, 3, 1u); }
void imp_GDI32_SwapBuffers(CpuContext* ctx) {
    win32NotifyFramePresented();
    if (w32().cfg.onSwapBuffers) w32().cfg.onSwapBuffers();
    w32_ret(ctx, 1, 1u);
}

// ==================== WINMM, SHELL32, ole32, OLEAUT32, WININET, wfdebug ====================

void imp_WINMM_timeGetTime(CpuContext* ctx) { w32_ret(ctx, 0, win32TicksMs()); }
void imp_SHELL32_ShellExecuteA(CpuContext* ctx) { w32_ret(ctx, 6, 33u); }
void imp_ole32_OleInitialize(CpuContext* ctx) { w32_ret(ctx, 1, 0u); }
void imp_ole32_CreateStreamOnHGlobal(CpuContext* ctx) { w32_ret(ctx, 3, 0x80004005u); }
void imp_OLEAUT32_OleLoadPicture(CpuContext* ctx) { w32_ret(ctx, 7, 0x80004005u); }

void imp_WININET_InternetOpenA(CpuContext* ctx)                { w32_ret(ctx, 5, 0u); }
void imp_WININET_InternetConnectA(CpuContext* ctx)             { w32_ret(ctx, 8, 0u); }
void imp_WININET_InternetOpenUrlA(CpuContext* ctx)             { w32_ret(ctx, 6, 0u); }
void imp_WININET_InternetReadFile(CpuContext* ctx)             { w32_ret(ctx, 4, 0u); }
void imp_WININET_InternetWriteFile(CpuContext* ctx)            { w32_ret(ctx, 4, 0u); }
void imp_WININET_HttpQueryInfoA(CpuContext* ctx)               { w32_ret(ctx, 5, 0u); }
void imp_WININET_FtpOpenFileA(CpuContext* ctx)                 { w32_ret(ctx, 5, 0u); }
void imp_WININET_InternetCloseHandle(CpuContext* ctx)          { w32_ret(ctx, 1, 1u); }
void imp_WININET_InternetGetLastResponseInfoA(CpuContext* ctx) { w32_ret(ctx, 3, 0u); }

void imp_wfdebug_WFDPrint(CpuContext* ctx) {
    std::string s = w32_read_cstr(ctx->mem, w32_arg(ctx, 0));
    if (!s.empty()) {
        std::lock_guard<std::mutex> lk(w32().wfdMu);
        static std::string lineBuf;
        for (char c : s) {
            if (c == '\r') continue;
            if (c == '\n') {
                if (!lineBuf.empty()) {
                    std::fprintf(stderr, "[WFD] %s\n", lineBuf.c_str());
                    if (w32().cfg.onLog) {
                        std::string full = "[WFD] " + lineBuf;
                        w32().cfg.onLog(full.c_str());
                    }
                    lineBuf.clear();
                }
            } else {
                lineBuf.push_back(c);
            }
        }
    }
    cdecl_ret(ctx, 0u);
}
void imp_wfdebug_WFDSetInteger(CpuContext* ctx) { cdecl_ret(ctx, 0u); }
void imp_wfdebug_WFDComputerInfoDumpToCStr(CpuContext* ctx) {
    uint32_t buf = w32_arg(ctx, 0), cap = w32_arg(ctx, 1);
    const char* info = "Tumblebugs ARM64 Native Runtime";
    if (buf && cap > 1) {
        size_t n = std::min<size_t>(std::strlen(info), cap - 1);
        std::memcpy(ctx->mem + buf, info, n);
        ctx->mem[buf + n] = '\0';
    }
    cdecl_ret(ctx, 0u);
}
void imp_wfdebug_WFDExceptionDumpToCStr(CpuContext* ctx) {
    uint32_t buf = w32_arg(ctx, 1), cap = w32_arg(ctx, 2);
    if (buf && cap > 0) ctx->mem[buf] = '\0';
    cdecl_ret(ctx, 0u);
}

}  // extern "C"
