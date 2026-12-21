#include "guest_arena.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sys/mman.h>
#include <unistd.h>

namespace tb {

namespace {
constexpr size_t kArenaSize = 0x100000000ULL;  // 4 GB
constexpr uint32_t kPageSize = 4096u;

inline uint32_t alignUp(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

inline size_t bucketSize(size_t sz) {
    size_t b = 16;
    while (b < sz && b < (1u << 20)) b <<= 1;
    if (b < sz) b = (sz + 4095u) & ~size_t(4095u);
    return b;
}

uint32_t osPageSize() {
    static const uint32_t ps = []() {
        long v = sysconf(_SC_PAGESIZE);
        return (v >= 4096) ? static_cast<uint32_t>(v) : 4096u;
    }();
    return ps;
}

bool commitRange(uint8_t* base, uint32_t va, size_t len) {
    uint32_t pg = osPageSize();
    uint32_t start = va & ~(pg - 1u);
    uint32_t end = alignUp(va + static_cast<uint32_t>(len), pg);
    return mprotect(base + start, end - start, PROT_READ | PROT_WRITE) == 0;
}
}  // namespace

GuestArena& guestArena() {
    static GuestArena g;
    return g;
}

GuestArena::~GuestArena() {
    if (base_) {
        munmap(base_, kArenaSize);
        base_ = nullptr;
    }
}

bool GuestArena::init() {
    if (base_) return true;
    void* p = mmap(nullptr, kArenaSize, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        std::perror("GuestArena mmap 4GB failed");
        return false;
    }
    base_ = static_cast<uint8_t*>(p);

    if (!commitRange(base_, kGuestStaticBase, kGuestStaticSize)) return false;
    if (!commitRange(base_, kGuestHeapBase, 16u * 1024u * 1024u)) return false;
    heapCommittedEnd_ = kGuestHeapBase + 16u * 1024u * 1024u;

    cmdLineVa_ = allocStaticStringA("Tumblebugs.exe");
    const char envA[] = "PATH=C:\\Windows\\System32\0TEMP=C:\\Temp\0";
    envAVa_ = allocStaticBytes(envA, sizeof(envA), 4);
    std::vector<uint16_t> envW;
    for (char c : std::string(envA, sizeof(envA))) envW.push_back(static_cast<uint8_t>(c));
    envWVa_ = allocStaticBytes(envW.data(), envW.size() * 2, 4);
    return true;
}

void GuestArena::setCommandLine(const std::string& cmdLine) {
    if (!base_ && !init()) return;
    cmdLineVa_ = allocStaticStringA(cmdLine);
}

bool GuestArena::loadPeFromBytes(const uint8_t* raw, size_t size) {
    if (!base_ && !init()) return false;
    if (size < 0x100 || raw[0] != 'M' || raw[1] != 'Z') return false;

    uint32_t peOff = 0;
    std::memcpy(&peOff, raw + 0x3C, 4);
    if (peOff + 0xF8 > size || std::memcmp(raw + peOff, "PE\0\0", 4) != 0) return false;

    uint16_t numSections = 0, optSize = 0;
    std::memcpy(&numSections, raw + peOff + 6, 2);
    std::memcpy(&optSize, raw + peOff + 20, 2);

    const uint8_t* opt = raw + peOff + 24;
    uint32_t epRva = 0, imageBase = 0, sizeOfImage = 0, sizeOfHeaders = 0;
    std::memcpy(&epRva, opt + 16, 4);
    std::memcpy(&imageBase, opt + 28, 4);
    std::memcpy(&sizeOfImage, opt + 56, 4);
    std::memcpy(&sizeOfHeaders, opt + 60, 4);

    if (imageBase != kGuestImageBase) {
        std::fprintf(stderr, "GuestArena: unexpected ImageBase 0x%08x\n", imageBase);
        return false;
    }

    uint32_t alignedImgSize = alignUp(sizeOfImage, kPageSize);
    entryPointVa_ = imageBase + epRva;
    if (!commitRange(base_, imageBase, alignedImgSize)) return false;
    std::memset(base_ + imageBase, 0, alignedImgSize);

    size_t hdrCopy = std::min<size_t>(sizeOfHeaders, size);
    std::memcpy(base_ + imageBase, raw, hdrCopy);

    const uint8_t* secHdr = opt + optSize;
    for (uint16_t i = 0; i < numSections; ++i) {
        const uint8_t* s = secHdr + i * 40;
        uint32_t vAddr = 0, rSize = 0, rPtr = 0;
        std::memcpy(&vAddr, s + 12, 4);
        std::memcpy(&rSize, s + 16, 4);
        std::memcpy(&rPtr, s + 20, 4);
        if (rSize > 0 && rPtr < size) {
            size_t copyLen = std::min<size_t>(rSize, size - rPtr);
            if (vAddr + copyLen <= alignedImgSize) {
                std::memcpy(base_ + imageBase + vAddr, raw + rPtr, copyLen);
            }
        }
    }

    uint32_t impRva = 0;
    std::memcpy(&impRva, opt + 104, 4);
    if (impRva > 0 && impRva + 20 <= alignedImgSize) {
        uint32_t cur = imageBase + impRva;
        while (true) {
            uint32_t origFirstThunk = mem_rd32(base_, cur + 0);
            uint32_t nameRva = mem_rd32(base_, cur + 12);
            uint32_t firstThunk = mem_rd32(base_, cur + 16);
            if (origFirstThunk == 0 && nameRva == 0 && firstThunk == 0) break;
            uint32_t thunkVa = imageBase + firstThunk;
            for (uint32_t idx = 0; idx < 4096; ++idx) {
                uint32_t slotVa = thunkVa + idx * 4u;
                uint32_t entry = mem_rd32(base_, slotVa);
                if (entry == 0) break;
                mem_wr32(base_, slotVa, slotVa);
            }
            cur += 20;
        }
    }
    imageSize_.store(alignedImgSize, std::memory_order_release);
    return true;
}

bool GuestArena::loadPeFromFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    auto sz = f.tellg();
    if (sz <= 0) return false;
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    f.seekg(0);
    f.read(reinterpret_cast<char*>(buf.data()), sz);
    return loadPeFromBytes(buf.data(), buf.size());
}

bool GuestArena::loadPeFromChunks(uint32_t imageBase, uint32_t sizeOfImage, uint32_t entryPointVa,
                                  const PeImageChunk* chunks, size_t chunkCount,
                                  const uint32_t* iatSlots, size_t iatCount) {
    if (!base_ && !init()) return false;
    if (imageBase != kGuestImageBase || sizeOfImage == 0) return false;

    uint32_t alignedImgSize = alignUp(sizeOfImage, kPageSize);
    entryPointVa_ = entryPointVa;
    if (!commitRange(base_, imageBase, alignedImgSize)) return false;
    std::memset(base_ + imageBase, 0, alignedImgSize);

    for (size_t i = 0; i < chunkCount; ++i) {
        const auto& c = chunks[i];
        if (c.data && c.size > 0 && static_cast<uint64_t>(c.rva) + c.size <= alignedImgSize) {
            std::memcpy(base_ + imageBase + c.rva, c.data, c.size);
        }
    }
    for (size_t i = 0; i < iatCount; ++i) {
        uint32_t slotVa = iatSlots[i];
        if (slotVa >= imageBase && slotVa + 4u <= imageBase + alignedImgSize) {
            mem_wr32(base_, slotVa, slotVa);
        }
    }
    imageSize_.store(alignedImgSize, std::memory_order_release);
    return true;
}

bool GuestArena::allocThreadSlot(uint32_t& outStackTop, uint32_t& outTebVa) {
    std::lock_guard<std::mutex> lk(mu_);
    if (nextThreadSlot_ >= 16) return false;
    uint32_t slot = nextThreadSlot_++;
    uint32_t tebVa = kGuestTebBase + slot * kGuestTebStride;
    uint32_t stackBase = kGuestStackBase + slot * kGuestStackStride;
    if (!commitRange(base_, tebVa, kGuestTebStride)) return false;
    if (!commitRange(base_, stackBase + kPageSize, kGuestStackStride - kPageSize)) return false;
    std::memset(base_ + tebVa, 0, kGuestTebStride);
    mem_wr32(base_, tebVa + 0x00, 0xFFFFFFFFu);
    mem_wr32(base_, tebVa + 0x04, stackBase + kGuestStackStride);
    mem_wr32(base_, tebVa + 0x08, stackBase + kPageSize);
    mem_wr32(base_, tebVa + 0x18, tebVa);
    mem_wr32(base_, tebVa + 0x20, 1000u);
    mem_wr32(base_, tebVa + 0x24, 1001u + slot);
    outTebVa = tebVa;
    outStackTop = stackBase + kGuestStackStride - 0x100u;
    return true;
}

uint32_t GuestArena::allocStaticBytes(const void* data, size_t len, size_t align) {
    std::lock_guard<std::mutex> lk(mu_);
    staticCursor_ = alignUp(staticCursor_, static_cast<uint32_t>(align));
    uint32_t va = staticCursor_;
    staticCursor_ += static_cast<uint32_t>(len);
    if (data && len > 0) std::memcpy(base_ + va, data, len);
    else if (len > 0) std::memset(base_ + va, 0, len);
    return va;
}

uint32_t GuestArena::allocStaticStringA(const std::string& s) {
    return allocStaticBytes(s.c_str(), s.size() + 1, 4);
}

uint32_t GuestArena::allocStaticStringW(const std::string& ascii) {
    std::vector<uint16_t> w;
    w.reserve(ascii.size() + 1);
    for (unsigned char c : ascii) w.push_back(c);
    w.push_back(0);
    return allocStaticBytes(w.data(), w.size() * 2, 4);
}

bool GuestArena::ensureHeapCommittedLocked(uint32_t endVa) {
    if (endVa <= heapCommittedEnd_) return true;
    if (endVa > kGuestHeapLimit) return false;
    uint32_t newEnd = alignUp(endVa, 4u * 1024u * 1024u);
    if (newEnd > kGuestHeapLimit) newEnd = kGuestHeapLimit;
    if (!commitRange(base_, heapCommittedEnd_, newEnd - heapCommittedEnd_)) return false;
    heapCommittedEnd_ = newEnd;
    return true;
}

uint32_t GuestArena::alloc(size_t size, bool zero) {
    if (size == 0) size = 16;
    size_t b = bucketSize(size);
    std::lock_guard<std::mutex> lk(mu_);
    auto& vec = freeBuckets_[b];
    uint32_t va = 0;
    if (!vec.empty()) {
        va = vec.back();
        vec.pop_back();
    } else {
        heapCursor_ = alignUp(heapCursor_, 16u);
        if (!ensureHeapCommittedLocked(heapCursor_ + static_cast<uint32_t>(b))) return 0;
        va = heapCursor_;
        heapCursor_ += static_cast<uint32_t>(b);
    }
    allocSizes_[va] = b;
    if (zero) std::memset(base_ + va, 0, b);
    return va;
}

uint32_t GuestArena::realloc(uint32_t ptr, size_t newSize, bool zero) {
    if (ptr == 0) return alloc(newSize, zero);
    if (newSize == 0) { free(ptr); return 0; }
    size_t oldB = blockSize(ptr);
    if (newSize <= oldB) return ptr;
    uint32_t nptr = alloc(newSize, zero);
    if (!nptr) return 0;
    std::memcpy(base_ + nptr, base_ + ptr, oldB);
    free(ptr);
    return nptr;
}

bool GuestArena::free(uint32_t ptr) {
    if (ptr == 0) return true;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = allocSizes_.find(ptr);
    if (it == allocSizes_.end()) return false;
    size_t b = it->second;
    allocSizes_.erase(it);
    freeBuckets_[b].push_back(ptr);
    return true;
}

size_t GuestArena::blockSize(uint32_t ptr) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = allocSizes_.find(ptr);
    return (it != allocSizes_.end()) ? it->second : 0;
}

