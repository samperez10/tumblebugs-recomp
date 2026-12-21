#include "msvc_eh.h"
#include "guest_arena.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace tb {

namespace {

constexpr uint32_t kMsvcEhMagic = 0x19930520u;
constexpr uint32_t kMsvcEhMagicMask = 0x1FFFFFFFu;
constexpr uint32_t kHtIsReference = 0x08u;

struct ActiveException {
    uint32_t objVa = 0;
    uint32_t throwInfoVa = 0;
};

thread_local std::vector<ActiveException> g_activeExceptions;

bool isValidGuestPtr(uint32_t va, size_t len = 4) {
    return va != 0 && guestArena().isReadable(va, len);
}

std::string readTypeDescName(const uint8_t* mem, uint32_t typeDescVa) {
    if (!isValidGuestPtr(typeDescVa, 12)) return "";
    return w32_read_cstr(mem, typeDescVa + 8u, 256);
}

uint32_t extractFuncInfoFromStub(const uint8_t* mem, uint32_t stubVa) {
    if (!isValidGuestPtr(stubVa, 6)) return 0;
    // MSVC EH stub: B8 <FuncInfo_VA> (mov eax, FuncInfo) ; E9/FF ... (jmp __CxxFrameHandler)
    if (mem[stubVa] != 0xB8u) return 0;
    uint32_t fiVa = mem_rd32(mem, stubVa + 1u);
    if (!isValidGuestPtr(fiVa, 28)) return 0;
    uint32_t magic = mem_rd32(mem, fiVa) & kMsvcEhMagicMask;
    if (magic != kMsvcEhMagic && magic != 0x19930522u) return 0;
    return fiVa;
}

void runUnwindFunclet(CpuContext* ctx, uint32_t targetEbp, uint32_t actionVa) {
    if (actionVa == 0) return;
    uint32_t savedEbp = ctx->ebp;
    uint32_t savedEax = ctx->eax;
    uint32_t savedEcx = ctx->ecx;
    uint32_t savedEdx = ctx->edx;
    uint32_t savedEbx = ctx->ebx;
    uint32_t savedEsi = ctx->esi;
    uint32_t savedEdi = ctx->edi;

    ctx->ebp = targetEbp;
    push32(ctx, 0xDEAD00E1u);
    recomp_dispatch(ctx, actionVa);

    ctx->ebp = savedEbp;
    ctx->eax = savedEax;
    ctx->ecx = savedEcx;
    ctx->edx = savedEdx;
    ctx->ebx = savedEbx;
    ctx->esi = savedEsi;
    ctx->edi = savedEdi;
}

void unwindFrameStates(CpuContext* ctx, uint32_t nodeVa, uint32_t fiVa, int32_t stopState) {
    uint8_t* mem = ctx->mem;
    int32_t maxState = static_cast<int32_t>(mem_rd32(mem, fiVa + 4u));
    uint32_t pUnwindMap = mem_rd32(mem, fiVa + 8u);
    uint32_t frameEbp = nodeVa + 12u;

    int guard = 0;
    while (guard++ < 512) {
        int32_t curState = static_cast<int32_t>(mem_rd32(mem, nodeVa + 8u));
        if (curState <= stopState || curState < 0 || curState >= maxState) break;
        if (!isValidGuestPtr(pUnwindMap + static_cast<uint32_t>(curState) * 8u, 8)) break;
        int32_t toState = static_cast<int32_t>(mem_rd32(mem, pUnwindMap + static_cast<uint32_t>(curState) * 8u));
        uint32_t actionVa = mem_rd32(mem, pUnwindMap + static_cast<uint32_t>(curState) * 8u + 4u);
        mem_wr32(mem, nodeVa + 8u, static_cast<uint32_t>(toState));
        if (actionVa != 0) {
            runUnwindFunclet(ctx, frameEbp, actionVa);
        }
    }
}

bool matchHandlerType(const uint8_t* mem, uint32_t handlerTypeVa, uint32_t throwInfoVa,
                      uint32_t& outMatchedCatchableVa) {
    outMatchedCatchableVa = 0;
    if (handlerTypeVa == 0) {
        // catch(...) matches everything
        return true;
    }
    if (!isValidGuestPtr(throwInfoVa, 16)) return false;
    uint32_t ctaVa = mem_rd32(mem, throwInfoVa + 12u);
    if (!isValidGuestPtr(ctaVa, 4)) return false;
    int32_t nTypes = static_cast<int32_t>(mem_rd32(mem, ctaVa));
    if (nTypes <= 0 || nTypes > 64) return false;

    std::string wantName = readTypeDescName(mem, handlerTypeVa);
    for (int32_t i = 0; i < nTypes; ++i) {
        uint32_t ctVa = mem_rd32(mem, ctaVa + 4u + static_cast<uint32_t>(i) * 4u);
        if (!isValidGuestPtr(ctVa, 28)) continue;
        uint32_t ctTypeVa = mem_rd32(mem, ctVa + 4u);
        if (ctTypeVa == handlerTypeVa) {
            outMatchedCatchableVa = ctVa;
            return true;
        }
        if (!wantName.empty() && readTypeDescName(mem, ctTypeVa) == wantName) {
            outMatchedCatchableVa = ctVa;
            return true;
        }
    }
    return false;
}

uint32_t adjustThisPointer(const uint8_t* mem, uint32_t objVa, uint32_t ctVa) {
    if (!ctVa || !objVa) return objVa;
    int32_t mdisp = static_cast<int32_t>(mem_rd32(mem, ctVa + 8u));
    int32_t pdisp = static_cast<int32_t>(mem_rd32(mem, ctVa + 12u));
    int32_t vdisp = static_cast<int32_t>(mem_rd32(mem, ctVa + 16u));
    uint32_t res = static_cast<uint32_t>(static_cast<int32_t>(objVa) + mdisp);
    if (pdisp >= 0) {
        uint32_t vbPtr = mem_rd32(mem, static_cast<uint32_t>(static_cast<int32_t>(objVa) + pdisp));
        int32_t vOff = static_cast<int32_t>(mem_rd32(mem, static_cast<uint32_t>(static_cast<int32_t>(vbPtr) + vdisp)));
        res = static_cast<uint32_t>(static_cast<int32_t>(objVa) + pdisp + vOff);
    }
    return res;
}

RecompTryFrame* findHostTryFrame(CpuContext* ctx, uint32_t fiVa, uint32_t targetEbp) {
    RecompTryFrame* cur = ctx->eh_top;
    while (cur) {
        if (cur->funcinfo_va == fiVa && cur->entry_esp > targetEbp) {
            return cur;
        }
        cur = cur->prev;
    }
    return nullptr;
}

}  // namespace

