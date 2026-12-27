#include "audio_mark.h"

#include "log_config.h"

#include <windows.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace audio_mark {
namespace {

constexpr std::uint32_t kRefLagsP[EchoStreamProcessor::kKernelLen]  = {60U, 84U, 89U, 108U, 118U, 142U, 151U, 166U, 175U, 190U, 209U, 223U};
constexpr float         kSignsP[EchoStreamProcessor::kKernelLen]    = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, -1.f, 1.f, 1.f, 1.f, -1.f};

constexpr std::uint32_t kRefLagsD1[EchoStreamProcessor::kKernelLen] = {70U, 74U, 98U, 103U, 122U, 137U, 156U, 161U, 180U, 199U, 214U, 228U};
constexpr float         kSignsD1[EchoStreamProcessor::kKernelLen]   = {-1.f, 1.f, -1.f, -1.f, -1.f, -1.f, 1.f, 1.f, -1.f, 1.f, 1.f, 1.f};

constexpr std::uint32_t kRefLagsD2[EchoStreamProcessor::kKernelLen] = {65U, 79U, 94U, 113U, 127U, 132U, 146U, 170U, 185U, 194U, 204U, 218U};
constexpr float         kSignsD2[EchoStreamProcessor::kKernelLen]   = {1.f, 1.f, 1.f, -1.f, -1.f, 1.f, 1.f, -1.f, -1.f, 1.f, -1.f, -1.f};

constexpr double        kPi              = 3.14159265358979323846;
constexpr std::uint32_t kMinSampleRate   = 8000U;
constexpr std::uint32_t kMaxSampleRate   = 192000U;
constexpr std::uint64_t kMaxSpanBytes    = 64ULL * 1024ULL * 1024ULL;

inline std::uint32_t ScaleLag48k(std::uint32_t lag48, std::uint32_t sr) noexcept {
    const long long scaled = std::llround(
        static_cast<double>(lag48) * static_cast<double>(sr) / 48000.0);
    if (scaled < 1LL) return 1U;
    if (scaled > static_cast<long long>(EchoStreamProcessor::kRingMask)) {
        return static_cast<std::uint32_t>(EchoStreamProcessor::kRingMask);
    }
    return static_cast<std::uint32_t>(scaled);
}

inline float SampleToFloat(float v) noexcept { return v; }
inline float SampleToFloat(std::int16_t v) noexcept { return static_cast<float>(v) * (1.0f / 32768.0f); }

inline void StoreFromFloat(float* dst, float v) noexcept {
    *dst = std::clamp(v, -0.999f, 0.999f);
}

inline void StoreFromFloat(std::int16_t* dst, float v) noexcept {
    const long iv = std::lround(std::clamp(v, -0.999f, 0.999f) * 32767.0f);
    *dst = static_cast<std::int16_t>(std::clamp(iv, -32768L, 32767L));
}

template <typename SampleT>
void ProcessInterleavedImpl(EchoStreamProcessor& st,
                            SampleT* samples,
                            std::uint32_t numFrames,
                            const peer_beacon::AudioMarkPacket& pkt) noexcept {
    if (!samples || numFrames == 0U ||
        st.channels == 0U || st.channels > EchoStreamProcessor::kMaxChannels ||
        st.sampleRate == 0U) {
        return;
    }

    const std::uint32_t nCh = st.channels;
    const bool hasActivePkt = pkt.active && pkt.slotCount > 0U;
    if (hasActivePkt) {
        st.lastValidPkt = pkt;
    }
    const float targetGain = hasActivePkt ? EchoStreamProcessor::kTargetAlpha : 0.0f;

    // Fast path when completely idle (clean audio stays bit-exact, delay line stays warm)
    if (st.currentGain <= 0.0f && targetGain <= 0.0f) {
        for (std::uint32_t f = 0U; f < numFrames; ++f) {
            const SampleT* row = samples + static_cast<std::size_t>(f) * st.channels;
            for (std::uint32_t ch = 0U; ch < nCh; ++ch) {
                st.ring[ch][st.ringPos] = SampleToFloat(row[ch]);
            }
            st.ringPos = (st.ringPos + 1U) & EchoStreamProcessor::kRingMask;
            ++st.sampleCounter;
        }
        return;
    }

    const double invSr = 1.0 / static_cast<double>(st.sampleRate);
    const std::uint32_t slotCount = st.lastValidPkt.slotCount;

    for (std::uint32_t f = 0U; f < numFrames; ++f) {
        if (st.currentGain < targetGain) {
            st.currentGain = std::min(targetGain, st.currentGain + st.rampStep);
        } else if (st.currentGain > targetGain) {
            st.currentGain = std::max(targetGain, st.currentGain - st.rampStep);
        }

        SampleT* row = samples + static_cast<std::size_t>(f) * st.channels;
        float dry[EchoStreamProcessor::kMaxChannels]{};
        for (std::uint32_t ch = 0U; ch < nCh; ++ch) {
            const float x = SampleToFloat(row[ch]);
            dry[ch] = x;
            st.ring[ch][st.ringPos] = x;
        }

        if (st.currentGain > 1e-6f && slotCount > 0U) {
            const double t = static_cast<double>(st.sampleCounter) * invSr;
            const std::uint64_t slotIdx =
                static_cast<std::uint64_t>(std::floor(t * EchoStreamProcessor::kSlotsPerSec)) % slotCount;
            const double carrier = std::sin(2.0 * kPi * EchoStreamProcessor::kCarrierHz * t);
            const float mp = static_cast<float>(static_cast<double>(st.currentGain) * carrier);
            const float m1 = static_cast<float>(static_cast<double>(st.currentGain) *
                                                static_cast<double>(st.lastValidPkt.b1[slotIdx]) * carrier);
            const float m2 = static_cast<float>(static_cast<double>(st.currentGain) *
                                                static_cast<double>(st.lastValidPkt.b2[slotIdx]) * carrier);

            for (std::uint32_t ch = 0U; ch < nCh; ++ch) {
                const float* line = st.ring[ch];
                float accP = 0.0f;
                float acc1 = 0.0f;
                float acc2 = 0.0f;
                for (std::size_t k = 0U; k < EchoStreamProcessor::kKernelLen; ++k) {
                    accP += kSignsP[k]  * line[(st.ringPos - st.lagsP[k])  & EchoStreamProcessor::kRingMask];
                    acc1 += kSignsD1[k] * line[(st.ringPos - st.lagsD1[k]) & EchoStreamProcessor::kRingMask];
                    acc2 += kSignsD2[k] * line[(st.ringPos - st.lagsD2[k]) & EchoStreamProcessor::kRingMask];
                }
                StoreFromFloat(&row[ch], dry[ch] + mp * accP + m1 * acc1 + m2 * acc2);
            }
        }

        st.ringPos = (st.ringPos + 1U) & EchoStreamProcessor::kRingMask;
        ++st.sampleCounter;
    }
}