uint32_t GuestArena::virtualAlloc(uint32_t desiredAddr, size_t size) {
    std::lock_guard<std::mutex> lk(mu_);
    if (desiredAddr != 0 && desiredAddr >= kGuestHeapBase && desiredAddr < kGuestHeapLimit) {
        uint32_t alignedStart = desiredAddr & ~(kPageSize - 1u);
        uint32_t alignedEnd = alignUp(desiredAddr + static_cast<uint32_t>(std::max<size_t>(size, 1u)), kPageSize);
        if (alignedEnd > kGuestHeapLimit) return 0;
        if (!commitRange(base_, alignedStart, alignedEnd - alignedStart)) return 0;
        if (alignedEnd > heapCommittedEnd_) heapCommittedEnd_ = alignedEnd;
        return alignedStart;
    }
    size_t aligned = alignUp(static_cast<uint32_t>(std::max<size_t>(size, kPageSize)), kPageSize);
    heapCursor_ = alignUp(heapCursor_, kPageSize);
    if (!ensureHeapCommittedLocked(heapCursor_ + static_cast<uint32_t>(aligned))) return 0;
    uint32_t va = heapCursor_;
    heapCursor_ += static_cast<uint32_t>(aligned);
    allocSizes_[va] = aligned;
    std::memset(base_ + va, 0, aligned);
    return va;
}

