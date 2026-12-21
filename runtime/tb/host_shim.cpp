#include "host_shim.h"
#include "../common/guest_arena.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace tb {

namespace {

struct HostState {
    std::mutex mu;
    uint32_t hostObjVa = 0;
    uint32_t clientVa = 0;
    uint32_t mainHwnd = 0;
    uint32_t hInstance = 0x10000000u;
    uint32_t handledFlagVa = 0;
    std::atomic<bool> exitRequested{false};
    int exitCode = 0;
    std::string launchUrl;
    std::unordered_map<std::string, std::string> params;
};

HostState& hs() {
    static HostState s;
    return s;
}

std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// vtable[0]: deleting destructor (thiscall, ret 4)
void host_dtor(CpuContext* ctx) {
    w32_ret(ctx, 1, ctx->ecx);
}

// vtable[1]: cdecl uint32_t getParam(Host* this, const char* key, char* outBuf, uint32_t outCap)
// Returns 0 on success (copied into outBuf), or (len + 1) if buffer too small / null.
void host_getParam(CpuContext* ctx) {
    std::string key = toLower(w32_read_cstr(ctx->mem, w32_arg(ctx, 1)));
    uint32_t outBuf = w32_arg(ctx, 2);
    uint32_t outCap = w32_arg(ctx, 3);

    std::string val;
    {
        std::lock_guard<std::mutex> lk(hs().mu);
        auto it = hs().params.find(key);
        if (it != hs().params.end()) val = it->second;
    }

    if (outBuf != 0 && outCap > 0 && val.size() < outCap) {
        std::memcpy(ctx->mem + outBuf, val.c_str(), val.size() + 1);
        cdecl_ret(ctx, 0u);
    } else {
        cdecl_ret(ctx, static_cast<uint32_t>(val.size() + 1u));
    }
}

// vtable[2]: cdecl void setParam(Host* this, const char* key, const char* val)
void host_setParam(CpuContext* ctx) {
    std::string key = toLower(w32_read_cstr(ctx->mem, w32_arg(ctx, 1)));
    std::string val = w32_read_cstr(ctx->mem, w32_arg(ctx, 2));
    {
        std::lock_guard<std::mutex> lk(hs().mu);
        hs().params[key] = val;
    }
    cdecl_ret(ctx, 0u);
}

// vtable[3]: cdecl void removeParam(Host* this, const char* key)
void host_removeParam(CpuContext* ctx) {
    std::string key = toLower(w32_read_cstr(ctx->mem, w32_arg(ctx, 1)));
    {
        std::lock_guard<std::mutex> lk(hs().mu);
        hs().params.erase(key);
    }
    cdecl_ret(ctx, 0u);
}

// vtable[4]: cdecl Client* getClient(Host* this)
void host_getClient(CpuContext* ctx) {
    cdecl_ret(ctx, hs().clientVa);
}

// vtable[5]: cdecl HWND getHwnd(Host* this)
void host_getHwnd(CpuContext* ctx) {
    cdecl_ret(ctx, hs().mainHwnd);
}

// vtable[6]: cdecl HINSTANCE getHinstance(Host* this)
void host_getHinstance(CpuContext* ctx) {
    cdecl_ret(ctx, hs().hInstance);
}

// vtable[7]: cdecl void requestExit(Host* this, int code)
void host_requestExit(CpuContext* ctx) {
    hs().exitCode = static_cast<int>(w32_arg(ctx, 1));
    hs().exitRequested.store(true, std::memory_order_release);
    std::fprintf(stderr, "[HostShim] requestExit(%d)\n", hs().exitCode);
    cdecl_ret(ctx, 0u);
}

// vtable[8]: cdecl void setLaunchUrl(Host* this, const char* url)
void host_setLaunchUrl(CpuContext* ctx) {
    std::string url = w32_read_cstr(ctx->mem, w32_arg(ctx, 1));
    {
        std::lock_guard<std::mutex> lk(hs().mu);
        hs().launchUrl = url;
    }
    std::fprintf(stderr, "[HostShim] setLaunchUrl(%s)\n", url.c_str());
    cdecl_ret(ctx, 0u);
}

}  // namespace

uint32_t hostShimCreate(uint32_t mainHwnd, uint32_t hInstance, const std::string& sourceDir) {
    auto& s = hs();
    std::lock_guard<std::mutex> lk(s.mu);
    s.mainHwnd = mainHwnd;
    s.hInstance = hInstance;
    s.clientVa = 0;
    s.exitRequested.store(false, std::memory_order_release);
    s.params.clear();
    s.params["sourcedir"] = sourceDir;
    s.params["commandline"] = "";
    s.params["archivecomment"] = "";

    if (!s.hostObjVa) {
        auto& a = guestArena();
        uint32_t vtable[9] = {
            a.registerThunk("Host::dtor", host_dtor),
            a.registerThunk("Host::getParam", host_getParam),
            a.registerThunk("Host::setParam", host_setParam),
            a.registerThunk("Host::removeParam", host_removeParam),
            a.registerThunk("Host::getClient", host_getClient),
            a.registerThunk("Host::getHwnd", host_getHwnd),
            a.registerThunk("Host::getHinstance", host_getHinstance),
            a.registerThunk("Host::requestExit", host_requestExit),
            a.registerThunk("Host::setLaunchUrl", host_setLaunchUrl),
        };
        uint32_t vtableVa = a.allocStaticBytes(vtable, sizeof(vtable), 4);
        uint32_t objData[8] = {vtableVa, 0, 0, 0, 0, 0, 0, 0};
        s.hostObjVa = a.allocStaticBytes(objData, sizeof(objData), 4);
        s.handledFlagVa = a.allocStaticBytes(nullptr, 8, 4);
    }
    return s.hostObjVa;
}

void hostShimSetClient(uint32_t clientVa) {
    hs().clientVa = clientVa;
    if (hs().hostObjVa) {
        mem_wr32(guestArena().base(), hs().hostObjVa + 0x0Cu, clientVa);
    }
}

uint32_t hostShimGetClient() {
    return hs().clientVa;
}

void hostShimSetParam(const std::string& key, const std::string& val) {
    std::lock_guard<std::mutex> lk(hs().mu);
    hs().params[toLower(key)] = val;
}

bool hostShimExitRequested() {
    return hs().exitRequested.load(std::memory_order_acquire);
}

void hostShimClearExit() {
    hs().exitRequested.store(false, std::memory_order_release);
}

bool hostShimDispatchClientMessage(CpuContext* ctx, uint32_t hwnd, uint32_t msg,
                                   uint32_t wParam, uint32_t lParam) {
    uint32_t clientVa = hs().clientVa;
    if (!clientVa || !hs().handledFlagVa) return false;
    uint32_t vtVa = mem_rd32(ctx->mem, clientVa);
    if (!vtVa) return false;
    uint32_t onMsgVa = mem_rd32(ctx->mem, vtVa + 0x30u);  // vtable[12]
    if (!onMsgVa) return false;

    mem_wr32(ctx->mem, hs().handledFlagVa, 0u);
    uint32_t savedEsp = ctx->esp;
    // cdecl: onMessage(client, hwnd, msg, wParam, lParam, &handled)
    push32(ctx, hs().handledFlagVa);
    push32(ctx, lParam);
    push32(ctx, wParam);
    push32(ctx, msg);
    push32(ctx, hwnd);
    push32(ctx, clientVa);
    push32(ctx, 0xDEAD00B1u);
    recomp_dispatch(ctx, onMsgVa);
    ctx->esp = savedEsp;
    return mem_rd32(ctx->mem, hs().handledFlagVa) != 0u;
}

}  // namespace tb
