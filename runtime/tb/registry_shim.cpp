#include "registry_shim.h"
#include "../common/guest_arena.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace tb {

namespace {

constexpr uint32_t kRegSz = 1u;
constexpr uint32_t kRegBinary = 3u;
constexpr uint32_t kRegDword = 4u;
constexpr uint32_t kErrorSuccess = 0u;
constexpr uint32_t kErrorFileNotFound = 2u;
constexpr uint32_t kErrorMoreData = 234u;

struct RegValue {
    uint32_t type = kRegSz;
    std::string strVal;
    uint32_t dwordVal = 0;
    std::vector<uint8_t> binVal;
};

struct RegState {
    std::mutex mu;
    std::string persistPath;
    uint32_t nextHandle = 0x60000100u;
    std::unordered_map<uint32_t, std::string> openKeys;
    // lower(subKey) -> lower(valueName) -> RegValue
    std::unordered_map<std::string, std::unordered_map<std::string, RegValue>> store;
    bool dirty = false;
};

RegState& reg() {
    static RegState s;
    return s;
}

std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string normKey(const std::string& k) {
    std::string r = toLower(k);
    for (char& c : r) if (c == '/') c = '\\';
    while (!r.empty() && r.front() == '\\') r.erase(r.begin());
    while (!r.empty() && r.back() == '\\') r.pop_back();
    return r;
}

void saveLocked(RegState& s) {
    if (s.persistPath.empty()) return;
    std::ofstream f(s.persistPath, std::ios::trunc);
    if (!f) return;
    // Simple line-oriented key/value persistence (zero JSON parser deps, human-readable)
    for (const auto& kkv : s.store) {
        for (const auto& vkv : kkv.second) {
            const auto& rv = vkv.second;
            if (rv.type == kRegDword) {
                f << "D\t" << kkv.first << "\t" << vkv.first << "\t" << rv.dwordVal << "\n";
            } else if (rv.type == kRegSz) {
                std::string esc = rv.strVal;
                for (char& c : esc) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
                f << "S\t" << kkv.first << "\t" << vkv.first << "\t" << esc << "\n";
            }
        }
    }
    s.dirty = false;
}

void loadLocked(RegState& s) {
    if (s.persistPath.empty()) return;
    std::ifstream f(s.persistPath);
    if (!f) return;
    std::string line;
    while (std::getline(f, line)) {
        if (line.size() < 4) continue;
        char kind = line[0];
        size_t t1 = line.find('\t', 2);
        if (t1 == std::string::npos) continue;
        size_t t2 = line.find('\t', t1 + 1);
        if (t2 == std::string::npos) continue;
        std::string key = line.substr(2, t1 - 2);
        std::string name = line.substr(t1 + 1, t2 - t1 - 1);
        std::string val = line.substr(t2 + 1);
        RegValue rv;
        if (kind == 'D') {
            rv.type = kRegDword;
            rv.dwordVal = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 10));
        } else {
            rv.type = kRegSz;
            rv.strVal = val;
        }
        s.store[key][name] = std::move(rv);
    }
}

std::string resolveFullKeyLocked(RegState& s, uint32_t hKey, const std::string& subKey) {
    std::string base;
    auto it = s.openKeys.find(hKey);
    if (it != s.openKeys.end()) base = it->second;
    std::string sub = normKey(subKey);
    if (base.empty()) return sub;
    if (sub.empty()) return base;
    return base + "\\" + sub;
}

}  // namespace

void registryInit(const std::string& saveDir) {
    auto& s = reg();
    std::lock_guard<std::mutex> lk(s.mu);
    s.persistPath = saveDir.empty() ? "" : (saveDir + "/registry.dat");
    s.store.clear();
    s.openKeys.clear();
    loadLocked(s);

    // Always force Android-safe video defaults (OpenGL, 1024x768, 32bpp, windowed, no auto-update)
    const std::string tbKey = normKey("Software\\Wildfire\\Tumblebugs");
    auto& tbl = s.store[tbKey];
    tbl[toLower("Renderer")] = RegValue{kRegSz, "OpenGL", 0, {}};
    tbl[toLower("Width")] = RegValue{kRegDword, "", 1024u, {}};
    tbl[toLower("Height")] = RegValue{kRegDword, "", 768u, {}};
    tbl[toLower("BPP")] = RegValue{kRegDword, "", 32u, {}};
    tbl[toLower("Fullscreen")] = RegValue{kRegDword, "", 0u, {}};
    tbl[toLower("AutoUpdateInterval")] = RegValue{kRegDword, "", 0u, {}};
    saveLocked(s);
}