bool GuestArena::virtualFree(uint32_t addr) {
    return free(addr);
}

uint32_t GuestArena::mapFileReadOnly(int fd, int64_t fileOffset, size_t length) {
    if (!base_ || fd < 0 || fileOffset < 0 || length == 0) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    const uint32_t pg = osPageSize();
    const uint64_t alignedOff = static_cast<uint64_t>(fileOffset) & ~static_cast<uint64_t>(pg - 1u);
    const uint32_t subPage = static_cast<uint32_t>(static_cast<uint64_t>(fileOffset) - alignedOff);
    const size_t mappedLen = (static_cast<size_t>(subPage) + length + pg - 1u) & ~static_cast<size_t>(pg - 1u);

    uint32_t alignedVa = alignUp(mmapCursor_, pg);
    if (static_cast<uint64_t>(alignedVa) + mappedLen > kGuestMmapLimit) {
        if (mmapViews_.empty()) alignedVa = alignUp(kGuestMmapBase, pg);
        if (static_cast<uint64_t>(alignedVa) + mappedLen > kGuestMmapLimit) return 0;
    }

    void* p = mmap(base_ + alignedVa, mappedLen, PROT_READ,
                   MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(alignedOff));
    if (p == MAP_FAILED) {
        std::perror("GuestArena mapFileReadOnly mmap failed");
        return 0;
    }

    mmapCursor_ = alignedVa + static_cast<uint32_t>(mappedLen);
    uint32_t viewVa = alignedVa + subPage;
    mmapViews_[viewVa] = MmapView{alignedVa, mappedLen, viewVa, length};
    return viewVa;
}

