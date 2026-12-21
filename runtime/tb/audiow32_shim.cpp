#include "audiow32_shim.h"
#include "../common/guest_arena.h"

#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#include "../../third_party/miniaudio.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#if defined(TB_ANDROID_APP)
#include <android/log.h>
#define TB_AUD_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "TumblebugsAudio", __VA_ARGS__)
#define TB_AUD_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "TumblebugsAudio", __VA_ARGS__)
#else
#define TB_AUD_LOGI(...) do { std::fprintf(stderr, "[audio] " __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#define TB_AUD_LOGE(...) do { std::fprintf(stderr, "[audio ERR] " __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#endif

namespace tb {

namespace {

// Exact SEAL 1.x format bitmasks (verified in game.dll sub_100a2f3a/sub_100a2f9f/sub_100a3601
// and audiow32.dll PrimeVoice @ 0x10006b30):
//   AUDIOWAVE (24 bytes):
//     +0x00 LPBYTE lpData
//     +0x04 DWORD  dwHandle
//     +0x08 DWORD  dwLength    (in BYTES)
//     +0x0C DWORD  dwLoopStart (in BYTES)
//     +0x10 DWORD  dwLoopEnd   (in BYTES)
//     +0x14 WORD   nSampleRate (uint16_t Hz)
//     +0x16 WORD   wFormat     (uint16_t flags below)
//   AUDIOINFO (8 bytes):
//     +0x00 UINT   nDeviceId
//     +0x04 WORD   wFormat
//     +0x06 WORD   nSampleRate
constexpr uint16_t kSealFmt16Bit   = 0x0001u;
constexpr uint16_t kSealFmtLoop    = 0x0010u;
constexpr uint16_t kSealFmtBidi    = 0x0020u;
constexpr uint16_t kSealFmtReverse = 0x0080u;
constexpr uint16_t kSealFmtStereo  = 0x0100u;

constexpr uint32_t kOutputSampleRate = 44100u;

struct SealWave {
    uint32_t guestStructVa = 0;
    uint32_t guestDataVa = 0;
    uint32_t lengthBytes = 0;
    uint32_t loopStartBytes = 0;
    uint32_t loopEndBytes = 0;
    uint32_t sampleRate = 22050;
    uint16_t format = 0;
    std::vector<uint8_t> pcm;
};

void syncWaveMetadataFromGuest(const uint8_t* mem, uint32_t waveVa, SealWave& w) {
    if (!mem || !waveVa) return;
    w.lengthBytes = mem_rd32(mem, waveVa + 8u);
    w.loopStartBytes = mem_rd32(mem, waveVa + 12u);
    w.loopEndBytes = mem_rd32(mem, waveVa + 16u);
    uint16_t sr = mem_rd16(mem, waveVa + 20u);
    if (sr != 0u) w.sampleRate = sr;
    w.format = mem_rd16(mem, waveVa + 22u);
}

inline float softLimit(float x) {
    // Transparent up to +/-0.85, smooth saturation knee approaching +/-1.0
    const float a = std::fabs(x);
    if (a <= 0.85f) return x;
    const float excess = (a - 0.85f) / 0.15f;
    const float limited = 0.85f + 0.15f * std::tanh(excess);
    return (x < 0.0f) ? -limited : limited;
}

struct SealVoice {
    bool allocated = false;
    bool playing = false;
    uint32_t waveHandle = 0;
    double samplePos = 0.0;      // in sample frames
    uint32_t frequency = 22050;  // Hz
    uint32_t volume = 64;        // SEAL 0..64
    uint32_t panning = 128;      // SEAL 0..255 (128 = center)
};

struct AudioState {
    std::mutex mu;
    bool initialized = false;
    bool audioOpen = false;
    bool headless = false;
    std::atomic<bool> paused{false};
    float masterGain = 1.0f;
    uint32_t nextWaveHandle = 1;
    std::unordered_map<uint32_t, SealWave> waves;
    std::vector<SealVoice> voices;
    ma_device device{};
    bool deviceStarted = false;
    std::atomic<uint64_t> nonSilentCount{0};
};

AudioState& aud() {
    static AudioState s;
    return s;
}

void mixLocked(AudioState& s, float* out, uint32_t frames) {
    std::memset(out, 0, static_cast<size_t>(frames) * 2u * sizeof(float));
    if (s.paused.load(std::memory_order_relaxed) || !s.audioOpen) return;

    const float master = s.masterGain;
    uint64_t nonSilent = 0;

    for (auto& v : s.voices) {
        if (!v.allocated || !v.playing || v.waveHandle == 0) continue;
        auto it = s.waves.find(v.waveHandle);
        if (it == s.waves.end()) { v.playing = false; continue; }
        const SealWave& w = it->second;
        if (w.pcm.empty()) { v.playing = false; continue; }

        const bool is16 = (w.format & kSealFmt16Bit) != 0;
        const bool isStereo = (w.format & kSealFmtStereo) != 0;
        const bool isLoop = (w.format & (kSealFmtLoop | kSealFmtBidi)) != 0;
        const uint32_t bytesPerSample = is16 ? 2u : 1u;
        const uint32_t channels = isStereo ? 2u : 1u;
        const uint32_t frameBytes = bytesPerSample * channels;
        const uint32_t totalFrames = static_cast<uint32_t>(w.pcm.size() / frameBytes);
        if (totalFrames == 0) { v.playing = false; continue; }

        uint32_t loopStart = std::min(w.loopStartBytes / frameBytes, totalFrames - 1u);
        uint32_t loopEndFrames = w.loopEndBytes / frameBytes;
        uint32_t loopEnd = (loopEndFrames > loopStart && loopEndFrames <= totalFrames) ? loopEndFrames : totalFrames;
        const double step = static_cast<double>(v.frequency ? v.frequency : w.sampleRate) /
                            static_cast<double>(kOutputSampleRate);
        const float vol = std::clamp(static_cast<float>(v.volume) / 64.0f, 0.0f, 1.0f) * master;
        const float pan = std::clamp(static_cast<float>(v.panning) / 255.0f, 0.0f, 1.0f);
        const float gainL = vol * std::min(1.0f, (1.0f - pan) * 2.0f);
        const float gainR = vol * std::min(1.0f, pan * 2.0f);

        auto readSample = [&](uint32_t frameIdx, uint32_t ch) -> float {
            uint32_t byteOff = frameIdx * frameBytes + ch * bytesPerSample;
            if (is16) {
                int16_t smp = 0;
                std::memcpy(&smp, w.pcm.data() + byteOff, 2);
                return static_cast<float>(smp) / 32768.0f;
            }
            return (static_cast<float>(w.pcm[byteOff]) - 128.0f) / 128.0f;
        };

        const uint32_t endBound = isLoop ? loopEnd : totalFrames;
        for (uint32_t i = 0; i < frames; ++i) {
            if (v.samplePos >= static_cast<double>(endBound)) {
                if (isLoop && loopEnd > loopStart) {
                    v.samplePos = static_cast<double>(loopStart) +
                                  std::fmod(v.samplePos - static_cast<double>(loopStart),
                                            static_cast<double>(loopEnd - loopStart));
                } else {
                    v.playing = false;
                    break;
                }
            }
            uint32_t idx0 = static_cast<uint32_t>(v.samplePos);
            if (idx0 >= totalFrames) idx0 = totalFrames - 1u;
            uint32_t idx1 = (idx0 + 1u < endBound) ? (idx0 + 1u) : (isLoop ? loopStart : idx0);
            float frac = static_cast<float>(v.samplePos - static_cast<double>(idx0));

            float sL = readSample(idx0, 0) * (1.0f - frac) + readSample(idx1, 0) * frac;
            float sR = isStereo
                ? (readSample(idx0, 1) * (1.0f - frac) + readSample(idx1, 1) * frac)
                : sL;

            out[i * 2 + 0] += sL * gainL;
            out[i * 2 + 1] += sR * gainR;
            v.samplePos += step;
        }
    }

    for (uint32_t i = 0; i < frames * 2u; ++i) {
        out[i] = softLimit(out[i]);
        if (std::fabs(out[i]) > 1e-4f) ++nonSilent;
    }
    if (nonSilent) s.nonSilentCount.fetch_add(nonSilent, std::memory_order_relaxed);
}

void maCallback(ma_device* dev, void* pOut, const void* /*pIn*/, ma_uint32 frameCount) {
    auto* s = static_cast<AudioState*>(dev->pUserData);
    std::lock_guard<std::mutex> lk(s->mu);
    mixLocked(*s, static_cast<float*>(pOut), frameCount);
}

void startDeviceUnlocked(AudioState& s) {
    bool shouldStart = false;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        if (!s.headless && !s.deviceStarted) shouldStart = true;
    }
    if (!shouldStart) return;

    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_f32;
    cfg.playback.channels = 2;
    cfg.sampleRate = kOutputSampleRate;
    cfg.dataCallback = maCallback;
    cfg.pUserData = &s;
    ma_result initRes = ma_device_init(nullptr, &cfg, &s.device);
    if (initRes == MA_SUCCESS) {
        ma_result startRes = ma_device_start(&s.device);
        if (startRes == MA_SUCCESS) {
            {
                std::lock_guard<std::mutex> lk(s.mu);
                s.deviceStarted = true;
            }
            const char* backend = s.device.pContext ? ma_get_backend_name(s.device.pContext->backend) : "unknown";
            TB_AUD_LOGI("miniaudio started: backend=%s rate=%u ch=%u",
                        backend, s.device.sampleRate, s.device.playback.channels);
        } else {
            TB_AUD_LOGE("ma_device_start failed: %d", static_cast<int>(startRes));
            ma_device_uninit(&s.device);
        }
    } else {
        TB_AUD_LOGE("ma_device_init failed: %d", static_cast<int>(initRes));
    }
}

void stopDeviceUnlocked(AudioState& s) {
    bool wasStarted = false;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        wasStarted = s.deviceStarted;
        s.deviceStarted = false;
        s.audioOpen = false;
    }
    if (wasStarted) {
        ma_device_uninit(&s.device);
    }
}

}  // namespace