void registryFlush() {
    auto& s = reg();
    std::lock_guard<std::mutex> lk(s.mu);
    if (s.dirty) saveLocked(s);
}

void registrySetString(const std::string& subKey, const std::string& name, const std::string& val) {
    auto& s = reg();
    std::lock_guard<std::mutex> lk(s.mu);
    s.store[normKey(subKey)][toLower(name)] = RegValue{kRegSz, val, 0, {}};
    s.dirty = true;
}

void registrySetDword(const std::string& subKey, const std::string& name, uint32_t val) {
    auto& s = reg();
    std::lock_guard<std::mutex> lk(s.mu);
    s.store[normKey(subKey)][toLower(name)] = RegValue{kRegDword, "", val, {}};
    s.dirty = true;
}

}  // namespace tb

extern "C" {

void imp_ADVAPI32_RegOpenKeyExA(CpuContext* ctx) {
    using namespace tb;
    uint32_t hKey = w32_arg(ctx, 0);
    std::string subKey = w32_read_cstr(ctx->mem, w32_arg(ctx, 1));
    uint32_t phkResult = w32_arg(ctx, 4);

    auto& s = reg();
    std::lock_guard<std::mutex> lk(s.mu);
    std::string full = resolveFullKeyLocked(s, hKey, subKey);
    if (s.store.find(full) == s.store.end()) {
        w32_ret(ctx, 5, kErrorFileNotFound);
        return;
    }
    uint32_t h = s.nextHandle++;
    s.openKeys[h] = full;
    if (phkResult) mem_wr32(ctx->mem, phkResult, h);
    w32_ret(ctx, 5, kErrorSuccess);
}

void imp_ADVAPI32_RegCreateKeyExA(CpuContext* ctx) {
    using namespace tb;
    uint32_t hKey = w32_arg(ctx, 0);
    std::string subKey = w32_read_cstr(ctx->mem, w32_arg(ctx, 1));
    uint32_t phkResult = w32_arg(ctx, 7);
    uint32_t lpdwDisp = w32_arg(ctx, 8);

    auto& s = reg();
    std::lock_guard<std::mutex> lk(s.mu);
    std::string full = resolveFullKeyLocked(s, hKey, subKey);
    bool existed = (s.store.find(full) != s.store.end());
    s.store[full];
    uint32_t h = s.nextHandle++;
    s.openKeys[h] = full;
    if (phkResult) mem_wr32(ctx->mem, phkResult, h);
    if (lpdwDisp) mem_wr32(ctx->mem, lpdwDisp, existed ? 2u : 1u);
    w32_ret(ctx, 9, kErrorSuccess);
}

void imp_ADVAPI32_RegQueryValueExA(CpuContext* ctx) {
    using namespace tb;
    uint32_t hKey = w32_arg(ctx, 0);
    std::string valName = toLower(w32_read_cstr(ctx->mem, w32_arg(ctx, 1)));
    uint32_t lpType = w32_arg(ctx, 3);
    uint32_t lpData = w32_arg(ctx, 4);
    uint32_t lpcbData = w32_arg(ctx, 5);

    auto& s = reg();
    std::lock_guard<std::mutex> lk(s.mu);
    auto kit = s.openKeys.find(hKey);
    if (kit == s.openKeys.end()) { w32_ret(ctx, 6, kErrorFileNotFound); return; }
    auto sit = s.store.find(kit->second);
    if (sit == s.store.end()) { w32_ret(ctx, 6, kErrorFileNotFound); return; }
    auto vit = sit->second.find(valName);
    if (vit == sit->second.end()) { w32_ret(ctx, 6, kErrorFileNotFound); return; }

    const RegValue& rv = vit->second;
    if (lpType) mem_wr32(ctx->mem, lpType, rv.type);
    uint32_t bufCap = lpcbData ? mem_rd32(ctx->mem, lpcbData) : 0u;

    if (rv.type == kRegDword) {
        if (lpcbData) mem_wr32(ctx->mem, lpcbData, 4u);
        if (lpData) {
            if (bufCap < 4u) { w32_ret(ctx, 6, kErrorMoreData); return; }
            mem_wr32(ctx->mem, lpData, rv.dwordVal);
        }
    } else if (rv.type == kRegSz) {
        uint32_t need = static_cast<uint32_t>(rv.strVal.size() + 1u);
        if (lpcbData) mem_wr32(ctx->mem, lpcbData, need);
        if (lpData) {
            if (bufCap < need) { w32_ret(ctx, 6, kErrorMoreData); return; }
            std::memcpy(ctx->mem + lpData, rv.strVal.c_str(), need);
        }
    } else {
        uint32_t need = static_cast<uint32_t>(rv.binVal.size());
        if (lpcbData) mem_wr32(ctx->mem, lpcbData, need);
        if (lpData && need > 0) {
            if (bufCap < need) { w32_ret(ctx, 6, kErrorMoreData); return; }
            std::memcpy(ctx->mem + lpData, rv.binVal.data(), need);
        }
    }
    w32_ret(ctx, 6, kErrorSuccess);
}

void imp_ADVAPI32_RegSetValueExA(CpuContext* ctx) {
    using namespace tb;
    uint32_t hKey = w32_arg(ctx, 0);
    std::string valName = toLower(w32_read_cstr(ctx->mem, w32_arg(ctx, 1)));
    uint32_t dwType = w32_arg(ctx, 3);
    uint32_t lpData = w32_arg(ctx, 4);
    uint32_t cbData = w32_arg(ctx, 5);

    auto& s = reg();
    std::lock_guard<std::mutex> lk(s.mu);
    auto kit = s.openKeys.find(hKey);
    if (kit == s.openKeys.end()) { w32_ret(ctx, 6, kErrorFileNotFound); return; }

    RegValue rv;
    rv.type = dwType;
    if (dwType == kRegDword && lpData && cbData >= 4) {
        rv.dwordVal = mem_rd32(ctx->mem, lpData);
    } else if (dwType == kRegSz && lpData) {
        rv.strVal = w32_read_cstr(ctx->mem, lpData, cbData ? cbData : 4096u);
    } else if (lpData && cbData > 0) {
        rv.binVal.assign(ctx->mem + lpData, ctx->mem + lpData + cbData);
    }
    s.store[kit->second][valName] = std::move(rv);
    s.dirty = true;
    saveLocked(s);
    w32_ret(ctx, 6, kErrorSuccess);
}

void imp_ADVAPI32_RegDeleteValueA(CpuContext* ctx) {
    using namespace tb;
    uint32_t hKey = w32_arg(ctx, 0);
    std::string valName = toLower(w32_read_cstr(ctx->mem, w32_arg(ctx, 1)));
    auto& s = reg();
    std::lock_guard<std::mutex> lk(s.mu);
    auto kit = s.openKeys.find(hKey);
    if (kit != s.openKeys.end()) {
        auto sit = s.store.find(kit->second);
        if (sit != s.store.end()) {
            sit->second.erase(valName);
            s.dirty = true;
            saveLocked(s);
        }
    }
    w32_ret(ctx, 2, kErrorSuccess);
}

void imp_ADVAPI32_RegCloseKey(CpuContext* ctx) {
    using namespace tb;
    uint32_t hKey = w32_arg(ctx, 0);
    auto& s = reg();
    std::lock_guard<std::mutex> lk(s.mu);
    s.openKeys.erase(hKey);
    if (s.dirty) saveLocked(s);
    w32_ret(ctx, 1, kErrorSuccess);
}

}  // extern "C"