// ============================================================================
//  WASAPI COM VTable Hook (IAudioClient / IAudioClient3 + IAudioRenderClient)
//  Strict fail-closed invariant:
//    Never guess or fall back to a global device mix format. A render client
//    is processed ONLY when its exact WAVEFORMATEX was captured from
//    IAudioClient::Initialize or IAudioClient3::InitializeSharedAudioStream
//    and bound through IAudioClient::GetService(IAudioRenderClient).
// ============================================================================

struct ClientFmtSlot {
    void*         client     = nullptr;
    StreamFormat  fmt{};
    std::uint64_t lastUseSeq = 0ULL;
};

struct RenderClientSlot {
    SRWLOCK             procLock      = SRWLOCK_INIT;
    void*               render        = nullptr;
    std::uint8_t*       pendingBuf    = nullptr;
    std::uint32_t       pendingFrames = 0U;
    StreamFormat        fmt{};
    EchoStreamProcessor proc{};
    std::uint64_t       lastUseSeq    = 0ULL;
};

using FnUnknownRelease          = ULONG(STDMETHODCALLTYPE*)(void*);
using FnAudioClientInit         = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, AUDCLNT_SHAREMODE, DWORD, REFERENCE_TIME, REFERENCE_TIME, const WAVEFORMATEX*, LPCGUID);
using FnAudioClientGetSvc       = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, REFIID, void**);
using FnAudioClient3InitShared  = HRESULT(STDMETHODCALLTYPE*)(IAudioClient3*, DWORD, UINT32, const WAVEFORMATEX*, LPCGUID);
using FnRenderGetBuffer         = HRESULT(STDMETHODCALLTYPE*)(IAudioRenderClient*, UINT32, BYTE**);
using FnRenderReleaseBuffer     = HRESULT(STDMETHODCALLTYPE*)(IAudioRenderClient*, UINT32, DWORD);

constexpr std::size_t kMaxAudioSlots = 16U;

// Lock ordering invariant: always acquire g_slotsLock BEFORE any slot->procLock.
SRWLOCK           g_lifecycleLock    = SRWLOCK_INIT;
SRWLOCK           g_slotsLock        = SRWLOCK_INIT;
ClientFmtSlot     g_clientSlots[kMaxAudioSlots]{};
RenderClientSlot  g_renderSlots[kMaxAudioSlots]{};
std::uint64_t     g_clientUseSeq     = 0ULL;
std::uint64_t     g_slotUseSeq       = 0ULL;

void**                   g_clientVft            = nullptr;
void**                   g_renderVft            = nullptr;
FnUnknownRelease         g_origClientRel        = nullptr;
FnAudioClientInit        g_origClientInit       = nullptr;
FnAudioClientGetSvc      g_origClientGetSvc     = nullptr;
FnAudioClient3InitShared g_origClient3InitShr   = nullptr;
FnUnknownRelease         g_origRenderRel        = nullptr;
FnRenderGetBuffer        g_origRenderGetBuf     = nullptr;
FnRenderReleaseBuffer    g_origRenderRelBuf     = nullptr;

std::atomic<bool>          g_hooked{false};
std::atomic<bool>          g_shuttingDown{false};
std::atomic<std::uint32_t> g_inFlight{0U};
std::atomic<bool>          g_loggedUntrackedSkip{false};
std::atomic<bool>          g_loggedUnsupportedFmt{false};

struct InFlightGuard {
    InFlightGuard() noexcept { g_inFlight.fetch_add(1U, std::memory_order_seq_cst); }
    ~InFlightGuard() noexcept { g_inFlight.fetch_sub(1U, std::memory_order_seq_cst); }
    InFlightGuard(const InFlightGuard&) = delete;
    InFlightGuard& operator=(const InFlightGuard&) = delete;
};

bool ParseWaveFormatSEH(const WAVEFORMATEX* wfx, StreamFormat& out) noexcept {
    out = StreamFormat{};
    if (!wfx) return false;
    __try {
        if (wfx->nSamplesPerSec < kMinSampleRate || wfx->nSamplesPerSec > kMaxSampleRate) {
            return false;
        }
        if (wfx->nChannels == 0U || wfx->nChannels > EchoStreamProcessor::kMaxChannels) {
            return false;
        }

        const std::uint16_t ch = wfx->nChannels;
        bool isFloat32 = false;
        bool isInt16   = false;
        std::uint16_t expectedAlign = 0U;

        if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wfx->wBitsPerSample == 32U) {
            isFloat32     = true;
            expectedAlign = static_cast<std::uint16_t>(ch * 4U);
        } else if (wfx->wFormatTag == WAVE_FORMAT_PCM && wfx->wBitsPerSample == 16U) {
            isInt16       = true;
            expectedAlign = static_cast<std::uint16_t>(ch * 2U);
        } else if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22U) {
            const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
            if (std::memcmp(&ext->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, sizeof(GUID)) == 0 &&
                wfx->wBitsPerSample == 32U &&
                (ext->Samples.wValidBitsPerSample == 0U || ext->Samples.wValidBitsPerSample == 32U)) {
                isFloat32     = true;
                expectedAlign = static_cast<std::uint16_t>(ch * 4U);
            } else if (std::memcmp(&ext->SubFormat, &KSDATAFORMAT_SUBTYPE_PCM, sizeof(GUID)) == 0 &&
                       wfx->wBitsPerSample == 16U &&
                       (ext->Samples.wValidBitsPerSample == 0U || ext->Samples.wValidBitsPerSample == 16U)) {
                isInt16       = true;
                expectedAlign = static_cast<std::uint16_t>(ch * 2U);
            }
        }

        if ((!isFloat32 && !isInt16) || expectedAlign == 0U || wfx->nBlockAlign != expectedAlign) {
            return false;
        }

        out.valid      = true;
        out.isFloat32  = isFloat32;
        out.isInt16    = isInt16;
        out.sampleRate = wfx->nSamplesPerSec;
        out.channels   = ch;
        out.blockAlign = expectedAlign;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = StreamFormat{};
        return false;
    }
}

