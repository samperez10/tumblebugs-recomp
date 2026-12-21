#include "../runtime/common/guest_arena.h"
#include "../runtime/common/msvc_eh.h"
#include "../runtime/common/recomp_runtime.h"
#include "../runtime/common/vfs_win32.h"
#include "../runtime/common/win32_common.h"
#include "../runtime/tb/audiow32_shim.h"
#include "../runtime/tb/expat_shim.h"
#include "../runtime/tb/registry_shim.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

extern "C" {
void imp_libexpat_XML_ParserCreate(CpuContext* ctx);
void imp_libexpat_XML_SetElementHandler(CpuContext* ctx);
void imp_libexpat_XML_SetCharacterDataHandler(CpuContext* ctx);
void imp_libexpat_XML_SetUserData(CpuContext* ctx);
void imp_libexpat_XML_Parse(CpuContext* ctx);
void imp_libexpat_XML_ParserFree(CpuContext* ctx);

void imp_audiow32_ord_100(CpuContext* ctx);
void imp_audiow32_ord_106(CpuContext* ctx);
void imp_audiow32_ord_109(CpuContext* ctx);
void imp_audiow32_ord_115(CpuContext* ctx);
void imp_audiow32_ord_117(CpuContext* ctx);
void imp_audiow32_ord_118(CpuContext* ctx);
void imp_audiow32_ord_121(CpuContext* ctx);
void imp_audiow32_ord_122(CpuContext* ctx);
void imp_audiow32_ord_126(CpuContext* ctx);
void imp_audiow32_ord_132(CpuContext* ctx);
void imp_audiow32_ord_107(CpuContext* ctx);

void imp_ADVAPI32_RegOpenKeyExA(CpuContext* ctx);
void imp_ADVAPI32_RegQueryValueExA(CpuContext* ctx);
void imp_ADVAPI32_RegSetValueExA(CpuContext* ctx);
void imp_ADVAPI32_RegCloseKey(CpuContext* ctx);
}

using namespace tb;

