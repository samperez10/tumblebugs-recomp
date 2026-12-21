#ifndef TUMBLEBUGS_GUEST_ARENA_H
#define TUMBLEBUGS_GUEST_ARENA_H

#include "recomp_runtime.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace tb {

// Guest virtual address map inside the 4 GB PROT_NONE mmap reservation.
// game.dll loads at its exact preferred ImageBase (0x10000000..0x101B6000).
constexpr uint32_t kGuestTebBase     = 0x000F0000u;  // 16 x 4 KB fake TIBs
constexpr uint32_t kGuestTebStride   = 0x00001000u;
constexpr uint32_t kGuestStaticBase  = 0x02000000u;  // 4 MB static strings, HostInterface, expat scratch
constexpr uint32_t kGuestStaticSize  = 0x00400000u;
constexpr uint32_t kGuestStackBase   = 0x04000000u;  // 16 x 1 MB thread stacks
constexpr uint32_t kGuestStackStride = 0x00100000u;
constexpr uint32_t kGuestImageBase   = 0x10000000u;  // game.dll preferred ImageBase
constexpr uint32_t kGuestHeapBase    = 0x20000000u;  // 768 MB dynamic heap
constexpr uint32_t kGuestHeapLimit   = 0x50000000u;
constexpr uint32_t kGuestMmapBase    = 0x50000000u;  // 640 MB read-only file mappings
constexpr uint32_t kGuestMmapLimit   = 0x78000000u;
constexpr uint32_t kGuestThunkBase   = 0x7F000000u;  // Synthetic thunks (OpenGL, HostInterface)

struct PeImageChunk {
    uint32_t rva;
    const uint8_t* data;
    size_t size;
};

using ThunkFn = void (*)(CpuContext* ctx);

class GuestArena {
public:
    GuestArena() = default;
    ~GuestArena();

    GuestArena(const GuestArena&) = delete;
    GuestArena& operator=(const GuestArena&) = delete;

    bool init();
    bool loadPeFromBytes(const uint8_t* raw, size_t size);
    bool loadPeFromFile(const std::string& path);
    bool loadPeFromChunks(uint32_t imageBase, uint32_t sizeOfImage, uint32_t entryPointVa,
                          const PeImageChunk* chunks, size_t chunkCount,
                          const uint32_t* iatSlots, size_t iatCount);

    uint8_t* base() const { return base_; }
    uint32_t imageSize() const { return imageSize_.load(std::memory_order_acquire); }
    uint32_t entryPointVa() const { return entryPointVa_; }

    bool allocThreadSlot(uint32_t& outStackTop, uint32_t& outTebVa);

    uint32_t allocStaticBytes(const void* data, size_t len, size_t align = 4);
    uint32_t allocStaticStringA(const std::string& s);
    uint32_t allocStaticStringW(const std::string& ascii);

    uint32_t cmdLineVa() const { return cmdLineVa_; }
    uint32_t envAVa() const { return envAVa_; }
    uint32_t envWVa() const { return envWVa_; }
    void setCommandLine(const std::string& cmdLine);

    uint32_t alloc(size_t size, bool zero);
    uint32_t realloc(uint32_t ptr, size_t newSize, bool zero);
    bool free(uint32_t ptr);
    size_t blockSize(uint32_t ptr) const;

    uint32_t virtualAlloc(uint32_t desiredAddr, size_t size);
    bool virtualFree(uint32_t addr);
    uint32_t mapFileReadOnly(int fd, int64_t fileOffset, size_t length);
    bool unmapFileView(uint32_t viewVa);
    bool isReadable(uint32_t addr, size_t len) const;
    bool isWritable(uint32_t addr, size_t len) const;

    uint32_t registerThunk(const std::string& name, ThunkFn fn);
    bool dispatchThunk(CpuContext* ctx, uint32_t va);
    const char* thunkName(uint32_t va) const;

private:
    bool ensureHeapCommittedLocked(uint32_t endVa);

    uint8_t* base_ = nullptr;
    std::atomic<uint32_t> imageSize_{0};
    uint32_t entryPointVa_ = 0;

    mutable std::mutex mu_;
    uint32_t nextThreadSlot_ = 0;
    uint32_t staticCursor_ = kGuestStaticBase;

    uint32_t cmdLineVa_ = 0;
    uint32_t envAVa_ = 0;
    uint32_t envWVa_ = 0;

    uint32_t heapCursor_ = kGuestHeapBase;
    uint32_t heapCommittedEnd_ = kGuestHeapBase;
    std::unordered_map<uint32_t, size_t> allocSizes_;
    std::unordered_map<size_t, std::vector<uint32_t>> freeBuckets_;

    struct MmapView {
        uint32_t alignedVa = 0;
        size_t mappedLen = 0;
        uint32_t viewVa = 0;
        size_t viewLen = 0;
    };
    uint32_t mmapCursor_ = kGuestMmapBase;
    std::unordered_map<uint32_t, MmapView> mmapViews_;

    uint32_t nextThunkVa_ = kGuestThunkBase;
    struct ThunkEntry {
        std::string name;
        ThunkFn fn;
    };
    std::unordered_map<uint32_t, ThunkEntry> thunks_;
    std::unordered_map<std::string, uint32_t> thunksByName_;
};

GuestArena& guestArena();

static inline uint32_t w32_arg(const CpuContext* ctx, uint32_t idx) {
    return mem_rd32(ctx->mem, ctx->esp + 4u + idx * 4u);
}
static inline void w32_ret(CpuContext* ctx, uint32_t nargs, uint32_t retval) {
    ctx->eax = retval;
    (void)pop32(ctx);
    ctx->esp += nargs * 4u;
}
static inline void cdecl_ret(CpuContext* ctx, uint32_t retval) {
    ctx->eax = retval;
    (void)pop32(ctx);
}

static inline std::string w32_read_cstr(const uint8_t* mem, uint32_t va, size_t maxLen = 4096) {
    if (va == 0) return "";
    std::string out;
    out.reserve(64);
    for (size_t i = 0; i < maxLen; ++i) {
        char c = static_cast<char>(mem[va + i]);
        if (c == '\0') break;
        out.push_back(c);
    }
    return out;
}

static inline std::u16string w32_read_wstr(const uint8_t* mem, uint32_t va, size_t maxChars = 4096) {
    if (va == 0) return u"";
    std::u16string out;
    out.reserve(64);
    for (size_t i = 0; i < maxChars; ++i) {
        char16_t c = static_cast<char16_t>(mem_rd16(mem, va + static_cast<uint32_t>(i * 2)));
        if (c == 0) break;
        out.push_back(c);
    }
    return out;
}

}  // namespace tb

#endif  // TUMBLEBUGS_GUEST_ARENA_H