void audiow32SetHeadless(bool headless) {
    auto& s = aud();
    std::lock_guard<std::mutex> lk(s.mu);
    s.headless = headless;
}

void audiow32SetPaused(bool paused) {
    aud().paused.store(paused, std::memory_order_release);
}

void audiow32Shutdown() {
    auto& s = aud();
    stopDeviceUnlocked(s);
    std::lock_guard<std::mutex> lk(s.mu);
    s.voices.clear();
    for (auto& kv : s.waves) {
        if (kv.second.guestDataVa) guestArena().free(kv.second.guestDataVa);
    }
    s.waves.clear();
    s.audioOpen = false;
}

void audiow32MixFrames(float* outInterleavedStereo, uint32_t frameCount) {
    auto& s = aud();
    std::lock_guard<std::mutex> lk(s.mu);
    mixLocked(s, outInterleavedStereo, frameCount);
}

uint64_t audiow32NonSilentSamples() {
    return aud().nonSilentCount.load(std::memory_order_relaxed);
}

}  // namespace tb

extern "C" {

// ord#100: UINT AInitialize(VOID)
void imp_audiow32_ord_100(CpuContext* ctx) {
    auto& s = tb::aud();
    std::lock_guard<std::mutex> lk(s.mu);
    s.initialized = true;
    tb::w32_ret(ctx, 0, 0u);  // AUDIO_ERROR_NONE
}

// ord#103: UINT AGetAudioDevCaps(UINT nDeviceId, LPAUDIOCAPS lpCaps)
void imp_audiow32_ord_103(CpuContext* ctx) {
    uint32_t devId = tb::w32_arg(ctx, 0);
    uint32_t capsVa = tb::w32_arg(ctx, 1);
    if (capsVa && devId < 2) {
        std::memset(ctx->mem + capsVa, 0, 36);
        mem_wr16(ctx->mem, capsVa + 0, 1u);
        const char* name = "Tumblebugs Native Audio";
        std::memcpy(ctx->mem + capsVa + 2, name, std::strlen(name) + 1);
        mem_wr32(ctx->mem, capsVa + 32, 0x0000FFFFu);
        tb::w32_ret(ctx, 2, 0u);
    } else {
        tb::w32_ret(ctx, 2, 1u);
    }
}

// ord#106: UINT AOpenAudio(LPAUDIOINFO lpInfo)
// AUDIOINFO (8 bytes): { UINT nDeviceId (+0); WORD wFormat (+4); WORD nSampleRate (+6); }
void imp_audiow32_ord_106(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t infoVa = tb::w32_arg(ctx, 0);
    {
        std::lock_guard<std::mutex> lk(s.mu);
        if (infoVa) {
            mem_wr32(ctx->mem, infoVa + 0u, 0u);  // nDeviceId = 0
            mem_wr16(ctx->mem, infoVa + 4u, tb::kSealFmt16Bit | tb::kSealFmtStereo);
            mem_wr16(ctx->mem, infoVa + 6u, static_cast<uint16_t>(tb::kOutputSampleRate));
        }
        s.audioOpen = true;
    }
    tb::startDeviceUnlocked(s);
    tb::w32_ret(ctx, 1, 0u);
}

// ord#107: UINT ACloseAudio(VOID)
void imp_audiow32_ord_107(CpuContext* ctx) {
    tb::audiow32Shutdown();
    tb::w32_ret(ctx, 0, 0u);
}

// ord#109: UINT AOpenVoices(UINT nVoices)
void imp_audiow32_ord_109(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t nVoices = std::clamp<uint32_t>(tb::w32_arg(ctx, 0), 1u, 64u);
    std::lock_guard<std::mutex> lk(s.mu);
    s.voices.assign(nVoices, tb::SealVoice{});
    tb::w32_ret(ctx, 1, 0u);
}

// ord#115: UINT ACreateAudioData(LPAUDIOWAVE lpWave)
void imp_audiow32_ord_115(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t waveVa = tb::w32_arg(ctx, 0);
    if (!waveVa) { tb::w32_ret(ctx, 1, 1u); return; }

    tb::SealWave w;
    w.guestStructVa = waveVa;
    tb::syncWaveMetadataFromGuest(ctx->mem, waveVa, w);

    uint32_t dataVa = tb::guestArena().alloc(std::max<size_t>(w.lengthBytes + 16u, 64u), true);
    if (!dataVa) { tb::w32_ret(ctx, 1, 2u); return; }

    std::lock_guard<std::mutex> lk(s.mu);
    uint32_t handle = s.nextWaveHandle++;
    w.guestDataVa = dataVa;
    w.pcm.assign(w.lengthBytes, 0);
    s.waves[handle] = std::move(w);

    mem_wr32(ctx->mem, waveVa + 0u, dataVa);
    mem_wr32(ctx->mem, waveVa + 4u, handle);
    tb::w32_ret(ctx, 1, 0u);
}

// ord#116: UINT ADestroyAudioData(LPAUDIOWAVE lpWave)
void imp_audiow32_ord_116(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t waveVa = tb::w32_arg(ctx, 0);
    if (waveVa) {
        uint32_t handle = mem_rd32(ctx->mem, waveVa + 4u);
        std::lock_guard<std::mutex> lk(s.mu);
        for (auto& v : s.voices) {
            if (v.waveHandle == handle) { v.playing = false; v.waveHandle = 0; }
        }
        auto it = s.waves.find(handle);
        if (it != s.waves.end()) {
            if (it->second.guestDataVa) tb::guestArena().free(it->second.guestDataVa);
            s.waves.erase(it);
        }
        mem_wr32(ctx->mem, waveVa + 0u, 0u);
        mem_wr32(ctx->mem, waveVa + 4u, 0u);
    }
    tb::w32_ret(ctx, 1, 0u);
}

// ord#117: UINT AWriteAudioData(LPAUDIOWAVE lpWave, DWORD dwOffset, DWORD dwCount)
void imp_audiow32_ord_117(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t waveVa = tb::w32_arg(ctx, 0);
    uint32_t offset = tb::w32_arg(ctx, 1);
    uint32_t count = tb::w32_arg(ctx, 2);
    if (waveVa && count > 0) {
        uint32_t dataVa = mem_rd32(ctx->mem, waveVa + 0u);
        uint32_t handle = mem_rd32(ctx->mem, waveVa + 4u);
        std::lock_guard<std::mutex> lk(s.mu);
        auto it = s.waves.find(handle);
        if (it != s.waves.end() && dataVa != 0) {
            auto& w = it->second;
            tb::syncWaveMetadataFromGuest(ctx->mem, waveVa, w);
            if (offset < w.pcm.size()) {
                uint32_t copyLen = std::min<uint32_t>(count, static_cast<uint32_t>(w.pcm.size() - offset));
                std::memcpy(w.pcm.data() + offset, ctx->mem + dataVa + offset, copyLen);
            }
        }
    }
    tb::w32_ret(ctx, 3, 0u);
}

// ord#118: UINT ACreateAudioVoice(LPHAC lphVoice)
void imp_audiow32_ord_118(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t outVa = tb::w32_arg(ctx, 0);
    std::lock_guard<std::mutex> lk(s.mu);
    if (s.voices.empty()) s.voices.resize(32);
    for (size_t i = 0; i < s.voices.size(); ++i) {
        if (!s.voices[i].allocated) {
            s.voices[i] = tb::SealVoice{};
            s.voices[i].allocated = true;
            if (outVa) mem_wr32(ctx->mem, outVa, static_cast<uint32_t>(i + 1));
            tb::w32_ret(ctx, 1, 0u);
            return;
        }
    }
    tb::w32_ret(ctx, 1, 8u);  // AUDIO_ERROR_NOHANDLES
}

// ord#119: UINT ADestroyAudioVoice(HAC hVoice)
void imp_audiow32_ord_119(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t h = tb::w32_arg(ctx, 0);
    std::lock_guard<std::mutex> lk(s.mu);
    if (h >= 1 && h <= s.voices.size()) {
        s.voices[h - 1] = tb::SealVoice{};
    }
    tb::w32_ret(ctx, 1, 0u);
}

// ord#121: UINT APrimeVoice(HAC hVoice, LPAUDIOWAVE lpWave)
void imp_audiow32_ord_121(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t h = tb::w32_arg(ctx, 0);
    uint32_t waveVa = tb::w32_arg(ctx, 1);
    std::lock_guard<std::mutex> lk(s.mu);
    if (h >= 1 && h <= s.voices.size() && waveVa) {
        uint32_t handle = mem_rd32(ctx->mem, waveVa + 4u);
        auto& v = s.voices[h - 1];
        v.waveHandle = handle;
        v.samplePos = 0.0;
        v.playing = false;
        auto it = s.waves.find(handle);
        if (it != s.waves.end()) {
            // Game may mutate wFormat / dwLoopStart / dwLoopEnd (e.g. setLooping) after AWriteAudioData
            tb::syncWaveMetadataFromGuest(ctx->mem, waveVa, it->second);
            v.frequency = it->second.sampleRate;
        }
    }
    tb::w32_ret(ctx, 2, 0u);
}

// ord#122: UINT AStartVoice(HAC hVoice)
void imp_audiow32_ord_122(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t h = tb::w32_arg(ctx, 0);
    std::lock_guard<std::mutex> lk(s.mu);
    if (h >= 1 && h <= s.voices.size()) {
        auto& v = s.voices[h - 1];
        auto it = s.waves.find(v.waveHandle);
        if (it != s.waves.end()) {
            auto& w = it->second;
            if (w.guestStructVa) tb::syncWaveMetadataFromGuest(ctx->mem, w.guestStructVa, w);
            const uint32_t frameBytes = ((w.format & tb::kSealFmt16Bit) ? 2u : 1u) *
                                        ((w.format & tb::kSealFmtStereo) ? 2u : 1u);
            const uint32_t totalFrames = frameBytes ? static_cast<uint32_t>(w.pcm.size() / frameBytes) : 0u;
            if (!v.playing && totalFrames > 0u && v.samplePos >= static_cast<double>(totalFrames)) {
                v.samplePos = 0.0;
            }
        }
        v.playing = true;
    }
    tb::w32_ret(ctx, 1, 0u);
}

// ord#123: UINT AStopVoice(HAC hVoice)
void imp_audiow32_ord_123(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t h = tb::w32_arg(ctx, 0);
    std::lock_guard<std::mutex> lk(s.mu);
    if (h >= 1 && h <= s.voices.size()) s.voices[h - 1].playing = false;
    tb::w32_ret(ctx, 1, 0u);
}

// ord#124: UINT ASetVoicePosition(HAC hVoice, LONG dwPosition)
void imp_audiow32_ord_124(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t h = tb::w32_arg(ctx, 0);
    uint32_t pos = tb::w32_arg(ctx, 1);
    std::lock_guard<std::mutex> lk(s.mu);
    if (h >= 1 && h <= s.voices.size()) s.voices[h - 1].samplePos = static_cast<double>(pos);
    tb::w32_ret(ctx, 2, 0u);
}

// ord#125: UINT ASetVoiceFrequency(HAC hVoice, LONG dwFrequency)
void imp_audiow32_ord_125(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t h = tb::w32_arg(ctx, 0);
    uint32_t freq = tb::w32_arg(ctx, 1);
    std::lock_guard<std::mutex> lk(s.mu);
    if (h >= 1 && h <= s.voices.size() && freq > 0) s.voices[h - 1].frequency = freq;
    tb::w32_ret(ctx, 2, 0u);
}

// ord#126: UINT ASetVoiceVolume(HAC hVoice, UINT nVolume)
void imp_audiow32_ord_126(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t h = tb::w32_arg(ctx, 0);
    uint32_t vol = tb::w32_arg(ctx, 1);
    std::lock_guard<std::mutex> lk(s.mu);
    if (h >= 1 && h <= s.voices.size()) s.voices[h - 1].volume = vol;
    tb::w32_ret(ctx, 2, 0u);
}

// ord#127: UINT ASetVoicePanning(HAC hVoice, UINT nPanning)
void imp_audiow32_ord_127(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t h = tb::w32_arg(ctx, 0);
    uint32_t pan = tb::w32_arg(ctx, 1);
    std::lock_guard<std::mutex> lk(s.mu);
    if (h >= 1 && h <= s.voices.size()) s.voices[h - 1].panning = pan;
    tb::w32_ret(ctx, 2, 0u);
}

// ord#128: UINT AGetVoicePosition(HAC hVoice, LPLONG lpdwPosition)
void imp_audiow32_ord_128(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t h = tb::w32_arg(ctx, 0);
    uint32_t outVa = tb::w32_arg(ctx, 1);
    std::lock_guard<std::mutex> lk(s.mu);
    uint32_t pos = 0;
    if (h >= 1 && h <= s.voices.size()) pos = static_cast<uint32_t>(s.voices[h - 1].samplePos);
    if (outVa) mem_wr32(ctx->mem, outVa, pos);
    tb::w32_ret(ctx, 2, 0u);
}

// ord#132: UINT AGetVoiceStatus(HAC hVoice, LPBOOL lpbStopped)
// Note: In SEAL, *lpbStopped = TRUE (1) when voice has STOPPED, FALSE (0) when playing!
void imp_audiow32_ord_132(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t h = tb::w32_arg(ctx, 0);
    uint32_t outVa = tb::w32_arg(ctx, 1);
    std::lock_guard<std::mutex> lk(s.mu);
    uint32_t stopped = 1u;
    if (h >= 1 && h <= s.voices.size() && s.voices[h - 1].playing) stopped = 0u;
    if (outVa) mem_wr32(ctx->mem, outVa, stopped);
    tb::w32_ret(ctx, 2, 0u);
}

// ord#148: UINT ASetAudioMixerValue(UINT nChannel, UINT nValue)
void imp_audiow32_ord_148(CpuContext* ctx) {
    auto& s = tb::aud();
    uint32_t val = tb::w32_arg(ctx, 1);
    std::lock_guard<std::mutex> lk(s.mu);
    s.masterGain = std::clamp(static_cast<float>(val) / 256.0f, 0.0f, 1.0f);
    tb::w32_ret(ctx, 2, 0u);
}

// ord#150: UINT ABeginUpdate(VOID) / ord#151: UINT AEndUpdate(VOID)
void imp_audiow32_ord_150(CpuContext* ctx) { tb::w32_ret(ctx, 0, 0u); }
void imp_audiow32_ord_151(CpuContext* ctx) { tb::w32_ret(ctx, 0, 0u); }

}  // extern "C"