bool GuestArena::unmapFileView(uint32_t viewVa) {
    if (!base_ || viewVa == 0) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = mmapViews_.find(viewVa);
    if (it == mmapViews_.end()) return false;
    MmapView v = it->second;
    mmapViews_.erase(it);
    mmap(base_ + v.alignedVa, v.mappedLen, PROT_NONE,
         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    if (mmapViews_.empty()) mmapCursor_ = kGuestMmapBase;
    return true;
}

bool GuestArena::isReadable(uint32_t addr, size_t len) const {
    if (addr == 0 || len == 0) return false;
    uint64_t end = static_cast<uint64_t>(addr) + len;
    if (end > kArenaSize) return false;
    uint32_t imgSz = imageSize_.load(std::memory_order_acquire);
    if (imgSz > 0 && addr >= kGuestImageBase && end <= kGuestImageBase + imgSz) return true;
    if (addr >= kGuestStaticBase && end <= kGuestStaticBase + kGuestStaticSize) return true;
    if (addr >= kGuestStackBase && end <= kGuestStackBase + 16u * kGuestStackStride) return true;
    if (addr >= kGuestHeapBase && end <= heapCommittedEnd_) return true;
    if (addr >= kGuestMmapBase && end <= kGuestMmapLimit) {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& kv : mmapViews_) {
            if (addr >= kv.second.viewVa && end <= static_cast<uint64_t>(kv.second.viewVa) + kv.second.viewLen) {
                return true;
            }
        }
    }
    return false;
}

bool GuestArena::isWritable(uint32_t addr, size_t len) const {
    return isReadable(addr, len);
}

uint32_t GuestArena::registerThunk(const std::string& name, ThunkFn fn) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = thunksByName_.find(name);
    if (it != thunksByName_.end()) {
        thunks_[it->second].fn = fn;
        return it->second;
    }
    uint32_t va = nextThunkVa_;
    nextThunkVa_ += 4u;
    thunks_[va] = ThunkEntry{name, fn};
    thunksByName_[name] = va;
    return va;
}

bool GuestArena::dispatchThunk(CpuContext* ctx, uint32_t va) {
    ThunkFn fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = thunks_.find(va);
        if (it == thunks_.end()) return false;
        fn = it->second.fn;
    }
    if (fn) fn(ctx);
    return true;
}

const char* GuestArena::thunkName(uint32_t va) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = thunks_.find(va);
    return (it != thunks_.end()) ? it->second.name.c_str() : nullptr;
}

}  // namespace tb