namespace {

int g_xmlStarts = 0;
int g_xmlEnds = 0;
std::string g_xmlLastTag;
std::string g_xmlLastAttrVal;
std::string g_xmlChars;

void mockXmlStart(CpuContext* ctx) {
    uint32_t nameVa = w32_arg(ctx, 1);
    uint32_t attsVa = w32_arg(ctx, 2);
    g_xmlLastTag = w32_read_cstr(ctx->mem, nameVa);
    ++g_xmlStarts;
    if (attsVa) {
        uint32_t k0 = mem_rd32(ctx->mem, attsVa);
        if (k0) g_xmlLastAttrVal = w32_read_cstr(ctx->mem, mem_rd32(ctx->mem, attsVa + 4));
    }
    cdecl_ret(ctx, 0);
}

void mockXmlEnd(CpuContext* ctx) {
    ++g_xmlEnds;
    cdecl_ret(ctx, 0);
}

void mockXmlChars(CpuContext* ctx) {
    uint32_t sVa = w32_arg(ctx, 1);
    uint32_t len = w32_arg(ctx, 2);
    g_xmlChars.append(reinterpret_cast<const char*>(ctx->mem + sVa), len);
    cdecl_ret(ctx, 0);
}

void testCpuAluAndX87() {
    CpuContext ctx{};
    ctx.fpu_cw = 0x027Fu;
    CHECK(alu_add32(&ctx, 0x7FFFFFFFu, 1u) == 0x80000000u);
    CHECK(cc_of(&ctx) && cc_sf(&ctx) && !cc_cf(&ctx));
    CHECK(alu_sub32(&ctx, 5u, 10u) == 0xFFFFFFFBu);
    CHECK(cc_cf(&ctx) && cc_sf(&ctx));

    fpu_push(&ctx, 3.5);
    fpu_push(&ctx, 2.0);
    *fpu_st(&ctx, 1) *= *fpu_st(&ctx, 0);
    (void)fpu_pop(&ctx);
    CHECK(std::fabs(*fpu_st(&ctx, 0) - 7.0) < 1e-9);
    fpu_fxam(&ctx);
    CHECK((ctx.fpu_sw & 0x4500u) == 0x0400u);  // normal positive
    std::printf("[PASS] testCpuAluAndX87\n");
}

void testVfsAndRegistry(CpuContext* ctx) {
    std::string saveDir = "work/unit_test_save";
    CHECK(vfs().init(".", saveDir));
    registryInit(saveDir);

    uint32_t keyStr = guestArena().allocStaticStringA("Software\\Wildfire\\Tumblebugs");
    uint32_t hKeyOut = guestArena().alloc(16, true);
    uint32_t valName = guestArena().allocStaticStringA("Renderer");
    uint32_t valBuf = guestArena().alloc(64, true);
    uint32_t valLen = guestArena().alloc(8, true);
    mem_wr32(ctx->mem, valLen, 64u);

    // RegOpenKeyExA
    push32(ctx, hKeyOut); push32(ctx, 0); push32(ctx, 0); push32(ctx, keyStr); push32(ctx, 0x80000001u);
    push32(ctx, 0xDEAD0001u);
    imp_ADVAPI32_RegOpenKeyExA(ctx);
    CHECK(ctx->eax == 0);
    uint32_t hk = mem_rd32(ctx->mem, hKeyOut);
    CHECK(hk != 0);

    // RegQueryValueExA("Renderer") -> "OpenGL"
    push32(ctx, valLen); push32(ctx, valBuf); push32(ctx, 0); push32(ctx, 0); push32(ctx, valName); push32(ctx, hk);
    push32(ctx, 0xDEAD0001u);
    imp_ADVAPI32_RegQueryValueExA(ctx);
    CHECK(ctx->eax == 0);
    CHECK(w32_read_cstr(ctx->mem, valBuf) == "OpenGL");

    // RegCloseKey
    push32(ctx, hk); push32(ctx, 0xDEAD0001u);
    imp_ADVAPI32_RegCloseKey(ctx);
    CHECK(ctx->eax == 0);

    // VFS path traversal guard
    CHECK(vfs().normalizeRelPath("..\\..\\etc\\passwd") == "etc/passwd");
    CHECK(vfs().normalizeRelPath("C:\\Game\\media\\Assets.xml") == "media/Assets.xml");
    std::printf("[PASS] testVfsAndRegistry\n");
}

void testExpatShim(CpuContext* ctx) {
    uint32_t startCb = guestArena().registerThunk("test:xmlStart", mockXmlStart);
    uint32_t endCb = guestArena().registerThunk("test:xmlEnd", mockXmlEnd);
    uint32_t charCb = guestArena().registerThunk("test:xmlChars", mockXmlChars);

    uint32_t savedEsp = ctx->esp;
    push32(ctx, 0); push32(ctx, 0xDEAD0001u);
    imp_libexpat_XML_ParserCreate(ctx);
    ctx->esp = savedEsp;
    uint32_t parser = ctx->eax;
    CHECK(parser != 0);

    push32(ctx, endCb); push32(ctx, startCb); push32(ctx, parser); push32(ctx, 0xDEAD0001u);
    imp_libexpat_XML_SetElementHandler(ctx);
    ctx->esp = savedEsp;

    push32(ctx, charCb); push32(ctx, parser); push32(ctx, 0xDEAD0001u);
    imp_libexpat_XML_SetCharacterDataHandler(ctx);
    ctx->esp = savedEsp;

    const char* xml = "<tbconfig><renderer value=\"OpenGL\"/>Hi &amp; Bye</tbconfig>";
    uint32_t xmlVa = guestArena().allocStaticStringA(xml);
    push32(ctx, 1); push32(ctx, static_cast<uint32_t>(std::strlen(xml))); push32(ctx, xmlVa); push32(ctx, parser);
    push32(ctx, 0xDEAD0001u);
    imp_libexpat_XML_Parse(ctx);
    ctx->esp = savedEsp;
    CHECK(ctx->eax == 1);
    CHECK(g_xmlStarts == 2 && g_xmlEnds == 2);
    CHECK(g_xmlLastTag == "renderer");
    CHECK(g_xmlLastAttrVal == "OpenGL");
    CHECK(g_xmlChars == "Hi & Bye");

    push32(ctx, parser); push32(ctx, 0xDEAD0001u);
    imp_libexpat_XML_ParserFree(ctx);
    ctx->esp = savedEsp;
    std::printf("[PASS] testExpatShim\n");
}

void testAudiow32Shim(CpuContext* ctx) {
    audiow32SetHeadless(true);
    push32(ctx, 0xDEAD0001u); imp_audiow32_ord_100(ctx); CHECK(ctx->eax == 0);

    // AUDIOINFO is 8 bytes: verify canary at +8 is NOT overwritten by AOpenAudio
    uint32_t infoVa = guestArena().alloc(32, true);
    mem_wr32(ctx->mem, infoVa + 8u, 0xCAFEBABEu);
    push32(ctx, infoVa); push32(ctx, 0xDEAD0001u); imp_audiow32_ord_106(ctx); CHECK(ctx->eax == 0);
    CHECK(mem_rd16(ctx->mem, infoVa + 4u) == 0x0101u);  // 16-bit stereo
    CHECK(mem_rd16(ctx->mem, infoVa + 6u) == 44100u);
    CHECK(mem_rd32(ctx->mem, infoVa + 8u) == 0xCAFEBABEu);

    push32(ctx, 16); push32(ctx, 0xDEAD0001u); imp_audiow32_ord_109(ctx); CHECK(ctx->eax == 0);

    // Create 16-bit mono 22050Hz 440Hz sine wave using exact 24-byte SEAL AUDIOWAVE layout
    uint32_t waveVa = guestArena().alloc(64, true);
    const uint32_t nSamples = 1024;
    const double twoPi = 6.283185307179586;
    mem_wr32(ctx->mem, waveVa + 8u, nSamples * 2u);   // dwLength in bytes
    mem_wr16(ctx->mem, waveVa + 20u, 22050u);         // WORD nSampleRate
    mem_wr16(ctx->mem, waveVa + 22u, 0x0001u);        // WORD wFormat (16-bit mono, non-looping)
    mem_wr32(ctx->mem, waveVa + 24u, 0u);             // adjacent field outside AUDIOWAVE
    push32(ctx, waveVa); push32(ctx, 0xDEAD0001u); imp_audiow32_ord_115(ctx); CHECK(ctx->eax == 0);
    uint32_t dataVa = mem_rd32(ctx->mem, waveVa + 0u);
    CHECK(dataVa != 0);
    for (uint32_t i = 0; i < nSamples; ++i) {
        int16_t s = static_cast<int16_t>(std::sin(twoPi * 440.0 * i / 22050.0) * 20000.0);
        mem_wr16(ctx->mem, dataVa + i * 2u, static_cast<uint16_t>(s));
    }
    push32(ctx, nSamples * 2u); push32(ctx, 0); push32(ctx, waveVa); push32(ctx, 0xDEAD0001u);
    imp_audiow32_ord_117(ctx); CHECK(ctx->eax == 0);

    // Mutate looping flag AFTER AWriteAudioData (exactly as game.dll SEALSample::setLooping does)
    mem_wr32(ctx->mem, waveVa + 12u, 0u);             // dwLoopStart in bytes
    mem_wr32(ctx->mem, waveVa + 16u, nSamples * 2u);  // dwLoopEnd in bytes
    mem_wr16(ctx->mem, waveVa + 22u, 0x0011u);        // AUDIO_FORMAT_16BITS | AUDIO_FORMAT_LOOP

    uint32_t vOut = guestArena().alloc(8, true);
    push32(ctx, vOut); push32(ctx, 0xDEAD0001u); imp_audiow32_ord_118(ctx); CHECK(ctx->eax == 0);
    uint32_t hVoice = mem_rd32(ctx->mem, vOut);
    CHECK(hVoice >= 1);

    push32(ctx, waveVa); push32(ctx, hVoice); push32(ctx, 0xDEAD0001u); imp_audiow32_ord_121(ctx);
    push32(ctx, 64); push32(ctx, hVoice); push32(ctx, 0xDEAD0001u); imp_audiow32_ord_126(ctx);
    push32(ctx, hVoice); push32(ctx, 0xDEAD0001u); imp_audiow32_ord_122(ctx);

    // Mix 1000 frames @ 44100Hz (~0.0227s of 440Hz -> ~20 zero crossings) and verify smooth sine fidelity
    float mixBuf[2000] = {};
    audiow32MixFrames(mixBuf, 1000);
    CHECK(audiow32NonSilentSamples() > 1000);

    double sumSq = 0.0, diffSq = 0.0;
    int zeroCrossings = 0;
    for (int i = 0; i < 1000; ++i) {
        double s = mixBuf[i * 2];
        sumSq += s * s;
        if (i > 0) {
            double p = mixBuf[(i - 1) * 2];
            double d = s - p;
            diffSq += d * d;
            if ((p <= 0.0 && s > 0.0) || (p >= 0.0 && s < 0.0)) ++zeroCrossings;
        }
    }
    double rms = std::sqrt(sumSq / 1000.0);
    double smoothness = std::sqrt(diffSq / 999.0) / std::max(rms, 1e-6);
    // Expected: rms ~ 0.43, zeroCrossings ~ 20 (for 440Hz over 1000/44100 s), smoothness ~ 0.063 (<< 0.2)
    CHECK(rms > 0.30 && rms < 0.60);
    CHECK(zeroCrossings >= 16 && zeroCrossings <= 24);
    CHECK(smoothness < 0.20);

    // Mix well past totalFrames (1024 source frames = 2048 output frames) and verify voice is STILL looping
    for (int k = 0; k < 4; ++k) audiow32MixFrames(mixBuf, 1000);
    uint32_t stOut = guestArena().alloc(8, true);
    push32(ctx, stOut); push32(ctx, hVoice); push32(ctx, 0xDEAD0001u); imp_audiow32_ord_132(ctx);
    CHECK(mem_rd32(ctx->mem, stOut) == 0u);  // 0 = still playing (looped cleanly)

    push32(ctx, 0xDEAD0001u); imp_audiow32_ord_107(ctx);
    std::printf("[PASS] testAudiow32Shim (rms=%.3f zc=%d smooth=%.4f nonSilent=%llu)\n",
                rms, zeroCrossings, smoothness,
                static_cast<unsigned long long>(audiow32NonSilentSamples()));
}

int g_ehUnwindRan = 0;
int g_ehCatchRan = 0;
uint32_t g_ehCaughtVal = 0;

void mockUnwindDtor(CpuContext* ctx) {
    ++g_ehUnwindRan;
    cdecl_ret(ctx, 0);
}

void mockCatchFunclet(CpuContext* ctx) {
    ++g_ehCatchRan;
    // Catch variable bound by reference at [ebp - 0x20]
    uint32_t refPtr = mem_rd32(ctx->mem, ctx->ebp - 0x20u);
    g_ehCaughtVal = refPtr ? mem_rd32(ctx->mem, refPtr) : 0u;
    cdecl_ret(ctx, 0x10009999u);  // synthetic continuation VA
}

void testMsvcEh(CpuContext* ctx) {
    uint8_t* mem = ctx->mem;
    uint32_t unwindThunk = guestArena().registerThunk("test:ehUnwind", mockUnwindDtor);
    uint32_t catchThunk = guestArena().registerThunk("test:ehCatch", mockCatchFunclet);

    // Build synthetic TypeDescriptor, CatchableType, CatchableTypeArray, ThrowInfo
    uint32_t typeDescVa = guestArena().alloc(64, true);
    const char* tname = ".?AVTestErr@@";
    std::memcpy(mem + typeDescVa + 8u, tname, std::strlen(tname) + 1);

    uint32_t ctVa = guestArena().alloc(32, true);
    mem_wr32(mem, ctVa + 4u, typeDescVa);
    mem_wr32(mem, ctVa + 12u, 0xFFFFFFFFu);  // pdisp = -1
    mem_wr32(mem, ctVa + 20u, 4u);

    uint32_t ctaVa = guestArena().alloc(16, true);
    mem_wr32(mem, ctaVa + 0u, 1u);
    mem_wr32(mem, ctaVa + 4u, ctVa);

    uint32_t throwInfoVa = guestArena().alloc(32, true);
    mem_wr32(mem, throwInfoVa + 12u, ctaVa);

    // Build FuncInfo, UnwindMap, TryBlockMap, HandlerType, EH stub
    uint32_t unwindMapVa = guestArena().alloc(32, true);
    mem_wr32(mem, unwindMapVa + 0u, 0xFFFFFFFFu);  // state 0 -> -1
    mem_wr32(mem, unwindMapVa + 4u, 0u);
    mem_wr32(mem, unwindMapVa + 8u, 0u);           // state 1 -> 0
    mem_wr32(mem, unwindMapVa + 12u, unwindThunk);

    uint32_t handlerVa = guestArena().alloc(32, true);
    mem_wr32(mem, handlerVa + 0u, 0x08u);          // HT_IsReference
    mem_wr32(mem, handlerVa + 4u, typeDescVa);
    mem_wr32(mem, handlerVa + 8u, static_cast<uint32_t>(-0x20));
    mem_wr32(mem, handlerVa + 12u, catchThunk);

    uint32_t tryMapVa = guestArena().alloc(32, true);
    mem_wr32(mem, tryMapVa + 0u, 0u);   // tryLow
    mem_wr32(mem, tryMapVa + 4u, 1u);   // tryHigh
    mem_wr32(mem, tryMapVa + 8u, 2u);   // catchHigh
    mem_wr32(mem, tryMapVa + 12u, 1u);  // nCatches
    mem_wr32(mem, tryMapVa + 16u, handlerVa);

    uint32_t fiVa = guestArena().alloc(32, true);
    mem_wr32(mem, fiVa + 0u, 0x19930520u);
    mem_wr32(mem, fiVa + 4u, 2u);
    mem_wr32(mem, fiVa + 8u, unwindMapVa);
    mem_wr32(mem, fiVa + 12u, 1u);
    mem_wr32(mem, fiVa + 16u, tryMapVa);

    uint32_t stubVa = guestArena().alloc(16, true);
    mem[stubVa] = 0xB8u;  // mov eax, fiVa
    mem_wr32(mem, stubVa + 1u, fiVa);

    // Setup synthetic guest stack frame + fs:[0] node + host RecompTryFrame
    uint32_t savedEsp = ctx->esp;
    uint32_t savedFs0 = ctx->fs0;
    uint32_t frameEbp = savedEsp - 0x40u;
    uint32_t nodeVa = frameEbp - 12u;
    mem_wr32(mem, nodeVa + 0u, savedFs0);
    mem_wr32(mem, nodeVa + 4u, stubVa);
    mem_wr32(mem, nodeVa + 8u, 1u);  // state 1 (inside try, needs unwind)
    mem_wr32(mem, frameEbp - 0x10u, frameEbp - 0x40u);
    fs_wr32(ctx, 0, nodeVa);
    ctx->ebp = frameEbp;
    ctx->esp = frameEbp - 0x40u;

    RecompTryFrame frame{};
    frame.prev = ctx->eh_top;
    frame.funcinfo_va = fiVa;
    frame.entry_esp = savedEsp;
    ctx->eh_top = &frame;

    uint32_t thrownObjVa = guestArena().alloc(16, true);
    mem_wr32(mem, thrownObjVa, 0x12345678u);
    uint32_t argsVa = guestArena().alloc(16, true);
    mem_wr32(mem, argsVa + 0u, 0x19930520u);
    mem_wr32(mem, argsVa + 4u, thrownObjVa);
    mem_wr32(mem, argsVa + 8u, throwInfoVa);

    uint32_t resumedVa = 0;
    if (setjmp(frame.jb) == 0) {
        bool handled = handleMsvcCxxException(ctx, 3, argsVa);
        CHECK(handled);  // should never be reached due to longjmp
    } else {
        resumedVa = frame.resume_va;
    }

    ctx->eh_top = frame.prev;
    fs_wr32(ctx, 0, savedFs0);
    ctx->esp = savedEsp;

    CHECK(g_ehUnwindRan == 1);
    CHECK(g_ehCatchRan == 1);
    CHECK(g_ehCaughtVal == 0x12345678u);
    CHECK(resumedVa == 0x10009999u);
    std::printf("[PASS] testMsvcEh\n");
}

}  // namespace

int main() {
    CHECK(guestArena().init());
    uint32_t stackTop = 0, tebVa = 0;
    CHECK(guestArena().allocThreadSlot(stackTop, tebVa));

    CpuContext ctx{};
    ctx.mem = guestArena().base();
    ctx.esp = stackTop;
    ctx.fs0 = 0xFFFFFFFFu;
    ctx.teb_self = tebVa;
    ctx.fpu_cw = 0x027Fu;

    testCpuAluAndX87();
    testVfsAndRegistry(&ctx);
    testExpatShim(&ctx);
    testAudiow32Shim(&ctx);
    testMsvcEh(&ctx);
    std::printf("ALL RUNTIME UNIT TESTS PASSED!\n");
    return 0;
}