bool handleMsvcCxxException(CpuContext* ctx, uint32_t numArgs, uint32_t argsVa) {
    uint8_t* mem = ctx->mem;
    uint32_t objVa = 0;
    uint32_t throwInfoVa = 0;
    if (numArgs >= 3 && isValidGuestPtr(argsVa, 12)) {
        objVa = mem_rd32(mem, argsVa + 4u);
        throwInfoVa = mem_rd32(mem, argsVa + 8u);
    }

    bool isRethrow = (objVa == 0 && throwInfoVa == 0);
    if (isRethrow) {
        if (g_activeExceptions.empty()) {
            std::fprintf(stderr, "[MSVC_EH] Rethrow with no active exception!\n");
            return false;
        }
        objVa = g_activeExceptions.back().objVa;
        throwInfoVa = g_activeExceptions.back().throwInfoVa;
    }

    // 1. Search fs:[0] chain for a matching catch handler
    uint32_t node = ctx->fs0;
    uint32_t targetNode = 0;
    uint32_t targetFi = 0;
    int32_t targetTryLow = -1;
    int32_t targetCatchHigh = -1;
    uint32_t targetAdj = 0;
    uint32_t targetType = 0;
    int32_t targetDisp = 0;
    uint32_t targetHandlerVa = 0;
    uint32_t matchedCtVa = 0;

    int depth = 0;
    while (node != 0xFFFFFFFFu && node != 0 && depth++ < 1024) {
        if (!isValidGuestPtr(node, 12)) break;
        uint32_t nextNode = mem_rd32(mem, node + 0u);
        uint32_t stubVa = mem_rd32(mem, node + 4u);
        int32_t curState = static_cast<int32_t>(mem_rd32(mem, node + 8u));

        uint32_t fiVa = extractFuncInfoFromStub(mem, stubVa);
        if (fiVa != 0) {
            uint32_t nTry = mem_rd32(mem, fiVa + 12u);
            uint32_t pTry = mem_rd32(mem, fiVa + 16u);
            if (nTry > 0 && nTry <= 128 && isValidGuestPtr(pTry, nTry * 20u)) {
                for (uint32_t t = 0; t < nTry; ++t) {
                    uint32_t tbVa = pTry + t * 20u;
                    int32_t tryLow = static_cast<int32_t>(mem_rd32(mem, tbVa + 0u));
                    int32_t tryHigh = static_cast<int32_t>(mem_rd32(mem, tbVa + 4u));
                    int32_t catchHigh = static_cast<int32_t>(mem_rd32(mem, tbVa + 8u));
                    int32_t nCatches = static_cast<int32_t>(mem_rd32(mem, tbVa + 12u));
                    uint32_t pHandlers = mem_rd32(mem, tbVa + 16u);
                    if (curState < tryLow || curState > tryHigh) continue;
                    if (nCatches <= 0 || nCatches > 32 || !isValidGuestPtr(pHandlers, static_cast<size_t>(nCatches) * 16u)) {
                        continue;
                    }
                    for (int32_t c = 0; c < nCatches; ++c) {
                        uint32_t hVa = pHandlers + static_cast<uint32_t>(c) * 16u;
                        uint32_t adj = mem_rd32(mem, hVa + 0u);
                        uint32_t pType = mem_rd32(mem, hVa + 4u);
                        int32_t disp = static_cast<int32_t>(mem_rd32(mem, hVa + 8u));
                        uint32_t addr = mem_rd32(mem, hVa + 12u);
                        uint32_t ctVa = 0;
                        if (matchHandlerType(mem, pType, throwInfoVa, ctVa)) {
                            targetNode = node;
                            targetFi = fiVa;
                            targetTryLow = tryLow;
                            targetCatchHigh = catchHigh;
                            targetAdj = adj;
                            targetType = pType;
                            targetDisp = disp;
                            targetHandlerVa = addr;
                            matchedCtVa = ctVa;
                            break;
                        }
                    }
                    if (targetNode != 0) break;
                }
            }
        }
        if (targetNode != 0) break;
        node = nextNode;
    }

    if (targetNode == 0) {
        std::string tname = "<unknown>";
        if (isValidGuestPtr(throwInfoVa, 16)) {
            uint32_t cta = mem_rd32(mem, throwInfoVa + 12u);
            if (isValidGuestPtr(cta, 8)) {
                uint32_t ct0 = mem_rd32(mem, cta + 4u);
                if (isValidGuestPtr(ct0, 8)) {
                    tname = readTypeDescName(mem, mem_rd32(mem, ct0 + 4u));
                }
            }
        }
        std::fprintf(stderr, "[MSVC_EH] UNCAUGHT C++ exception type=%s obj=0x%08x throwInfo=0x%08x\n",
                     tname.c_str(), objVa, throwInfoVa);
        return false;
    }

    // 2. Unwind all frames strictly above targetNode
    uint32_t cur = ctx->fs0;
    while (cur != targetNode && cur != 0xFFFFFFFFu && cur != 0) {
        uint32_t nextNode = mem_rd32(mem, cur + 0u);
        uint32_t stubVa = mem_rd32(mem, cur + 4u);
        uint32_t fiVa = extractFuncInfoFromStub(mem, stubVa);
        if (fiVa != 0) {
            unwindFrameStates(ctx, cur, fiVa, -1);
        }
        cur = nextNode;
        fs_wr32(ctx, 0, cur);
    }

    // 3. Unwind targetNode down to tryLow - 1
    unwindFrameStates(ctx, targetNode, targetFi, targetTryLow - 1);

    // 4. Bind caught exception object into target frame slot
    uint32_t targetEbp = targetNode + 12u;
    if (targetType != 0 && targetDisp != 0 && objVa != 0) {
        uint32_t slotVa = static_cast<uint32_t>(static_cast<int32_t>(targetEbp) + targetDisp);
        uint32_t adjObj = adjustThisPointer(mem, objVa, matchedCtVa);
        if ((targetAdj & kHtIsReference) != 0) {
            mem_wr32(mem, slotVa, adjObj);
        } else if (matchedCtVa != 0) {
            uint32_t props = mem_rd32(mem, matchedCtVa + 0u);
            int32_t sz = static_cast<int32_t>(mem_rd32(mem, matchedCtVa + 20u));
            uint32_t copyCtor = mem_rd32(mem, matchedCtVa + 24u);
            if (copyCtor != 0) {
                uint32_t savedEcx = ctx->ecx;
                uint32_t savedEbp = ctx->ebp;
                ctx->ecx = slotVa;
                if ((props & 4u) != 0) push32(ctx, 1u);  // virtual base flag
                push32(ctx, adjObj);
                push32(ctx, 0xDEAD00E3u);
                recomp_dispatch(ctx, copyCtor);
                ctx->ecx = savedEcx;
                ctx->ebp = savedEbp;
            } else if (sz > 0 && sz <= 65536) {
                std::memcpy(mem + slotVa, mem + adjObj, static_cast<size_t>(sz));
            }
        }
    }

    // 5. Execute catch handler funclet
    // Update tryLevel to catchHigh while inside the catch block so rethrows skip this try block.
    mem_wr32(mem, targetNode + 8u, static_cast<uint32_t>(targetCatchHigh));
    fs_wr32(ctx, 0, targetNode);

    uint32_t savedEsp = mem_rd32(mem, targetEbp - 0x10u);
    if (savedEsp >= kGuestStackBase && savedEsp < kGuestStackBase + 16u * kGuestStackStride) {
        ctx->esp = savedEsp;
    }
    ctx->ebp = targetEbp;

    g_activeExceptions.push_back(ActiveException{objVa, throwInfoVa});
    push32(ctx, 0xDEAD00E2u);
    recomp_dispatch(ctx, targetHandlerVa);
    // If the catch body returned normally (did not rethrow), destroy the thrown object & resume
    uint32_t contVa = ctx->eax;
    if (!g_activeExceptions.empty()) {
        g_activeExceptions.pop_back();
    }
    if (!isRethrow && objVa != 0 && isValidGuestPtr(throwInfoVa, 16)) {
        uint32_t dtorVa = mem_rd32(mem, throwInfoVa + 4u);
        if (dtorVa != 0) {
            uint32_t savedEax = ctx->eax;
            ctx->ecx = objVa;
            push32(ctx, 0xDEAD00E4u);
            recomp_dispatch(ctx, dtorVa);
            ctx->eax = savedEax;
        }
    }

    // 6. Restore catching frame state and longjmp to continuation label
    mem_wr32(mem, targetNode + 8u, static_cast<uint32_t>(targetTryLow - 1));
    ctx->ebp = targetEbp;
    if (savedEsp >= kGuestStackBase && savedEsp < kGuestStackBase + 16u * kGuestStackStride) {
        ctx->esp = savedEsp;
    }

    RecompTryFrame* hostFrame = findHostTryFrame(ctx, targetFi, targetEbp);
    if (!hostFrame) {
        std::fprintf(stderr,
                     "[MSVC_EH] No host RecompTryFrame for FuncInfo=0x%08x targetEbp=0x%08x cont=0x%08x\n",
                     targetFi, targetEbp, contVa);
        return false;
    }
    ctx->eh_top = hostFrame;
    hostFrame->resume_va = contVa;
    longjmp(hostFrame->jb, 1);
    return true;
}

}  // namespace tb