extern "C" {

__attribute__((weak)) void recomp_dispatch(CpuContext* ctx, uint32_t va) {
    recomp_dispatch_external(ctx, va);
}

void recomp_dispatch_external(CpuContext* ctx, uint32_t va) {
    if (tb::guestArena().dispatchThunk(ctx, va)) return;
    recomp_unimplemented(ctx, va, "unresolved indirect dispatch target");
}

void recomp_cpuid(CpuContext* ctx) {
    uint32_t leaf = ctx->eax;
    if (leaf == 0) {
        ctx->eax = 1;
        ctx->ebx = 0x756E6547u;
        ctx->edx = 0x49656E69u;
        ctx->ecx = 0x6C65746Eu;
    } else if (leaf == 1) {
        ctx->eax = 0x00000543u;
        ctx->ebx = 0;
        ctx->ecx = 0;
        ctx->edx = 0x00000001u;
    } else {
        ctx->eax = ctx->ebx = ctx->ecx = ctx->edx = 0;
    }
}

void recomp_rdtsc(CpuContext* ctx) {
    static uint64_t ticks = 1000000ULL;
    ticks += 1000ULL;
    ctx->eax = static_cast<uint32_t>(ticks & 0xFFFFFFFFu);
    ctx->edx = static_cast<uint32_t>(ticks >> 32);
}

namespace {
struct SavedJmpEntry {
    jmp_buf* hostJb = nullptr;
    uint32_t ebp = 0, ebx = 0, edi = 0, esi = 0, esp = 0, fs0 = 0;
    int32_t st_top = 0;
    RecompTryFrame* eh_top = nullptr;
};
thread_local std::unordered_map<uint32_t, SavedJmpEntry> t_setjmpMap;
thread_local uint32_t t_lastLongjmpEnv = 0;
}  // namespace

void recomp_setjmp_save(CpuContext* ctx, uint32_t env_va, jmp_buf* host_jb, uint32_t ret_va) {
    if (!ctx || !env_va) return;
    mem_wr32(ctx->mem, env_va + 0,  ctx->ebp);
    mem_wr32(ctx->mem, env_va + 4,  ctx->ebx);
    mem_wr32(ctx->mem, env_va + 8,  ctx->edi);
    mem_wr32(ctx->mem, env_va + 12, ctx->esi);
    mem_wr32(ctx->mem, env_va + 16, ctx->esp);
    mem_wr32(ctx->mem, env_va + 20, ret_va);
    mem_wr32(ctx->mem, env_va + 24, ctx->fs0);
    mem_wr32(ctx->mem, env_va + 28, 0xFFFFFFFFu);
    mem_wr32(ctx->mem, env_va + 32, 0x56433230u);  // 'VC20'
    t_setjmpMap[env_va] = SavedJmpEntry{
        host_jb, ctx->ebp, ctx->ebx, ctx->edi, ctx->esi, ctx->esp, ctx->fs0, ctx->st_top, ctx->eh_top
    };
}

void recomp_setjmp_restore(CpuContext* ctx, int val) {
    if (!ctx) return;
    auto it = t_setjmpMap.find(t_lastLongjmpEnv);
    if (it != t_setjmpMap.end()) {
        ctx->ebp = it->second.ebp;
        ctx->ebx = it->second.ebx;
        ctx->edi = it->second.edi;
        ctx->esi = it->second.esi;
        ctx->esp = it->second.esp;
        fs_wr32(ctx, 0, it->second.fs0);
        ctx->st_top = it->second.st_top;
        ctx->eh_top = it->second.eh_top;
    }
    ctx->eax = static_cast<uint32_t>(val ? val : 1);
}

void recomp_longjmp(CpuContext* ctx) {
    uint32_t env_va = mem_rd32(ctx->mem, ctx->esp + 4u);
    int val = static_cast<int>(mem_rd32(ctx->mem, ctx->esp + 8u));
    int rv = val ? val : 1;
    auto it = t_setjmpMap.find(env_va);
    if (it != t_setjmpMap.end() && it->second.hostJb != nullptr) {
        t_lastLongjmpEnv = env_va;
        longjmp(*it->second.hostJb, rv);
    }
    std::fprintf(stderr, "[RECOMP] longjmp(env=0x%08x, val=%d) unregistered jmp_buf!\n", env_va, val);
    ctx->eax = static_cast<uint32_t>(rv);
    ctx->esp += 4u;
}

}  // extern "C"