bool QueryClientBufferSizeSEH(IAudioClient* client, std::uint32_t& outFrames) noexcept {
    outFrames = 0U;
    if (!client) return false;
    __try {
        UINT32 frames = 0U;
        if (SUCCEEDED(client->GetBufferSize(&frames)) && frames > 0U) {
            outFrames = frames;
            return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

bool CopyWaveFormatSummarySEH(const WAVEFORMATEX* wfx,
                              unsigned& tag,
                              unsigned& sr,
                              unsigned& ch,
                              unsigned& bits,
                              unsigned& align) noexcept {
    tag = sr = ch = bits = align = 0U;
    if (!wfx) return false;
    __try {
        tag   = static_cast<unsigned>(wfx->wFormatTag);
        sr    = static_cast<unsigned>(wfx->nSamplesPerSec);
        ch    = static_cast<unsigned>(wfx->nChannels);
        bits  = static_cast<unsigned>(wfx->wBitsPerSample);
        align = static_cast<unsigned>(wfx->nBlockAlign);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void RegisterClientFmt(void* client, const StreamFormat& fmt) noexcept {
    if (!client || !fmt.valid) return;
    ::AcquireSRWLockExclusive(&g_slotsLock);
    int emptyIdx  = -1;
    int oldestIdx = 0;
    std::uint64_t oldestSeq = ~0ULL;
    for (std::size_t i = 0U; i < kMaxAudioSlots; ++i) {
        if (g_clientSlots[i].client == client) {
            g_clientSlots[i].fmt        = fmt;
            g_clientSlots[i].lastUseSeq = ++g_clientUseSeq;
            ::ReleaseSRWLockExclusive(&g_slotsLock);
            return;
        }
        if (g_clientSlots[i].client == nullptr) {
            if (emptyIdx < 0) emptyIdx = static_cast<int>(i);
        } else if (g_clientSlots[i].lastUseSeq < oldestSeq) {
            oldestSeq = g_clientSlots[i].lastUseSeq;
            oldestIdx = static_cast<int>(i);
        }
    }
    const std::size_t dst = static_cast<std::size_t>((emptyIdx >= 0) ? emptyIdx : oldestIdx);
    g_clientSlots[dst].client     = client;
    g_clientSlots[dst].fmt        = fmt;
    g_clientSlots[dst].lastUseSeq = ++g_clientUseSeq;
    ::ReleaseSRWLockExclusive(&g_slotsLock);
}

void UnregisterClientFmt(void* client) noexcept {
    if (!client) return;
    ::AcquireSRWLockExclusive(&g_slotsLock);
    for (std::size_t i = 0U; i < kMaxAudioSlots; ++i) {
        if (g_clientSlots[i].client == client) {
            g_clientSlots[i].client     = nullptr;
            g_clientSlots[i].fmt        = StreamFormat{};
            g_clientSlots[i].lastUseSeq = 0ULL;
        }
    }
    ::ReleaseSRWLockExclusive(&g_slotsLock);
}

bool LookupClientFmtStrict(void* client, StreamFormat& outFmt) noexcept {
    outFmt = StreamFormat{};
    if (!client) return false;
    ::AcquireSRWLockShared(&g_slotsLock);
    for (std::size_t i = 0U; i < kMaxAudioSlots; ++i) {
        if (g_clientSlots[i].client == client && g_clientSlots[i].fmt.valid) {
            outFmt = g_clientSlots[i].fmt;
            ::ReleaseSRWLockShared(&g_slotsLock);
            return true;
        }
    }
    ::ReleaseSRWLockShared(&g_slotsLock);
    return false;
}

void BindRenderSlot(void* render, const StreamFormat& fmt) noexcept {
    if (!render || !fmt.valid) return;
    ::AcquireSRWLockExclusive(&g_slotsLock);
    int emptyIdx  = -1;
    int oldestIdx = 0;
    std::uint64_t oldestSeq = ~0ULL;

    for (std::size_t i = 0U; i < kMaxAudioSlots; ++i) {
        if (g_renderSlots[i].render == render) {
            RenderClientSlot& slot = g_renderSlots[i];
            ::AcquireSRWLockExclusive(&slot.procLock);
            slot.pendingBuf    = nullptr;
            slot.pendingFrames = 0U;
            slot.fmt           = fmt;
            slot.lastUseSeq    = ++g_slotUseSeq;
            slot.proc.Configure(fmt.sampleRate, fmt.channels);
            ::ReleaseSRWLockExclusive(&slot.procLock);
            ::ReleaseSRWLockExclusive(&g_slotsLock);
            return;
        }
        if (g_renderSlots[i].render == nullptr) {
            if (emptyIdx < 0) emptyIdx = static_cast<int>(i);
        } else if (g_renderSlots[i].lastUseSeq < oldestSeq) {
            oldestSeq = g_renderSlots[i].lastUseSeq;
            oldestIdx = static_cast<int>(i);
        }
    }

    RenderClientSlot& slot = g_renderSlots[(emptyIdx >= 0) ? emptyIdx : oldestIdx];
    ::AcquireSRWLockExclusive(&slot.procLock);
    slot.render        = render;
    slot.pendingBuf    = nullptr;
    slot.pendingFrames = 0U;
    slot.fmt           = fmt;
    slot.lastUseSeq    = ++g_slotUseSeq;
    slot.proc.Configure(fmt.sampleRate, fmt.channels);
    ::ReleaseSRWLockExclusive(&slot.procLock);
    ::ReleaseSRWLockExclusive(&g_slotsLock);
}

void UnbindRenderSlot(void* render) noexcept {
    if (!render) return;
    ::AcquireSRWLockExclusive(&g_slotsLock);
    for (std::size_t i = 0U; i < kMaxAudioSlots; ++i) {
        if (g_renderSlots[i].render == render) {
            RenderClientSlot& slot = g_renderSlots[i];
            ::AcquireSRWLockExclusive(&slot.procLock);
            slot.render        = nullptr;
            slot.pendingBuf    = nullptr;
            slot.pendingFrames = 0U;
            slot.fmt           = StreamFormat{};
            slot.lastUseSeq    = 0ULL;
            slot.proc.Reset();
            ::ReleaseSRWLockExclusive(&slot.procLock);
        }
    }
    ::ReleaseSRWLockExclusive(&g_slotsLock);
}

RenderClientSlot* FindRenderSlotLocked(void* render) noexcept {
    if (!render) return nullptr;
    for (std::size_t i = 0U; i < kMaxAudioSlots; ++i) {
        if (g_renderSlots[i].render == render) {
            return &g_renderSlots[i];
        }
    }
    return nullptr;
}

bool PatchVftSlot(void** vft, std::size_t idx, void* newFn, void** outOrig) noexcept {
    if (!vft || !newFn) return false;
    DWORD oldProt = 0U;
    if (!::VirtualProtect(&vft[idx], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        return false;
    }
    if (outOrig) {
        *outOrig = vft[idx];
    }
    ::InterlockedExchangePointer(&vft[idx], newFn);
    DWORD unused = 0U;
    ::VirtualProtect(&vft[idx], sizeof(void*), oldProt, &unused);
    return true;
}

void RestoreVftSlot(void** vft, std::size_t idx, void* expectedOurFn, void* origFn) noexcept {
    if (!vft || !origFn) return;
    DWORD oldProt = 0U;
    if (!::VirtualProtect(&vft[idx], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        return;
    }
    ::InterlockedCompareExchangePointer(&vft[idx], origFn, expectedOurFn);
    DWORD unused = 0U;
    ::VirtualProtect(&vft[idx], sizeof(void*), oldProt, &unused);
}

bool ProcessPendingBufferSEH(RenderClientSlot& slot,
                             std::uint8_t* data,
                             std::uint32_t numFrames,
                             const peer_beacon::AudioMarkPacket& pkt) noexcept {
    if (!data || numFrames == 0U || !slot.fmt.valid) return true;
    __try {
        if (slot.fmt.isFloat32) {
            slot.proc.ProcessFloatInterleaved(reinterpret_cast<float*>(data), numFrames, pkt);
        } else if (slot.fmt.isInt16) {
            slot.proc.ProcessInt16Interleaved(reinterpret_cast<std::int16_t*>(data), numFrames, pkt);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

ULONG STDMETHODCALLTYPE Hook_IAudioClient_Release(void* This) {
    InFlightGuard guard;
    const ULONG ref = g_origClientRel ? g_origClientRel(This) : 0UL;
    if (ref == 0UL && !g_shuttingDown.load(std::memory_order_seq_cst)) {
        detail::OnClientDestroyed(This);
    }
    return ref;
}

HRESULT STDMETHODCALLTYPE Hook_IAudioClient_Initialize(IAudioClient* This,
                                                       AUDCLNT_SHAREMODE ShareMode,
                                                       DWORD StreamFlags,
                                                       REFERENCE_TIME hnsBufferDuration,
                                                       REFERENCE_TIME hnsPeriodicity,
                                                       const WAVEFORMATEX* pFormat,
                                                       LPCGUID AudioSessionGuid) {
    InFlightGuard guard;
    const HRESULT hr = g_origClientInit
                           ? g_origClientInit(This, ShareMode, StreamFlags, hnsBufferDuration,
                                              hnsPeriodicity, pFormat, AudioSessionGuid)
                           : E_FAIL;
    if (!g_shuttingDown.load(std::memory_order_seq_cst)) {
        std::uint32_t bufFrames = 0U;
        if (SUCCEEDED(hr) && pFormat && (StreamFlags & AUDCLNT_STREAMFLAGS_LOOPBACK) == 0U) {
            (void)QueryClientBufferSizeSEH(This, bufFrames);
        }
        detail::OnClientInitialize(This, hr, StreamFlags, pFormat, bufFrames);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_IAudioClient3_InitializeSharedAudioStream(IAudioClient3* This,
                                                                         DWORD StreamFlags,
                                                                         UINT32 PeriodInFrames,
                                                                         const WAVEFORMATEX* pFormat,
                                                                         LPCGUID AudioSessionGuid) {
    InFlightGuard guard;
    const HRESULT hr = g_origClient3InitShr
                           ? g_origClient3InitShr(This, StreamFlags, PeriodInFrames, pFormat, AudioSessionGuid)
                           : E_FAIL;
    if (!g_shuttingDown.load(std::memory_order_seq_cst)) {
        std::uint32_t bufFrames = 0U;
        if (SUCCEEDED(hr) && pFormat && (StreamFlags & AUDCLNT_STREAMFLAGS_LOOPBACK) == 0U) {
            (void)QueryClientBufferSizeSEH(This, bufFrames);
        }
        detail::OnClientInitialize(This, hr, StreamFlags, pFormat, bufFrames);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_IAudioClient_GetService(IAudioClient* This,
                                                       REFIID riid,
                                                       void** ppv) {
    InFlightGuard guard;
    const HRESULT hr = g_origClientGetSvc ? g_origClientGetSvc(This, riid, ppv) : E_FAIL;
    if (!g_shuttingDown.load(std::memory_order_seq_cst) &&
        SUCCEEDED(hr) && ppv && *ppv && ::IsEqualGUID(riid, __uuidof(IAudioRenderClient))) {
        detail::OnClientGetRenderService(This, hr, *ppv);
    }
    return hr;
}

ULONG STDMETHODCALLTYPE Hook_IAudioRenderClient_Release(void* This) {
    InFlightGuard guard;
    const ULONG ref = g_origRenderRel ? g_origRenderRel(This) : 0UL;
    if (ref == 0UL && !g_shuttingDown.load(std::memory_order_seq_cst)) {
        detail::OnRenderDestroyed(This);
    }
    return ref;
}

HRESULT STDMETHODCALLTYPE Hook_IAudioRenderClient_GetBuffer(IAudioRenderClient* This,
                                                            UINT32 NumFramesRequested,
                                                            BYTE** ppData) {
    InFlightGuard guard;
    const HRESULT hr = g_origRenderGetBuf ? g_origRenderGetBuf(This, NumFramesRequested, ppData) : E_FAIL;
    if (!g_shuttingDown.load(std::memory_order_seq_cst)) {
        std::uint8_t* data = (SUCCEEDED(hr) && ppData) ? *ppData : nullptr;
        detail::OnRenderGetBuffer(This, hr, NumFramesRequested, data);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_IAudioRenderClient_ReleaseBuffer(IAudioRenderClient* This,
                                                                UINT32 NumFramesWritten,
                                                                DWORD dwFlags) {
    InFlightGuard guard;
    if (!g_shuttingDown.load(std::memory_order_seq_cst)) {
        peer_beacon::AudioMarkPacket pkt{};
        bool snapBusy = false;
        (void)peer_beacon::GetCurrentAudioMarkPacket(pkt, &snapBusy);
        detail::OnRenderReleaseBuffer(This, NumFramesWritten, dwFlags, pkt, snapBusy);
    }

    return g_origRenderRelBuf ? g_origRenderRelBuf(This, NumFramesWritten, dwFlags) : E_FAIL;
}

} // namespace

namespace detail {

bool ParseWaveFormatEx(const void* pWaveFormatEx, StreamFormat& out) noexcept {
    return ParseWaveFormatSEH(static_cast<const WAVEFORMATEX*>(pWaveFormatEx), out);
}

bool IsWritableCommittedSpan(const void* ptr, std::size_t bytes) noexcept {
    if (!ptr || bytes == 0U || bytes > kMaxSpanBytes) return false;
    const std::uintptr_t start = reinterpret_cast<std::uintptr_t>(ptr);
    if (start < 0x10000ULL) return false;
    if (bytes > (static_cast<std::size_t>(~0ULL) - start)) return false;

    std::uintptr_t cur = start;
    std::size_t remaining = bytes;
    for (int hops = 0; hops < 8 && remaining > 0U; ++hops) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) != sizeof(mbi)) {
            return false;
        }
        if (mbi.State != MEM_COMMIT) {
            return false;
        }
        if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0U) {
            return false;
        }
        const DWORD baseProt = mbi.Protect & 0xFFU;
        const bool writable = (baseProt == PAGE_READWRITE) ||
                              (baseProt == PAGE_WRITECOPY) ||
                              (baseProt == PAGE_EXECUTE_READWRITE) ||
                              (baseProt == PAGE_EXECUTE_WRITECOPY);
        if (!writable) {
            return false;
        }
        const std::uintptr_t regionEnd =
            reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (regionEnd <= cur) {
            return false;
        }
        const std::size_t avail = static_cast<std::size_t>(regionEnd - cur);
        if (avail >= remaining) {
            return true;
        }
        cur = regionEnd;
        remaining -= avail;
    }
    return remaining == 0U;
}

void ResetTrackingState() noexcept {
    ::AcquireSRWLockExclusive(&g_slotsLock);
    for (std::size_t i = 0U; i < kMaxAudioSlots; ++i) {
        g_clientSlots[i] = ClientFmtSlot{};
        RenderClientSlot& slot = g_renderSlots[i];
        ::AcquireSRWLockExclusive(&slot.procLock);
        slot.render        = nullptr;
        slot.pendingBuf    = nullptr;
        slot.pendingFrames = 0U;
        slot.fmt           = StreamFormat{};
        slot.lastUseSeq    = 0ULL;
        slot.proc.Reset();
        ::ReleaseSRWLockExclusive(&slot.procLock);
    }
    g_clientUseSeq = 0ULL;
    g_slotUseSeq   = 0ULL;
    g_loggedUntrackedSkip.store(false, std::memory_order_relaxed);
    g_loggedUnsupportedFmt.store(false, std::memory_order_relaxed);
    ::ReleaseSRWLockExclusive(&g_slotsLock);
}

void OnClientInitialize(void* client,
                        long hr,
                        std::uint32_t streamFlags,
                        const void* pWaveFormatEx,
                        std::uint32_t bufferFrames) noexcept {
    if (!client) return;
    if (FAILED(static_cast<HRESULT>(hr))) {
        if (static_cast<HRESULT>(hr) != AUDCLNT_E_ALREADY_INITIALIZED) {
            UnregisterClientFmt(client);
        }
        return;
    }
    if (!pWaveFormatEx || (streamFlags & AUDCLNT_STREAMFLAGS_LOOPBACK) != 0U) {
        UnregisterClientFmt(client);
        return;
    }
    StreamFormat fmt{};
    if (!ParseWaveFormatEx(pWaveFormatEx, fmt)) {
        UnregisterClientFmt(client);
        if (!g_loggedUnsupportedFmt.exchange(true, std::memory_order_acq_rel)) {
            unsigned tag = 0U, sr = 0U, ch = 0U, bits = 0U, align = 0U;
            if (CopyWaveFormatSummarySEH(static_cast<const WAVEFORMATEX*>(pWaveFormatEx),
                                         tag, sr, ch, bits, align)) {
                app::Log("audio: bypassing unsupported WASAPI stream format (tag=0x%X sr=%u ch=%u bits=%u align=%u)",
                         tag, sr, ch, bits, align);
            } else {
                app::Log("audio: bypassing unreadable WASAPI stream format");
            }
        }
        return;
    }
    fmt.bufferFrames = bufferFrames;
    RegisterClientFmt(client, fmt);
}

void OnClientGetRenderService(void* client, long hr, void* renderClient) noexcept {
    if (!renderClient || FAILED(static_cast<HRESULT>(hr))) return;
    StreamFormat fmt{};
    if (LookupClientFmtStrict(client, fmt)) {
        BindRenderSlot(renderClient, fmt);
        app::Log("audio: bound render client %p (%s %uHz %uch align=%u bufFrames=%u)",
                 renderClient,
                 fmt.isFloat32 ? "f32" : "i16",
                 static_cast<unsigned>(fmt.sampleRate),
                 static_cast<unsigned>(fmt.channels),
                 static_cast<unsigned>(fmt.blockAlign),
                 static_cast<unsigned>(fmt.bufferFrames));
    } else {
        // Strict fail-closed: evict any stale binding at this reused COM address.
        UnbindRenderSlot(renderClient);
        if (!g_loggedUntrackedSkip.exchange(true, std::memory_order_acq_rel)) {
            app::Log("audio: skipping render client %p with untracked/unsupported IAudioClient format (fail-closed)",
                     renderClient);
        }
    }
}

void OnClientDestroyed(void* client) noexcept {
    UnregisterClientFmt(client);
}

void OnRenderGetBuffer(void* renderClient,
                       long hr,
                       std::uint32_t numFramesRequested,
                       std::uint8_t* data) noexcept {
    if (!renderClient) return;
    ::AcquireSRWLockShared(&g_slotsLock);
    RenderClientSlot* slot = FindRenderSlotLocked(renderClient);
    if (!slot) {
        ::ReleaseSRWLockShared(&g_slotsLock);
        if (SUCCEEDED(static_cast<HRESULT>(hr)) &&
            !g_loggedUntrackedSkip.exchange(true, std::memory_order_acq_rel)) {
            app::Log("audio: skipping untracked/pre-existing render client %p (fail-closed)", renderClient);
        }
        return;
    }
    ::AcquireSRWLockExclusive(&slot->procLock);
    ::ReleaseSRWLockShared(&g_slotsLock);
    if (slot->render == renderClient && slot->fmt.valid &&
        SUCCEEDED(static_cast<HRESULT>(hr)) && data != nullptr && numFramesRequested > 0U) {
        slot->pendingBuf    = data;
        slot->pendingFrames = numFramesRequested;
    } else {
        slot->pendingBuf    = nullptr;
        slot->pendingFrames = 0U;
    }
    ::ReleaseSRWLockExclusive(&slot->procLock);
}

void OnRenderReleaseBuffer(void* renderClient,
                           std::uint32_t numFramesWritten,
                           std::uint32_t flags,
                           const peer_beacon::AudioMarkPacket& pkt,
                           bool snapBusy) noexcept {
    if (!renderClient) return;
    ::AcquireSRWLockShared(&g_slotsLock);
    RenderClientSlot* slot = FindRenderSlotLocked(renderClient);
    if (!slot) {
        ::ReleaseSRWLockShared(&g_slotsLock);
        return;
    }
    ::AcquireSRWLockExclusive(&slot->procLock);
    ::ReleaseSRWLockShared(&g_slotsLock);

    std::uint8_t* const buf  = slot->pendingBuf;
    const std::uint32_t pFrm = slot->pendingFrames;
    slot->pendingBuf         = nullptr;
    slot->pendingFrames      = 0U;

    const bool validSlot = (slot->render == renderClient) && slot->fmt.valid &&
                           (slot->proc.channels == slot->fmt.channels) &&
                           (slot->fmt.channels > 0U) &&
                           (slot->fmt.channels <= EchoStreamProcessor::kMaxChannels) &&
                           (slot->fmt.blockAlign ==
                            static_cast<std::uint16_t>(slot->fmt.channels * (slot->fmt.isFloat32 ? 4U : 2U)));

    if (validSlot && numFramesWritten > 0U && pFrm > 0U && numFramesWritten <= pFrm) {
        const bool withinBufCap = (slot->fmt.bufferFrames == 0U) || (numFramesWritten <= slot->fmt.bufferFrames);
        if (withinBufCap) {
            const peer_beacon::AudioMarkPacket& effPkt =
                snapBusy ? slot->proc.lastValidPkt : pkt;
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0U) {
                slot->proc.AdvanceSilent(numFramesWritten, effPkt);
            } else if (buf != nullptr) {
                const std::uint64_t reqBytes =
                    static_cast<std::uint64_t>(numFramesWritten) *
                    static_cast<std::uint64_t>(slot->fmt.blockAlign);
                if (reqBytes > 0ULL && reqBytes <= kMaxSpanBytes &&
                    IsWritableCommittedSpan(buf, static_cast<std::size_t>(reqBytes))) {
                    if (!ProcessPendingBufferSEH(*slot, buf, numFramesWritten, effPkt)) {
                        slot->fmt.valid = false;
                        slot->proc.Reset();
                        app::Log("audio: SEH fault on render client %p; quarantining slot", renderClient);
                    }
                }
            }
        }
    }

    ::ReleaseSRWLockExclusive(&slot->procLock);
}

void OnRenderDestroyed(void* renderClient) noexcept {
    UnbindRenderSlot(renderClient);
}

} // namespace detail

void EchoStreamProcessor::Configure(std::uint32_t sr, std::uint32_t ch) noexcept {
    sampleRate    = (sr > 0U) ? sr : 48000U;
    channels      = (ch > 0U && ch <= kMaxChannels) ? ch : 0U;
    sampleCounter = 0ULL;
    ringPos       = 0U;
    currentGain   = 0.0f;
    rampStep      = kTargetAlpha / std::max(1.0f, 0.010f * static_cast<float>(sampleRate));
    lastValidPkt  = peer_beacon::AudioMarkPacket{};
    for (std::size_t k = 0U; k < kKernelLen; ++k) {
        lagsP[k]  = ScaleLag48k(kRefLagsP[k], sampleRate);
        lagsD1[k] = ScaleLag48k(kRefLagsD1[k], sampleRate);
        lagsD2[k] = ScaleLag48k(kRefLagsD2[k], sampleRate);
    }
    std::memset(ring, 0, sizeof(ring));
}

void EchoStreamProcessor::Reset() noexcept {
    sampleCounter = 0ULL;
    ringPos       = 0U;
    currentGain   = 0.0f;
    lastValidPkt  = peer_beacon::AudioMarkPacket{};
    std::memset(ring, 0, sizeof(ring));
}

void EchoStreamProcessor::AdvanceSilent(std::uint32_t numFrames,
                                        const peer_beacon::AudioMarkPacket& pkt) noexcept {
    if (numFrames == 0U || channels == 0U || channels > kMaxChannels || sampleRate == 0U) {
        return;
    }
    const bool hasActivePkt = pkt.active && pkt.slotCount > 0U;
    if (hasActivePkt) {
        lastValidPkt = pkt;
    }
    const float targetGain = hasActivePkt ? kTargetAlpha : 0.0f;
    const float deltaGain  = rampStep * static_cast<float>(numFrames);
    if (currentGain < targetGain) {
        currentGain = std::min(targetGain, currentGain + deltaGain);
    } else if (currentGain > targetGain) {
        currentGain = std::max(targetGain, currentGain - deltaGain);
    }

    if (numFrames >= kRingCap) {
        std::memset(ring, 0, sizeof(ring));
        ringPos = (ringPos + numFrames) & kRingMask;
    } else {
        for (std::uint32_t f = 0U; f < numFrames; ++f) {
            for (std::uint32_t ch = 0U; ch < channels; ++ch) {
                ring[ch][ringPos] = 0.0f;
            }
            ringPos = (ringPos + 1U) & kRingMask;
        }
    }
    sampleCounter += numFrames;
}

void EchoStreamProcessor::ProcessFloatInterleaved(float* samples,
                                                  std::uint32_t numFrames,
                                                  const peer_beacon::AudioMarkPacket& pkt) noexcept {
    ProcessInterleavedImpl(*this, samples, numFrames, pkt);
}

void EchoStreamProcessor::ProcessInt16Interleaved(std::int16_t* samples,
                                                  std::uint32_t numFrames,
                                                  const peer_beacon::AudioMarkPacket& pkt) noexcept {
    ProcessInterleavedImpl(*this, samples, numFrames, pkt);
}

void Init() noexcept {
    if (g_shuttingDown.load(std::memory_order_seq_cst) ||
        g_hooked.load(std::memory_order_acquire)) {
        return;
    }

    const HRESULT hrCom = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didComInit = (hrCom == S_OK || hrCom == S_FALSE);

    IMMDeviceEnumerator* pEnum    = nullptr;
    IMMDevice*           pDev     = nullptr;
    IAudioClient*        pClient  = nullptr;
    IAudioClient3*       pClient3 = nullptr;
    IAudioRenderClient*  pRender  = nullptr;
    WAVEFORMATEX*        pMixFmt  = nullptr;

    auto releaseDummy = [&]() noexcept {
        if (pRender)  { pRender->Release();  pRender = nullptr; }
        if (pClient3) { pClient3->Release(); pClient3 = nullptr; }
        if (pClient)  { pClient->Release();  pClient = nullptr; }
        if (pDev)     { pDev->Release();     pDev = nullptr; }
        if (pEnum)    { pEnum->Release();    pEnum = nullptr; }
        if (pMixFmt)  { ::CoTaskMemFree(pMixFmt); pMixFmt = nullptr; }
        if (didComInit) ::CoUninitialize();
    };

    HRESULT hr = ::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&pEnum));
    if (FAILED(hr) || !pEnum) {
        app::Log("audio: CoCreateInstance(MMDeviceEnumerator) unavailable hr=0x%08lX", static_cast<unsigned long>(hr));
        releaseDummy();
        return;
    }

    hr = pEnum->GetDefaultAudioEndpoint(eRender, eConsole, &pDev);
    if (FAILED(hr) || !pDev) {
        app::Log("audio: no default render endpoint hr=0x%08lX", static_cast<unsigned long>(hr));
        releaseDummy();
        return;
    }

    hr = pDev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&pClient));
    if (FAILED(hr) || !pClient) {
        app::Log("audio: IAudioClient activation failed hr=0x%08lX", static_cast<unsigned long>(hr));
        releaseDummy();
        return;
    }

    hr = pClient->GetMixFormat(&pMixFmt);
    if (FAILED(hr) || !pMixFmt) {
        app::Log("audio: GetMixFormat failed hr=0x%08lX", static_cast<unsigned long>(hr));
        releaseDummy();
        return;
    }

    hr = pClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 500000LL, 0, pMixFmt, nullptr);
    if (FAILED(hr)) {
        app::Log("audio: dummy IAudioClient::Initialize failed hr=0x%08lX", static_cast<unsigned long>(hr));
        releaseDummy();
        return;
    }

    hr = pClient->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&pRender));
    if (FAILED(hr) || !pRender) {
        app::Log("audio: IAudioRenderClient service unavailable hr=0x%08lX", static_cast<unsigned long>(hr));
        releaseDummy();
        return;
    }

    // Snapshot COM vtable pointers while keeping dummy objects alive across PatchVftSlot
    void** clientVft = *reinterpret_cast<void***>(pClient);
    void** renderVft = *reinterpret_cast<void***>(pRender);

    if (!clientVft || !renderVft) {
        app::Log("audio: invalid COM vtable while installing post-pass");
        releaseDummy();
        return;
    }

    // Only hook slot 20 (IAudioClient3::InitializeSharedAudioStream) when the COM object
    // exposes IAudioClient3 on the same primary interface pointer and vtable as IAudioClient
    // (true for Windows AudioSes.dll CAudioClient). Separate tear-offs are intentionally not
    // hooked so streams initialized via them remain fail-closed rather than risking identity mismatch.
    bool canHookClient3 = false;
    if (SUCCEEDED(pClient->QueryInterface(__uuidof(IAudioClient3), reinterpret_cast<void**>(&pClient3))) && pClient3) {
        void** client3Vft = *reinterpret_cast<void***>(pClient3);
        if (reinterpret_cast<void*>(pClient3) == reinterpret_cast<void*>(pClient) &&
            client3Vft == clientVft &&
            client3Vft[20] != nullptr) {
            canHookClient3 = true;
        }
    }

    if (g_shuttingDown.load(std::memory_order_seq_cst) ||
        g_hooked.load(std::memory_order_acquire)) {
        releaseDummy();
        return;
    }

    // Pin this module BEFORE acquiring g_lifecycleLock (avoiding Loader Lock inversion) and
    // BEFORE exposing hook pointers in AudioSes.dll's shared COM vtables. Restoring vtable
    // slots + an entry counter alone cannot close the window where a caller already fetched
    // a hook pointer before unpatch; GET_MODULE_HANDLE_EX_FLAG_PIN guarantees hook code
    // remains mapped for the lifetime of the process.
    HMODULE pinnedMod = nullptr;
    if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                              reinterpret_cast<LPCWSTR>(&Init),
                              &pinnedMod)) {
        app::Log("audio: failed to pin module before WASAPI vtable patch (err=%lu); audio post-pass disabled",
                 static_cast<unsigned long>(::GetLastError()));
        releaseDummy();
        return;
    }

    ::AcquireSRWLockExclusive(&g_lifecycleLock);
    if (g_shuttingDown.load(std::memory_order_seq_cst) ||
        g_hooked.load(std::memory_order_acquire)) {
        ::ReleaseSRWLockExclusive(&g_lifecycleLock);
        releaseDummy();
        return;
    }

    void* origClientRel  = clientVft[2];
    void* origInit       = clientVft[3];
    void* origGetSvc     = clientVft[14];
    void* origInitShared = canHookClient3 ? clientVft[20] : nullptr;
    void* origRenderRel  = renderVft[2];
    void* origGetBuf     = renderVft[3];
    void* origRelBuf     = renderVft[4];

    if (origGetBuf == reinterpret_cast<void*>(&Hook_IAudioRenderClient_GetBuffer)) {
        ::ReleaseSRWLockExclusive(&g_lifecycleLock);
        app::Log("audio: render vtable already hooked by this module");
        releaseDummy();
        return;
    }

    g_clientVft          = clientVft;
    g_renderVft          = renderVft;
    g_origClientRel      = reinterpret_cast<FnUnknownRelease>(origClientRel);
    g_origClientInit     = reinterpret_cast<FnAudioClientInit>(origInit);
    g_origClientGetSvc   = reinterpret_cast<FnAudioClientGetSvc>(origGetSvc);
    g_origClient3InitShr = reinterpret_cast<FnAudioClient3InitShared>(origInitShared);
    g_origRenderRel      = reinterpret_cast<FnUnknownRelease>(origRenderRel);
    g_origRenderGetBuf   = reinterpret_cast<FnRenderGetBuffer>(origGetBuf);
    g_origRenderRelBuf   = reinterpret_cast<FnRenderReleaseBuffer>(origRelBuf);

    bool okPatch =
        PatchVftSlot(clientVft, 2U,  reinterpret_cast<void*>(&Hook_IAudioClient_Release), nullptr) &&
        PatchVftSlot(clientVft, 3U,  reinterpret_cast<void*>(&Hook_IAudioClient_Initialize), nullptr) &&
        PatchVftSlot(clientVft, 14U, reinterpret_cast<void*>(&Hook_IAudioClient_GetService), nullptr) &&
        PatchVftSlot(renderVft, 2U,  reinterpret_cast<void*>(&Hook_IAudioRenderClient_Release), nullptr) &&
        PatchVftSlot(renderVft, 3U,  reinterpret_cast<void*>(&Hook_IAudioRenderClient_GetBuffer), nullptr) &&
        PatchVftSlot(renderVft, 4U,  reinterpret_cast<void*>(&Hook_IAudioRenderClient_ReleaseBuffer), nullptr);

    bool hookedClient3 = false;
    if (okPatch && canHookClient3) {
        hookedClient3 = PatchVftSlot(clientVft, 20U,
                                     reinterpret_cast<void*>(&Hook_IAudioClient3_InitializeSharedAudioStream),
                                     nullptr);
        if (!hookedClient3) {
            g_origClient3InitShr = nullptr;
        }
    }

    if (!okPatch) {
        RestoreVftSlot(clientVft, 2U,  reinterpret_cast<void*>(&Hook_IAudioClient_Release), origClientRel);
        RestoreVftSlot(clientVft, 3U,  reinterpret_cast<void*>(&Hook_IAudioClient_Initialize), origInit);
        RestoreVftSlot(clientVft, 14U, reinterpret_cast<void*>(&Hook_IAudioClient_GetService), origGetSvc);
        if (hookedClient3) {
            RestoreVftSlot(clientVft, 20U,
                           reinterpret_cast<void*>(&Hook_IAudioClient3_InitializeSharedAudioStream),
                           origInitShared);
        }
        RestoreVftSlot(renderVft, 2U,  reinterpret_cast<void*>(&Hook_IAudioRenderClient_Release), origRenderRel);
        RestoreVftSlot(renderVft, 3U,  reinterpret_cast<void*>(&Hook_IAudioRenderClient_GetBuffer), origGetBuf);
        RestoreVftSlot(renderVft, 4U,  reinterpret_cast<void*>(&Hook_IAudioRenderClient_ReleaseBuffer), origRelBuf);
        g_clientVft          = nullptr;
        g_renderVft          = nullptr;
        g_origClient3InitShr = nullptr;
        ::ReleaseSRWLockExclusive(&g_lifecycleLock);
        app::Log("audio: failed to patch WASAPI vtables; audio post-pass disabled");
        releaseDummy();
        return;
    }

    g_hooked.store(true, std::memory_order_release);
    ::ReleaseSRWLockExclusive(&g_lifecycleLock);

    app::Log("audio: WASAPI post-pass hooked (IAudioClient3=%s, fail-closed for untracked streams)",
             hookedClient3 ? "ON" : "OFF");
    releaseDummy();
}

void Shutdown() noexcept {
    g_shuttingDown.store(true, std::memory_order_seq_cst);

    ::AcquireSRWLockExclusive(&g_lifecycleLock);
    const bool wasHooked = g_hooked.exchange(false, std::memory_order_acq_rel);
    if (wasHooked) {
        if (g_clientVft) {
            RestoreVftSlot(g_clientVft, 2U,  reinterpret_cast<void*>(&Hook_IAudioClient_Release),
                           reinterpret_cast<void*>(g_origClientRel));
            RestoreVftSlot(g_clientVft, 3U,  reinterpret_cast<void*>(&Hook_IAudioClient_Initialize),
                           reinterpret_cast<void*>(g_origClientInit));
            RestoreVftSlot(g_clientVft, 14U, reinterpret_cast<void*>(&Hook_IAudioClient_GetService),
                           reinterpret_cast<void*>(g_origClientGetSvc));
            if (g_origClient3InitShr) {
                RestoreVftSlot(g_clientVft, 20U,
                               reinterpret_cast<void*>(&Hook_IAudioClient3_InitializeSharedAudioStream),
                               reinterpret_cast<void*>(g_origClient3InitShr));
            }
        }
        if (g_renderVft) {
            RestoreVftSlot(g_renderVft, 2U, reinterpret_cast<void*>(&Hook_IAudioRenderClient_Release),
                           reinterpret_cast<void*>(g_origRenderRel));
            RestoreVftSlot(g_renderVft, 3U, reinterpret_cast<void*>(&Hook_IAudioRenderClient_GetBuffer),
                           reinterpret_cast<void*>(g_origRenderGetBuf));
            RestoreVftSlot(g_renderVft, 4U, reinterpret_cast<void*>(&Hook_IAudioRenderClient_ReleaseBuffer),
                           reinterpret_cast<void*>(g_origRenderRelBuf));
        }
    }
    ::ReleaseSRWLockExclusive(&g_lifecycleLock);

    if (!wasHooked) {
        return;
    }

    for (int i = 0; i < 50 && g_inFlight.load(std::memory_order_seq_cst) != 0U; ++i) {
        ::Sleep(1);
    }

    if (g_inFlight.load(std::memory_order_seq_cst) == 0U) {
        detail::ResetTrackingState();
    }
}

bool IsHooked() noexcept {
    return g_hooked.load(std::memory_order_acquire);
}

} // namespace audio_mark
