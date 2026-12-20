// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// shim/audio_bridge.c - Thin C11 OS audio sink bridge for goose-audio.
//
// Compiles cleanly with `-std=c11 -Wall -Wextra -Werror` and `/std:c11` with
// zero link-time audio SDK dependencies:
// - Windows: dynamic WASAPI event-driven shared-mode output (`ole32.dll` +
//   optional `avrt.dll`), falling back to dynamic `winmm.dll` waveOut float32
//   and int16 PCM.
// - Linux: dynamic `libpulse-simple.so.0` or `libasound.so.2` (`dlopen`/`dlsym`)
//   with POSIX pthread feed thread.
// - macOS: dynamic `AudioToolbox.framework` AudioQueue (`dlopen`/`dlsym`).
//
// In headless environments without audio hardware or daemons,
// `goose_audio_native_open` fails closed and returns `0`.

#ifndef _WIN32
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#elif _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif
#else
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#endif

// ============================================================================
// Goose <-> C ABI slice structs & configuration constants
// ============================================================================

typedef struct {
    const float *data;
    int64_t      len;
} KometaAudioF32Ro;

typedef struct {
    const uint8_t *data;
    int64_t        len;
} KometaAudioU8Ro;

typedef struct {
    uint8_t *data;
    int64_t  len;
} KometaAudioU8Mut;

// Invariant(audio.goose:140): slice structs must stay 16 bytes {data, len} to match Goose FFI slice ABI. Cost: pointer/length skew crashes or leaks memory on every native PCM write and device-id read.
_Static_assert(sizeof(KometaAudioF32Ro) == 16, "KometaAudioF32Ro must match Goose slice ABI");
_Static_assert(sizeof(KometaAudioU8Ro) == 16, "KometaAudioU8Ro must match Goose slice ABI");
_Static_assert(sizeof(KometaAudioU8Mut) == 16, "KometaAudioU8Mut must match Goose slice ABI");

#define KOMETA_AUDIO_DEVICE_ID_CAP 128u

#define KOMETA_AUDIO_MAX_SLOTS       32u
#define KOMETA_AUDIO_MIN_RATE        8000u
#define KOMETA_AUDIO_MAX_RATE        192000u
#define KOMETA_AUDIO_MIN_CH          1u
#define KOMETA_AUDIO_MAX_CH          8u
#define KOMETA_AUDIO_RING_MIN_FRAMES 2u
#define KOMETA_AUDIO_RING_MAX_FRAMES (1u << 20)
#define KOMETA_AUDIO_CACHE_LINE      128u

#if defined(_MSC_VER) && !defined(__clang__)
#define KOMETA_ALIGN_CACHE __declspec(align(128))
#else
#define KOMETA_ALIGN_CACHE __attribute__((aligned(128)))
#endif

// ============================================================================
// Portable atomic helpers (MSVC intrinsics / GCC-Clang __atomic builtins)
// ============================================================================

static inline uint32_t k_load_u32_acq(const volatile uint32_t *p) {
#if defined(_MSC_VER) && !defined(__clang__)
    return (uint32_t)_InterlockedOr((volatile LONG *)p, 0);
#else
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#endif
}

static inline void k_store_u32_rel(volatile uint32_t *p, uint32_t v) {
#if defined(_MSC_VER) && !defined(__clang__)
    (void)_InterlockedExchange((volatile LONG *)p, (LONG)v);
#else
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
#endif
}

// Quirk(atomics): suffix `_rel` performs a relaxed load (ReadNoFence64 on MSVC x64/ARM64, __ATOMIC_RELAXED on GCC/Clang), not a release load. Used at lines 725 and 2665 for the caller's own cursor; peer cursor reads use k_load_u64_acq. Cost: assuming acquire or release semantics from the `_rel` name risks cursor reordering if called on a peer-owned cursor.
static inline uint64_t k_load_u64_rel(const volatile uint64_t *p) {
#if defined(_MSC_VER) && !defined(__clang__)
#if defined(_M_X64) || defined(_M_ARM64)
    return (uint64_t)ReadNoFence64((const volatile LONG64 *)p);
#else
    return (uint64_t)_InterlockedOr64((volatile LONG64 *)p, 0);
#endif
#else
    return __atomic_load_n(p, __ATOMIC_RELAXED);
#endif
}

static inline uint64_t k_load_u64_acq(const volatile uint64_t *p) {
#if defined(_MSC_VER) && !defined(__clang__)
#if defined(_M_ARM64)
    return (uint64_t)__ldar64((const volatile unsigned __int64 *)p);
#elif defined(_M_X64)
    return (uint64_t)ReadAcquire64((const volatile LONG64 *)p);
#else
    return (uint64_t)_InterlockedOr64((volatile LONG64 *)p, 0);
#endif
#else
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#endif
}

static inline void k_store_u64_rel(volatile uint64_t *p, uint64_t v) {
#if defined(_MSC_VER) && !defined(__clang__)
#if defined(_M_ARM64)
    __stlr64((volatile unsigned __int64 *)p, v);
#elif defined(_M_X64)
    WriteRelease64((volatile LONG64 *)p, (LONG64)v);
#else
    (void)_InterlockedExchange64((volatile LONG64 *)p, (LONG64)v);
#endif
#else
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
#endif
}

static inline void k_add_u64_rel(volatile uint64_t *p, uint64_t delta) {
    if (delta == 0u) {
        return;
    }
#if defined(_MSC_VER) && !defined(__clang__)
    (void)_InterlockedExchangeAdd64((volatile LONG64 *)p, (LONG64)delta);
#else
    (void)__atomic_fetch_add(p, delta, __ATOMIC_RELEASE);
#endif
}

// ============================================================================
// Sample sanitization and power-of-two helpers
// ============================================================================

// Defense(ieee754): replace NaN and +/-Inf with 0.0 and clamp finite values into [-1.0, 1.0] before output conversion. Cost: non-finite samples produce undefined integer conversions in k_f32_to_i16 or clip audio drivers.
static inline float k_sanitize_f32(float x) {
    uint32_t bits = 0;
    memcpy(&bits, &x, sizeof(bits));
    if ((bits & 0x7F800000u) == 0x7F800000u) {
        return 0.0f;
    }
    if (x > 1.0f) {
        return 1.0f;
    }
    if (x < -1.0f) {
        return -1.0f;
    }
    return x;
}

static inline int16_t k_f32_to_i16(float x) {
    float s = k_sanitize_f32(x);
    if (s >= 1.0f) {
        return 32767;
    }
    if (s <= -1.0f) {
        return -32768;
    }
    float scaled = s * 32767.0f;
    return (int16_t)(scaled >= 0.0f ? (scaled + 0.5f) : (scaled - 0.5f));
}

static uint32_t k_round_pow2_frames(uint32_t min_frames) {
    if (min_frames == 0u || min_frames > KOMETA_AUDIO_RING_MAX_FRAMES) {
        return 0u;
    }
    uint32_t cap = KOMETA_AUDIO_RING_MIN_FRAMES;
    while (cap < min_frames) {
        cap <<= 1;
    }
    return cap;
}

// ============================================================================
// Platform ABI definitions (loaded dynamically, zero SDK headers required)
// ============================================================================

#ifdef _WIN32

#define KOMETA_WIN_WAVE_MAPPER       ((UINT)-1)
#define KOMETA_WIN_WAVE_FORMAT_PCM   1u
#define KOMETA_WIN_WAVE_FORMAT_FLOAT 3u
#define KOMETA_WIN_WAVE_FORMAT_EXT   0xFFFEu
#define KOMETA_WIN_CALLBACK_EVENT    0x00050000u
#define KOMETA_WIN_WHDR_DONE         0x00000001u
#define KOMETA_WIN_WHDR_PREPARED     0x00000002u
#define KOMETA_WIN_NUM_BUFS          4u

#define KOMETA_WASAPI_CLSCTX_ALL             0x17u
#define KOMETA_WASAPI_ERENDER                0u
#define KOMETA_WASAPI_EMULTIMEDIA            1u
#define KOMETA_WASAPI_SHAREMODE_SHARED       0u
#define KOMETA_WASAPI_FLAG_EVENTCALLBACK     0x00040000u
#define KOMETA_WASAPI_FLAG_SRC_DEFAULT_QUAL  0x08000000u
#define KOMETA_WASAPI_FLAG_AUTOCONVERTPCM    0x80000000u
#define KOMETA_WASAPI_BUF_SILENT             0x2u
#define KOMETA_WASAPI_E_DEVICE_INVALIDATED   0x88890004u
#define KOMETA_WASAPI_RPC_E_CHANGED_MODE     0x80010106u
#define KOMETA_WASAPI_SEG_CAP                64u

enum {
    KOMETA_WIN_MODE_NONE   = 0,
    KOMETA_WIN_MODE_WASAPI = 1,
    KOMETA_WIN_MODE_WINMM  = 2
};

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} KometaGuid;

_Static_assert(sizeof(KometaGuid) == 16, "KometaGuid ABI must be 16 bytes");

#pragma pack(push, 1)
typedef struct {
    uint16_t wFormatTag;
    uint16_t nChannels;
    uint32_t nSamplesPerSec;
    uint32_t nAvgBytesPerSec;
    uint16_t nBlockAlign;
    uint16_t wBitsPerSample;
    uint16_t cbSize;
} KometaWaveFormatEx;

typedef struct {
    KometaWaveFormatEx Format;
    uint16_t           wValidBitsPerSample;
    uint32_t           dwChannelMask;
    KometaGuid         SubFormat;
} KometaWaveFormatExtensible;
#pragma pack(pop)

_Static_assert(sizeof(KometaWaveFormatEx) == 18, "WAVEFORMATEX ABI must be 18 bytes");
_Static_assert(sizeof(KometaWaveFormatExtensible) == 40, "WAVEFORMATEXTENSIBLE ABI must be 40 bytes");

typedef struct {
    HRESULT (WINAPI *QueryInterface)(void *This, const KometaGuid *riid, void **ppv);
    ULONG   (WINAPI *AddRef)(void *This);
    ULONG   (WINAPI *Release)(void *This);
} KometaUnknownVtbl;

typedef struct {
    KometaUnknownVtbl unk;
    HRESULT (WINAPI *EnumAudioEndpoints)(void *This, uint32_t dataFlow, uint32_t dwStateMask, void **ppDevices);
    HRESULT (WINAPI *GetDefaultAudioEndpoint)(void *This, uint32_t dataFlow, uint32_t role, void **ppEndpoint);
    HRESULT (WINAPI *GetDevice)(void *This, const wchar_t *pwstrId, void **ppDevice);
} KometaMMDeviceEnumeratorVtbl;

typedef struct {
    const KometaMMDeviceEnumeratorVtbl *lpVtbl;
} KometaMMDeviceEnumerator;

typedef struct {
    KometaUnknownVtbl unk;
    HRESULT (WINAPI *Activate)(void *This, const KometaGuid *iid, uint32_t dwClsCtx, void *pActivationParams, void **ppv);
    HRESULT (WINAPI *OpenPropertyStore)(void *This, uint32_t stgmAccess, void **ppProperties);
    HRESULT (WINAPI *GetId)(void *This, wchar_t **ppstrId);
} KometaMMDeviceVtbl;

typedef struct {
    const KometaMMDeviceVtbl *lpVtbl;
} KometaMMDevice;

typedef struct {
    KometaUnknownVtbl unk;
    HRESULT (WINAPI *GetDataFlow)(void *This, uint32_t *pDataFlow);
} KometaMMEndpointVtbl;

typedef struct {
    const KometaMMEndpointVtbl *lpVtbl;
} KometaMMEndpoint;

typedef struct {
    KometaUnknownVtbl unk;
    HRESULT (WINAPI *Initialize)(
        void                     *This,
        uint32_t                  ShareMode,
        uint32_t                  StreamFlags,
        int64_t                   hnsBufferDuration,
        int64_t                   hnsPeriodicity,
        const KometaWaveFormatEx *pFormat,
        const KometaGuid         *AudioSessionGuid
    );
    HRESULT (WINAPI *GetBufferSize)(void *This, uint32_t *pNumBufferFrames);
    HRESULT (WINAPI *GetStreamLatency)(void *This, int64_t *phnsLatency);
    HRESULT (WINAPI *GetCurrentPadding)(void *This, uint32_t *pNumPaddingFrames);
    HRESULT (WINAPI *IsFormatSupported)(
        void                     *This,
        uint32_t                  ShareMode,
        const KometaWaveFormatEx *pFormat,
        KometaWaveFormatEx      **ppClosestMatch
    );
    HRESULT (WINAPI *GetMixFormat)(void *This, KometaWaveFormatEx **ppDeviceFormat);
    HRESULT (WINAPI *GetDevicePeriod)(void *This, int64_t *phnsDefaultDevicePeriod, int64_t *phnsMinimumDevicePeriod);
    HRESULT (WINAPI *Start)(void *This);
    HRESULT (WINAPI *Stop)(void *This);
    HRESULT (WINAPI *Reset)(void *This);
    HRESULT (WINAPI *SetEventHandle)(void *This, HANDLE eventHandle);
    HRESULT (WINAPI *GetService)(void *This, const KometaGuid *riid, void **ppv);
} KometaAudioClientVtbl;

typedef struct {
    const KometaAudioClientVtbl *lpVtbl;
} KometaAudioClient;

typedef struct {
    KometaUnknownVtbl unk;
    HRESULT (WINAPI *GetBuffer)(void *This, uint32_t NumFramesRequested, uint8_t **ppData);
    HRESULT (WINAPI *ReleaseBuffer)(void *This, uint32_t NumFramesWritten, uint32_t dwFlags);
} KometaAudioRenderClientVtbl;

typedef struct {
    const KometaAudioRenderClientVtbl *lpVtbl;
} KometaAudioRenderClient;

typedef struct {
    uint32_t frames;
    uint8_t  is_audio;
} KometaWasapiSeg;

typedef struct KometaWaveHdr {
    char                 *lpData;
    uint32_t              dwBufferLength;
    uint32_t              dwBytesRecorded;
    uintptr_t             dwUser;
    uint32_t              dwFlags;
    uint32_t              dwLoops;
    struct KometaWaveHdr *lpNext;
    uintptr_t             reserved;
} KometaWaveHdr;

#if defined(_WIN64)
_Static_assert(sizeof(KometaWaveHdr) == 48, "WAVEHDR x64 ABI must be 48 bytes");
#else
_Static_assert(sizeof(KometaWaveHdr) == 32, "WAVEHDR x86 ABI must be 32 bytes");
#endif

typedef struct {
    HMODULE lib;
    UINT (WINAPI *waveOutGetNumDevs)(void);
    UINT (WINAPI *waveOutOpen)(
        void                    **phwo,
        UINT                      uDeviceID,
        const KometaWaveFormatEx *pwfx,
        uintptr_t                 dwCallback,
        uintptr_t                 dwInstance,
        uint32_t                  fdwOpen
    );
    UINT (WINAPI *waveOutClose)(void *hwo);
    UINT (WINAPI *waveOutPrepareHeader)(void *hwo, KometaWaveHdr *pwh, UINT cbwh);
    UINT (WINAPI *waveOutUnprepareHeader)(void *hwo, KometaWaveHdr *pwh, UINT cbwh);
    UINT (WINAPI *waveOutWrite)(void *hwo, KometaWaveHdr *pwh, UINT cbwh);
    UINT (WINAPI *waveOutPause)(void *hwo);
    UINT (WINAPI *waveOutRestart)(void *hwo);
    UINT (WINAPI *waveOutReset)(void *hwo);
} KometaWinmmApi;

typedef struct {
    HMODULE ole32_lib;
    HRESULT (WINAPI *CoInitializeEx)(void *pvReserved, DWORD dwCoInit);
    void    (WINAPI *CoUninitialize)(void);
    HRESULT (WINAPI *CoCreateInstance)(
        const KometaGuid *rclsid,
        void             *pUnkOuter,
        DWORD             dwClsContext,
        const KometaGuid *riid,
        void            **ppv
    );
    void    (WINAPI *CoTaskMemFree)(void *pv);

    HMODULE avrt_lib;
    HANDLE  (WINAPI *AvSetMmThreadCharacteristicsW)(LPCWSTR TaskName, DWORD *TaskIndex);
    BOOL    (WINAPI *AvRevertMmThreadCharacteristics)(HANDLE AvrtHandle);
} KometaWasapiApi;

typedef struct {
    int             mode;
    HANDLE          wake_event;
    HANDLE          flush_done_event;
    HANDLE          thread;

    // WASAPI event-driven shared-mode state
    KometaWasapiApi wasapi_api;
    HANDLE          wasapi_event;
    HANDLE          init_done_event;
    volatile uint32_t init_ok;
    uint32_t        wasapi_buf_frames;
    uint32_t        wasapi_period_frames;
    int             had_audio;
    uint64_t        submitted_total;
    uint64_t        accounted_total;
    uint64_t        seg_overflow_audio;
    uint32_t        seg_head;
    uint32_t        seg_count;
    KometaWasapiSeg segs[KOMETA_WASAPI_SEG_CAP];

    // WinMM waveOut fallback state
    KometaWinmmApi  api;
    void           *hwo;
    HANDLE          done_event;
    int             is_float;
    uint32_t        chunk_frames;
    KometaWaveHdr   hdrs[KOMETA_WIN_NUM_BUFS];
    uint8_t        *bufs[KOMETA_WIN_NUM_BUFS];
    uint32_t        buf_frames_sent[KOMETA_WIN_NUM_BUFS];
    int             in_flight[KOMETA_WIN_NUM_BUFS];
} KometaWinAudio;

#elif defined(__APPLE__)

#define KOMETA_MAC_AUDIO_FMT_LPCM    0x6C70636Du
#define KOMETA_MAC_AUDIO_FLAG_FLOAT  1u
#define KOMETA_MAC_AUDIO_FLAG_PACKED 8u
#define KOMETA_MAC_NUM_BUFS          4u

typedef struct {
    double   mSampleRate;
    uint32_t mFormatID;
    uint32_t mFormatFlags;
    uint32_t mBytesPerPacket;
    uint32_t mFramesPerPacket;
    uint32_t mBytesPerFrame;
    uint32_t mChannelsPerFrame;
    uint32_t mBitsPerChannel;
    uint32_t mReserved;
} KometaAudioStreamBasicDesc;

_Static_assert(sizeof(KometaAudioStreamBasicDesc) == 40, "AudioStreamBasicDescription must be 40 bytes");

typedef struct {
    uint32_t    mAudioDataBytesCapacity;
    void       *mAudioData;
    uint32_t    mAudioDataByteSize;
    void       *mUserData;
    uint32_t    mPacketDescriptionCapacity;
    void       *mPacketDescriptions;
    uint32_t    mPacketDescriptionCount;
} KometaAudioQueueBuffer;

typedef void (*KometaAqOutputCb)(
    void                   *inUserData,
    void                   *inAQ,
    KometaAudioQueueBuffer *inBuffer
);

typedef struct {
    void              *lib;
    void              *queue;
    uint32_t           chunk_frames;
    volatile uint32_t  flushing;
    KometaAudioQueueBuffer *bufs[KOMETA_MAC_NUM_BUFS];
    int32_t (*AudioQueueNewOutput)(
        const KometaAudioStreamBasicDesc *inFormat,
        KometaAqOutputCb                  inCallbackProc,
        void                             *inUserData,
        void                             *inCallbackRunLoop,
        void                             *inCallbackRunLoopMode,
        uint32_t                          inFlags,
        void                            **outAQ
    );
    int32_t (*AudioQueueDispose)(void *inAQ, uint8_t inImmediate);
    int32_t (*AudioQueueAllocateBuffer)(void *inAQ, uint32_t inBufferByteSize, KometaAudioQueueBuffer **outBuffer);
    int32_t (*AudioQueueFreeBuffer)(void *inAQ, KometaAudioQueueBuffer *inBuffer);
    int32_t (*AudioQueueEnqueueBuffer)(
        void                   *inAQ,
        KometaAudioQueueBuffer *inBuffer,
        uint32_t                inNumPacketDescs,
        const void             *inPacketDescs
    );
    int32_t (*AudioQueueStart)(void *inAQ, const void *inStartTime);
    int32_t (*AudioQueuePause)(void *inAQ);
    int32_t (*AudioQueueStop)(void *inAQ, uint8_t inImmediate);
} KometaMacAudio;

#else

// PulseAudio Simple ABI
enum {
    KOMETA_PA_STREAM_PLAYBACK  = 1,
    KOMETA_PA_SAMPLE_FLOAT32LE = 5
};

typedef struct {
    int32_t  format;
    uint32_t rate;
    uint8_t  channels;
} KometaPaSampleSpec;

typedef struct {
    uint32_t maxlength;
    uint32_t tlength;
    uint32_t prebuf;
    uint32_t minreq;
    uint32_t fragsize;
} KometaPaBufferAttr;

// ALSA PCM ABI
enum {
    KOMETA_SND_PCM_STREAM_PLAYBACK        = 0,
    KOMETA_SND_PCM_FORMAT_S16_LE          = 2,
    KOMETA_SND_PCM_FORMAT_FLOAT_LE        = 14,
    KOMETA_SND_PCM_ACCESS_RW_INTERLEAVED  = 3
};

enum {
    KOMETA_LINUX_NONE  = 0,
    KOMETA_LINUX_PULSE = 1,
    KOMETA_LINUX_ALSA  = 2
};

typedef struct {
    int             backend;
    void           *lib;
    pthread_t       thread;
    int             thread_started;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    pthread_cond_t  flush_cv;
    int             mu_init;
    int             cv_init;
    int             flush_cv_init;
    uint32_t        chunk_frames;
    void           *scratch;

    // PulseAudio Simple
    void *pa;
    void *(*pa_simple_new)(
        const char               *server,
        const char               *name,
        int32_t                   dir,
        const char               *dev,
        const char               *stream_name,
        const KometaPaSampleSpec *ss,
        const void               *map,
        const KometaPaBufferAttr *attr,
        int                      *error
    );
    void (*pa_simple_free)(void *s);
    int  (*pa_simple_write)(void *s, const void *data, size_t bytes, int *error);
    int  (*pa_simple_flush)(void *s, int *error);

    // ALSA
    void *alsa;
    int   alsa_is_float;
    int  (*snd_pcm_open)(void **pcmp, const char *name, int stream, int mode);
    int  (*snd_pcm_close)(void *pcm);
    int  (*snd_pcm_set_params)(
        void         *pcm,
        int           format,
        int           access,
        unsigned int  channels,
        unsigned int  rate,
        int           soft_resample,
        unsigned int  latency
    );
    long (*snd_pcm_writei)(void *pcm, const void *buffer, unsigned long size);
    int  (*snd_pcm_prepare)(void *pcm);
    int  (*snd_pcm_drop)(void *pcm);
    int  (*snd_pcm_pause)(void *pcm, int enable);
    int  (*snd_pcm_resume)(void *pcm);
} KometaLinuxAudio;

#endif

// ============================================================================
// Sink slot table & lock-free C11 SPSC ring buffer
// ============================================================================

typedef struct {
    int      active;
    uint32_t generation;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t capacity_frames;
    uint32_t mask;
    float   *samples;

    KOMETA_ALIGN_CACHE volatile uint64_t write_cursor;
    uint8_t pad_w[KOMETA_AUDIO_CACHE_LINE - sizeof(uint64_t)];

    KOMETA_ALIGN_CACHE volatile uint64_t read_cursor;
    volatile uint64_t                    completed_frames;
    uint8_t pad_r[KOMETA_AUDIO_CACHE_LINE - 2u * sizeof(uint64_t)];

    volatile uint64_t overflow_frames;
    volatile uint64_t underrun_frames;
    volatile uint64_t discarded_frames;
    volatile uint32_t paused;
    volatile uint32_t stop_flag;
    volatile uint32_t flush_req;
    volatile uint32_t flush_ack;

    char     requested_device_id[KOMETA_AUDIO_DEVICE_ID_CAP + 1u];
    uint8_t  requested_device_id_len;
    uint8_t  resolved_device_id[KOMETA_AUDIO_DEVICE_ID_CAP];
    uint8_t  resolved_device_id_len;
    uint8_t  fallback_used;

#ifdef _WIN32
    KometaWinAudio win;
#elif defined(__APPLE__)
    KometaMacAudio mac;
#else
    KometaLinuxAudio lin;
#endif
} KometaAudioSlot;

// Defense(lifetime): pair slot index with a non-zero generation counter inside g_slots under g_table_mu so closed handles fail lookup after slot reuse. Cost: stale Goose handles operate on a newly opened stream and corrupt audio state.
static KometaAudioSlot g_slots[KOMETA_AUDIO_MAX_SLOTS];
static uint32_t        g_slot_gen[KOMETA_AUDIO_MAX_SLOTS];

#ifdef _WIN32
static INIT_ONCE        g_mu_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_table_mu;

static BOOL CALLBACK k_init_table_mu(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&g_table_mu);
    return TRUE;
}

static void k_lock_table(void) {
    InitOnceExecuteOnce(&g_mu_once, k_init_table_mu, NULL, NULL);
    EnterCriticalSection(&g_table_mu);
}

static void k_unlock_table(void) {
    LeaveCriticalSection(&g_table_mu);
}
#else
static pthread_mutex_t g_table_mu = PTHREAD_MUTEX_INITIALIZER;

static void k_lock_table(void) {
    pthread_mutex_lock(&g_table_mu);
}

static void k_unlock_table(void) {
    pthread_mutex_unlock(&g_table_mu);
}
#endif

static uint64_t k_make_handle(uint32_t idx, uint32_t gen) {
    return (((uint64_t)gen) << 32) | (uint64_t)(idx + 1u);
}

static KometaAudioSlot *k_lookup_slot_locked(uint64_t handle) {
    if (handle == 0u) {
        return NULL;
    }
    uint32_t low = (uint32_t)(handle & 0xFFFFFFFFu);
    uint32_t gen = (uint32_t)(handle >> 32);
    if (low == 0u || low > KOMETA_AUDIO_MAX_SLOTS || gen == 0u) {
        return NULL;
    }
    KometaAudioSlot *slot = &g_slots[low - 1u];
    if (!slot->active || slot->generation != gen) {
        return NULL;
    }
    return slot;
}

#if defined(_WIN32) || defined(__linux__)
static uint64_t k_ring_available_read(const KometaAudioSlot *slot) {
    uint64_t w = k_load_u64_acq(&slot->write_cursor);
    uint64_t r = k_load_u64_acq(&slot->read_cursor);
    if (w <= r) {
        return 0u;
    }
    uint64_t diff = w - r;
    return (diff > (uint64_t)slot->capacity_frames) ? (uint64_t)slot->capacity_frames : diff;
}
#endif

static uint32_t k_ring_pop_converted(
    KometaAudioSlot *slot,
    void            *dst,
    uint32_t         want_frames,
    int              as_float
) {
    if (!slot || !slot->samples || !dst || want_frames == 0u) {
        return 0u;
    }
    uint64_t r = k_load_u64_rel(&slot->read_cursor);
    uint64_t w = k_load_u64_acq(&slot->write_cursor);
    if (w <= r) {
        return 0u;
    }
    uint64_t avail = w - r;
    if (avail > (uint64_t)slot->capacity_frames) {
        avail = (uint64_t)slot->capacity_frames;
    }
    uint32_t take = (avail < (uint64_t)want_frames) ? (uint32_t)avail : want_frames;
    if (take == 0u) {
        return 0u;
    }

    uint32_t ch = slot->channels;
    uint32_t cap = slot->capacity_frames;
    uint32_t start_slot = (uint32_t)(r & (uint64_t)slot->mask);
    uint32_t first_frames = (take <= (cap - start_slot)) ? take : (cap - start_slot);
    uint32_t second_frames = take - first_frames;

    if (as_float) {
        float *out = (float *)dst;
        size_t n1 = (size_t)first_frames * (size_t)ch;
        size_t off1 = (size_t)start_slot * (size_t)ch;
        for (size_t i = 0; i < n1; i++) {
            out[i] = k_sanitize_f32(slot->samples[off1 + i]);
        }
        size_t n2 = (size_t)second_frames * (size_t)ch;
        for (size_t i = 0; i < n2; i++) {
            out[n1 + i] = k_sanitize_f32(slot->samples[i]);
        }
    } else {
        int16_t *out = (int16_t *)dst;
        size_t n1 = (size_t)first_frames * (size_t)ch;
        size_t off1 = (size_t)start_slot * (size_t)ch;
        for (size_t i = 0; i < n1; i++) {
            out[i] = k_f32_to_i16(slot->samples[off1 + i]);
        }
        size_t n2 = (size_t)second_frames * (size_t)ch;
        for (size_t i = 0; i < n2; i++) {
            out[n1 + i] = k_f32_to_i16(slot->samples[i]);
        }
    }

    k_store_u64_rel(&slot->read_cursor, r + (uint64_t)take);
    return take;
}

static uint32_t k_choose_chunk_frames(uint32_t cap_frames) {
    uint32_t chunk = cap_frames / 4u;
    if (chunk < 256u) {
        chunk = (cap_frames < 256u) ? cap_frames : 256u;
    }
    if (chunk > 2048u) {
        chunk = 2048u;
    }
    if (chunk == 0u) {
        chunk = 1u;
    }
    return chunk;
}

static int k_ascii_eq_nocase(const char *a, size_t alen, const char *b, size_t blen) {
    if (alen != blen) {
        return 0;
    }
    for (size_t i = 0; i < alen; i++) {
        uint8_t ca = (uint8_t)a[i];
        uint8_t cb = (uint8_t)b[i];
        if (ca >= (uint8_t)'A' && ca <= (uint8_t)'Z') {
            ca = (uint8_t)(ca + 32u);
        }
        if (cb >= (uint8_t)'A' && cb <= (uint8_t)'Z') {
            cb = (uint8_t)(cb + 32u);
        }
        if (ca != cb) {
            return 0;
        }
    }
    return 1;
}

static int k_load_sym(void *lib, void *fn_ptr_out, const char *name) {
#ifdef _WIN32
    FARPROC raw = GetProcAddress((HMODULE)lib, name);
    if (!raw) {
        return 0;
    }
    _Static_assert(sizeof(FARPROC) == sizeof(void *), "FARPROC size mismatch");
    memcpy(fn_ptr_out, &raw, sizeof(raw));
    return 1;
#else
    void *raw = dlsym(lib, name);
    if (!raw) {
        return 0;
    }
    memcpy(fn_ptr_out, &raw, sizeof(raw));
    return 1;
#endif
}

// ============================================================================
// Windows dynamic WASAPI (ole32.dll + avrt.dll) -> winmm.dll waveOut backend
// ============================================================================

#ifdef _WIN32

static const KometaGuid KOMETA_CLSID_MMDEVICE_ENUMERATOR = {
    0xbcde0395u, 0xe52fu, 0x467cu, { 0x8eu, 0x3du, 0xc4u, 0x57u, 0x92u, 0x91u, 0x69u, 0x2eu }
};
static const KometaGuid KOMETA_IID_IMMDEVICE_ENUMERATOR = {
    0xa95664d2u, 0x9614u, 0x4f35u, { 0xa7u, 0x46u, 0xdeu, 0x8du, 0xb6u, 0x36u, 0x17u, 0xe6u }
};
static const KometaGuid KOMETA_IID_IMMENDPOINT = {
    0x1be09788u, 0x6894u, 0x4089u, { 0x85u, 0x86u, 0x9au, 0x2au, 0x6cu, 0x26u, 0x5au, 0xc5u }
};
static const KometaGuid KOMETA_IID_IAUDIO_CLIENT = {
    0x1cb9ad4cu, 0xdbfau, 0x4c32u, { 0xb1u, 0x78u, 0xc2u, 0xf5u, 0x68u, 0xa7u, 0x03u, 0xb2u }
};
static const KometaGuid KOMETA_IID_IAUDIO_RENDER_CLIENT = {
    0xf294acfcu, 0x3146u, 0x4483u, { 0xa7u, 0xbfu, 0xadu, 0xdcu, 0xa7u, 0xc2u, 0x60u, 0xe2u }
};
static const KometaGuid KOMETA_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = {
    0x00000003u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xaau, 0x00u, 0x38u, 0x9bu, 0x71u }
};

static uint32_t k_wasapi_channel_mask(uint32_t ch) {
    switch (ch) {
    case 1u: return 0x4u;
    case 2u: return 0x3u;
    case 3u: return 0x7u;
    case 4u: return 0x33u;
    case 5u: return 0x37u;
    case 6u: return 0x3Fu;
    case 7u: return 0x13Fu;
    case 8u: return 0x63Fu;
    default: return 0u;
    }
}

static int k_wasapi_load_api(KometaWasapiApi *api) {
    memset(api, 0, sizeof(*api));
    HMODULE ole = LoadLibraryW(L"ole32.dll");
    if (!ole) {
        return 0;
    }
    api->ole32_lib = ole;
    if (!k_load_sym(ole, &api->CoInitializeEx, "CoInitializeEx") ||
        !k_load_sym(ole, &api->CoUninitialize, "CoUninitialize") ||
        !k_load_sym(ole, &api->CoCreateInstance, "CoCreateInstance") ||
        !k_load_sym(ole, &api->CoTaskMemFree, "CoTaskMemFree")) {
        FreeLibrary(ole);
        memset(api, 0, sizeof(*api));
        return 0;
    }
    HMODULE avrt = LoadLibraryW(L"avrt.dll");
    if (avrt) {
        if (k_load_sym(avrt, &api->AvSetMmThreadCharacteristicsW, "AvSetMmThreadCharacteristicsW") &&
            k_load_sym(avrt, &api->AvRevertMmThreadCharacteristics, "AvRevertMmThreadCharacteristics")) {
            api->avrt_lib = avrt;
        } else {
            api->AvSetMmThreadCharacteristicsW = NULL;
            api->AvRevertMmThreadCharacteristics = NULL;
            FreeLibrary(avrt);
        }
    }
    return 1;
}

static void k_wasapi_seg_push(KometaWinAudio *win, uint32_t frames, uint8_t is_audio) {
    if (frames == 0u) {
        return;
    }
    if (win->seg_count > 0u) {
        uint32_t last = (win->seg_head + win->seg_count - 1u) % KOMETA_WASAPI_SEG_CAP;
        if (win->segs[last].is_audio == is_audio) {
            win->segs[last].frames += frames;
            return;
        }
    }
    if (win->seg_count == KOMETA_WASAPI_SEG_CAP) {
        if (win->segs[win->seg_head].is_audio) {
            win->seg_overflow_audio += (uint64_t)win->segs[win->seg_head].frames;
        }
        win->seg_head = (win->seg_head + 1u) % KOMETA_WASAPI_SEG_CAP;
        win->seg_count--;
    }
    uint32_t idx = (win->seg_head + win->seg_count) % KOMETA_WASAPI_SEG_CAP;
    win->segs[idx].frames = frames;
    win->segs[idx].is_audio = is_audio;
    win->seg_count++;
}

static void k_wasapi_account_played(KometaAudioSlot *slot, uint32_t padding) {
    KometaWinAudio *win = &slot->win;
    if (win->submitted_total < (uint64_t)padding) {
        return;
    }
    uint64_t hw_played = win->submitted_total - (uint64_t)padding;
    if (hw_played <= win->accounted_total) {
        return;
    }
    uint64_t delta = hw_played - win->accounted_total;
    win->accounted_total = hw_played;

    uint64_t audio_done = win->seg_overflow_audio;
    win->seg_overflow_audio = 0u;
    while (delta > 0u && win->seg_count > 0u) {
        KometaWasapiSeg *seg = &win->segs[win->seg_head];
        uint32_t take = (delta < (uint64_t)seg->frames) ? (uint32_t)delta : seg->frames;
        if (seg->is_audio) {
            audio_done += (uint64_t)take;
        }
        seg->frames -= take;
        delta -= (uint64_t)take;
        if (seg->frames == 0u) {
            win->seg_head = (win->seg_head + 1u) % KOMETA_WASAPI_SEG_CAP;
            win->seg_count--;
        }
    }
    if (audio_done > 0u) {
        k_add_u64_rel(&slot->completed_frames, audio_done);
    }
}

static void k_wasapi_reset_fifo(KometaWinAudio *win) {
    win->had_audio = 0;
    win->submitted_total = 0u;
    win->accounted_total = 0u;
    win->seg_overflow_audio = 0u;
    win->seg_head = 0u;
    win->seg_count = 0u;
}

static HRESULT k_wasapi_try_init_client(
    KometaAudioClient *client,
    const KometaAudioSlot *slot,
    int64_t hns_dur
) {
    KometaWaveFormatExtensible wfxe;
    memset(&wfxe, 0, sizeof(wfxe));
    wfxe.Format.wFormatTag = (uint16_t)KOMETA_WIN_WAVE_FORMAT_EXT;
    wfxe.Format.nChannels = (uint16_t)slot->channels;
    wfxe.Format.nSamplesPerSec = slot->sample_rate;
    wfxe.Format.wBitsPerSample = 32u;
    wfxe.Format.nBlockAlign = (uint16_t)(slot->channels * 4u);
    wfxe.Format.nAvgBytesPerSec = slot->sample_rate * (uint32_t)wfxe.Format.nBlockAlign;
    wfxe.Format.cbSize = 22u;
    wfxe.wValidBitsPerSample = 32u;
    wfxe.dwChannelMask = k_wasapi_channel_mask(slot->channels);
    wfxe.SubFormat = KOMETA_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

    uint32_t conv_flags = KOMETA_WASAPI_FLAG_EVENTCALLBACK |
                          KOMETA_WASAPI_FLAG_AUTOCONVERTPCM |
                          KOMETA_WASAPI_FLAG_SRC_DEFAULT_QUAL;
    HRESULT hr = client->lpVtbl->Initialize(
        client, KOMETA_WASAPI_SHAREMODE_SHARED, conv_flags,
        hns_dur, 0, &wfxe.Format, NULL
    );
    if (hr >= 0) {
        return hr;
    }

    KometaWaveFormatEx wfx;
    memset(&wfx, 0, sizeof(wfx));
    wfx.wFormatTag = (uint16_t)KOMETA_WIN_WAVE_FORMAT_FLOAT;
    wfx.nChannels = (uint16_t)slot->channels;
    wfx.nSamplesPerSec = slot->sample_rate;
    wfx.wBitsPerSample = 32u;
    wfx.nBlockAlign = (uint16_t)(slot->channels * 4u);
    wfx.nAvgBytesPerSec = slot->sample_rate * (uint32_t)wfx.nBlockAlign;
    wfx.cbSize = 0u;
    hr = client->lpVtbl->Initialize(
        client, KOMETA_WASAPI_SHAREMODE_SHARED, conv_flags,
        hns_dur, 0, &wfx, NULL
    );
    if (hr >= 0) {
        return hr;
    }

    return client->lpVtbl->Initialize(
        client, KOMETA_WASAPI_SHAREMODE_SHARED, KOMETA_WASAPI_FLAG_EVENTCALLBACK,
        hns_dur, 0, &wfxe.Format, NULL
    );
}

static uint8_t k_utf8_copy_from_wstr(const wchar_t *wstr, uint8_t *dst, uint8_t max_bytes) {
    if (!wstr || !dst || max_bytes == 0u) {
        return 0u;
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, NULL, 0, NULL, NULL);
    if (need <= 1) {
        return 0u;
    }
    char stack_buf[512];
    char *tmp = stack_buf;
    if ((size_t)need > sizeof(stack_buf)) {
        tmp = (char *)malloc((size_t)need);
        if (!tmp) {
            return 0u;
        }
    }
    int written = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, tmp, need, NULL, NULL);
    uint8_t out_len = 0u;
    if (written > 1) {
        size_t cut = (size_t)(written - 1);
        if (cut > (size_t)max_bytes) {
            cut = (size_t)max_bytes;
            while (cut > 0u && (((uint8_t)tmp[cut]) & 0xC0u) == 0x80u) {
                cut--;
            }
        }
        if (cut > 0u) {
            memcpy(dst, tmp, cut);
        }
        out_len = (uint8_t)cut;
    }
    if (tmp != stack_buf) {
        free(tmp);
    }
    return out_len;
}

static int k_wasapi_open_render_device(
    KometaAudioSlot  *slot,
    KometaMMDevice   *device,
    void            **out_client,
    void            **out_render
) {
    *out_client = NULL;
    *out_render = NULL;
    void *client_raw = NULL;
    void *render_raw = NULL;

    HRESULT hr = device->lpVtbl->Activate(
        device, &KOMETA_IID_IAUDIO_CLIENT, KOMETA_WASAPI_CLSCTX_ALL, NULL, &client_raw
    );
    if (hr < 0 || !client_raw) {
        return 0;
    }
    KometaAudioClient *client = (KometaAudioClient *)client_raw;

    int64_t def_period = 0;
    int64_t min_period = 0;
    if (client->lpVtbl->GetDevicePeriod(client, &def_period, &min_period) < 0 || def_period <= 0) {
        def_period = 100000;
    }
    uint32_t p_fr = (uint32_t)(((uint64_t)slot->sample_rate * (uint64_t)def_period + 5000000ULL) / 10000000ULL);
    if (p_fr < 64u) {
        p_fr = 64u;
    }
    slot->win.wasapi_period_frames = p_fr;

    // Request an 8-period (~80ms) shared buffer so OS scheduling spikes do not starve the endpoint,
    // falling back cleanly to 4 periods then 1 period if the driver rejects larger buffers.
    hr = k_wasapi_try_init_client(client, slot, def_period * 8);
    if (hr < 0) {
        hr = k_wasapi_try_init_client(client, slot, def_period * 4);
    }
    if (hr < 0) {
        hr = k_wasapi_try_init_client(client, slot, def_period);
    }
    if (hr < 0) {
        client->lpVtbl->unk.Release(client_raw);
        return 0;
    }

    uint32_t buf_frames = 0u;
    if (client->lpVtbl->GetBufferSize(client, &buf_frames) < 0 || buf_frames == 0u) {
        client->lpVtbl->unk.Release(client_raw);
        return 0;
    }
    slot->win.wasapi_buf_frames = buf_frames;

    if (client->lpVtbl->SetEventHandle(client, slot->win.wasapi_event) < 0) {
        client->lpVtbl->unk.Release(client_raw);
        return 0;
    }

    hr = client->lpVtbl->GetService(client, &KOMETA_IID_IAUDIO_RENDER_CLIENT, &render_raw);
    if (hr < 0 || !render_raw) {
        client->lpVtbl->unk.Release(client_raw);
        return 0;
    }

    *out_client = client_raw;
    *out_render = render_raw;
    return 1;
}

static DWORD WINAPI k_wasapi_feed_thread(LPVOID param) {
    KometaAudioSlot *slot = (KometaAudioSlot *)param;
    KometaWinAudio *win = &slot->win;

    void *dev_enum_raw = NULL;
    void *device_raw = NULL;
    void *client_raw = NULL;
    void *render_raw = NULL;
    HANDLE avrt_handle = NULL;
    int did_coinit = 0;

    HRESULT hr = win->wasapi_api.CoInitializeEx(NULL, 0u);
    if (hr == 0 || hr == 1) {
        did_coinit = 1;
    } else if ((uint32_t)hr != KOMETA_WASAPI_RPC_E_CHANGED_MODE) {
        goto init_fail;
    }

    hr = win->wasapi_api.CoCreateInstance(
        &KOMETA_CLSID_MMDEVICE_ENUMERATOR,
        NULL,
        KOMETA_WASAPI_CLSCTX_ALL,
        &KOMETA_IID_IMMDEVICE_ENUMERATOR,
        &dev_enum_raw
    );
    if (hr < 0 || !dev_enum_raw) {
        goto init_fail;
    }
    KometaMMDeviceEnumerator *dev_enum = (KometaMMDeviceEnumerator *)dev_enum_raw;

    int opened_requested = 0;
    if (slot->requested_device_id_len > 0u) {
        wchar_t id_w[256];
        int wlen = MultiByteToWideChar(
            CP_UTF8, 0x00000008u, slot->requested_device_id, -1, id_w, 256
        );
        if (wlen > 1) {
            hr = dev_enum->lpVtbl->GetDevice(dev_enum, id_w, &device_raw);
            if (hr >= 0 && device_raw) {
                KometaMMDevice *req_dev = (KometaMMDevice *)device_raw;
                int is_render = 1;
                void *ep_raw = NULL;
                if (req_dev->lpVtbl->unk.QueryInterface(device_raw, &KOMETA_IID_IMMENDPOINT, &ep_raw) >= 0 &&
                    ep_raw) {
                    uint32_t df = 0u;
                    if (((KometaMMEndpoint *)ep_raw)->lpVtbl->GetDataFlow(ep_raw, &df) >= 0 &&
                        df != KOMETA_WASAPI_ERENDER) {
                        is_render = 0;
                    }
                    ((KometaMMEndpoint *)ep_raw)->lpVtbl->unk.Release(ep_raw);
                }
                if (is_render && k_wasapi_open_render_device(slot, req_dev, &client_raw, &render_raw)) {
                    opened_requested = 1;
                } else {
                    req_dev->lpVtbl->unk.Release(device_raw);
                    device_raw = NULL;
                }
            }
        }
        if (!opened_requested) {
            slot->fallback_used = 1u;
        }
    }

    if (!opened_requested) {
        hr = dev_enum->lpVtbl->GetDefaultAudioEndpoint(
            dev_enum, KOMETA_WASAPI_ERENDER, KOMETA_WASAPI_EMULTIMEDIA, &device_raw
        );
        if (hr < 0 || !device_raw) {
            goto init_fail;
        }
        if (!k_wasapi_open_render_device(slot, (KometaMMDevice *)device_raw, &client_raw, &render_raw)) {
            goto init_fail;
        }
    }

    KometaMMDevice *device = (KometaMMDevice *)device_raw;
    KometaAudioClient *client = (KometaAudioClient *)client_raw;
    KometaAudioRenderClient *render = (KometaAudioRenderClient *)render_raw;
    uint32_t buf_frames = win->wasapi_buf_frames;

    wchar_t *resolved_w = NULL;
    if (device->lpVtbl->GetId(device, &resolved_w) >= 0 && resolved_w) {
        memset(slot->resolved_device_id, 0, sizeof(slot->resolved_device_id));
        slot->resolved_device_id_len = k_utf8_copy_from_wstr(
            resolved_w, slot->resolved_device_id, (uint8_t)KOMETA_AUDIO_DEVICE_ID_CAP
        );
        win->wasapi_api.CoTaskMemFree(resolved_w);
    }

    uint8_t *prime_buf = NULL;
    if (render->lpVtbl->GetBuffer(render, buf_frames, &prime_buf) < 0 || !prime_buf) {
        goto init_fail;
    }
    if (render->lpVtbl->ReleaseBuffer(render, buf_frames, KOMETA_WASAPI_BUF_SILENT) < 0) {
        goto init_fail;
    }
    k_wasapi_reset_fifo(win);
    k_wasapi_seg_push(win, buf_frames, 0u);
    win->submitted_total = (uint64_t)buf_frames;

    if (client->lpVtbl->Start(client) < 0) {
        goto init_fail;
    }

    if (win->wasapi_api.AvSetMmThreadCharacteristicsW) {
        DWORD task_idx = 0u;
        avrt_handle = win->wasapi_api.AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);
    }
    if (!avrt_handle) {
        (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }

    k_store_u32_rel(&win->init_ok, 1u);
    SetEvent(win->init_done_event);

    HANDLE handles[2] = { win->wasapi_event, win->wake_event };
    int started = 1;
    int device_lost = 0;

    while (k_load_u32_acq(&slot->stop_flag) == 0u) {
        uint32_t req = k_load_u32_acq(&slot->flush_req);
        if (req != k_load_u32_acq(&slot->flush_ack)) {
            if (started && !device_lost) {
                uint32_t pad = 0u;
                if (client->lpVtbl->GetCurrentPadding(client, &pad) >= 0) {
                    k_wasapi_account_played(slot, pad);
                }
                (void)client->lpVtbl->Stop(client);
                started = 0;
            }
            if (!device_lost) {
                (void)client->lpVtbl->Reset(client);
            }
            k_wasapi_reset_fifo(win);
            uint64_t w = k_load_u64_acq(&slot->write_cursor);
            k_store_u64_rel(&slot->read_cursor, w);
            uint64_t c = k_load_u64_acq(&slot->completed_frames);
            k_store_u64_rel(&slot->discarded_frames, (w >= c) ? (w - c) : 0u);
            k_store_u32_rel(&slot->flush_ack, req);
            if (win->flush_done_event) {
                SetEvent(win->flush_done_event);
            }
            if (!device_lost && k_load_u32_acq(&slot->paused) == 0u) {
                if (client->lpVtbl->Start(client) >= 0) {
                    started = 1;
                }
            }
            continue;
        }

        if (k_load_u32_acq(&slot->paused) != 0u) {
            if (started && !device_lost) {
                (void)client->lpVtbl->Stop(client);
                started = 0;
            }
            WaitForSingleObject(win->wake_event, 50u);
            continue;
        }

        if (device_lost) {
            WaitForSingleObject(win->wake_event, 50u);
            continue;
        }

        if (!started) {
            if (client->lpVtbl->Start(client) < 0) {
                device_lost = 1;
                continue;
            }
            started = 1;
        }

        uint32_t padding = 0u;
        hr = client->lpVtbl->GetCurrentPadding(client, &padding);
        if (hr < 0) {
            // Quirk(WASAPI): GetCurrentPadding and GetBuffer return 0x88890004 (AUDCLNT_E_DEVICE_INVALIDATED) after unplug or default-endpoint change; latch device_lost and zero-fill partial pops instead of spinning on dead COM calls. Cost: unplugged devices stall the render thread or replay stale tail samples in a loop.
            if ((uint32_t)hr == KOMETA_WASAPI_E_DEVICE_INVALIDATED) {
                device_lost = 1;
            }
            WaitForSingleObject(win->wake_event, 20u);
            continue;
        }

        k_wasapi_account_played(slot, padding);
        uint32_t frames_free = (buf_frames > padding) ? (buf_frames - padding) : 0u;
        if (frames_free > 0u) {
            uint64_t avail = k_ring_available_read(slot);
            if (avail > 0u) {
                uint32_t take = (avail < (uint64_t)frames_free) ? (uint32_t)avail : frames_free;
                uint8_t *p_data = NULL;
                hr = render->lpVtbl->GetBuffer(render, take, &p_data);
                if (hr < 0 || !p_data) {
                    if ((uint32_t)hr == KOMETA_WASAPI_E_DEVICE_INVALIDATED) {
                        device_lost = 1;
                    }
                    WaitForSingleObject(win->wake_event, 20u);
                    continue;
                }
                uint32_t got = k_ring_pop_converted(slot, p_data, take, 1);
                if (got < take) {
                    size_t off = (size_t)got * (size_t)slot->channels * sizeof(float);
                    size_t zbytes = (size_t)(take - got) * (size_t)slot->channels * sizeof(float);
                    memset(p_data + off, 0, zbytes);
                }
                hr = render->lpVtbl->ReleaseBuffer(render, take, 0u);
                if (hr >= 0) {
                    if (got > 0u) {
                        k_wasapi_seg_push(win, got, 1u);
                        win->had_audio = 1;
                    }
                    if (got < take) {
                        k_wasapi_seg_push(win, take - got, 0u);
                    }
                    win->submitted_total += (uint64_t)take;
                }
            } else {
                uint32_t period_fr = (win->wasapi_period_frames > 0u) ? win->wasapi_period_frames : 480u;
                uint32_t low_water = (buf_frames > period_fr * 2u) ? period_fr : buf_frames;
                if (padding <= low_water) {
                    uint32_t sil_req = (frames_free < period_fr) ? frames_free : period_fr;
                    if (sil_req == 0u) {
                        sil_req = frames_free;
                    }
                    uint8_t *p_data = NULL;
                    hr = render->lpVtbl->GetBuffer(render, sil_req, &p_data);
                    if (hr < 0 || !p_data) {
                        if ((uint32_t)hr == KOMETA_WASAPI_E_DEVICE_INVALIDATED) {
                            device_lost = 1;
                        }
                        WaitForSingleObject(win->wake_event, 20u);
                        continue;
                    }
                    hr = render->lpVtbl->ReleaseBuffer(render, sil_req, KOMETA_WASAPI_BUF_SILENT);
                    if (hr >= 0) {
                        k_wasapi_seg_push(win, sil_req, 0u);
                        win->submitted_total += (uint64_t)sil_req;
                        if (win->had_audio && k_load_u32_acq(&slot->paused) == 0u) {
                            k_add_u64_rel(&slot->underrun_frames, (uint64_t)sil_req);
                        }
                    }
                }
            }
        }

        if (k_load_u32_acq(&slot->stop_flag) != 0u) {
            break;
        }
        WaitForMultipleObjects(2u, handles, FALSE, 50u);
    }

    if (started && !device_lost) {
        (void)client->lpVtbl->Stop(client);
    }
    if (avrt_handle && win->wasapi_api.AvRevertMmThreadCharacteristics) {
        win->wasapi_api.AvRevertMmThreadCharacteristics(avrt_handle);
    }
    if (render_raw) {
        ((KometaAudioRenderClient *)render_raw)->lpVtbl->unk.Release(render_raw);
    }
    if (client_raw) {
        ((KometaAudioClient *)client_raw)->lpVtbl->unk.Release(client_raw);
    }
    if (device_raw) {
        ((KometaMMDevice *)device_raw)->lpVtbl->unk.Release(device_raw);
    }
    if (dev_enum_raw) {
        ((KometaMMDeviceEnumerator *)dev_enum_raw)->lpVtbl->unk.Release(dev_enum_raw);
    }
    if (did_coinit) {
        win->wasapi_api.CoUninitialize();
    }
    return 0;

init_fail:
    if (render_raw) {
        ((KometaAudioRenderClient *)render_raw)->lpVtbl->unk.Release(render_raw);
    }
    if (client_raw) {
        ((KometaAudioClient *)client_raw)->lpVtbl->unk.Release(client_raw);
    }
    if (device_raw) {
        ((KometaMMDevice *)device_raw)->lpVtbl->unk.Release(device_raw);
    }
    if (dev_enum_raw) {
        ((KometaMMDeviceEnumerator *)dev_enum_raw)->lpVtbl->unk.Release(dev_enum_raw);
    }
    if (did_coinit) {
        win->wasapi_api.CoUninitialize();
    }
    k_store_u32_rel(&win->init_ok, 0u);
    if (win->init_done_event) {
        SetEvent(win->init_done_event);
    }
    return 0;
}

static int k_winmm_load_api(KometaWinmmApi *api) {
    memset(api, 0, sizeof(*api));
    HMODULE lib = LoadLibraryW(L"winmm.dll");
    if (!lib) {
        return 0;
    }
    api->lib = lib;
    if (!k_load_sym(lib, &api->waveOutGetNumDevs, "waveOutGetNumDevs") ||
        !k_load_sym(lib, &api->waveOutOpen, "waveOutOpen") ||
        !k_load_sym(lib, &api->waveOutClose, "waveOutClose") ||
        !k_load_sym(lib, &api->waveOutPrepareHeader, "waveOutPrepareHeader") ||
        !k_load_sym(lib, &api->waveOutUnprepareHeader, "waveOutUnprepareHeader") ||
        !k_load_sym(lib, &api->waveOutWrite, "waveOutWrite") ||
        !k_load_sym(lib, &api->waveOutPause, "waveOutPause") ||
        !k_load_sym(lib, &api->waveOutRestart, "waveOutRestart") ||
        !k_load_sym(lib, &api->waveOutReset, "waveOutReset")) {
        FreeLibrary(lib);
        memset(api, 0, sizeof(*api));
        return 0;
    }
    return 1;
}

static DWORD WINAPI k_winmm_feed_thread(LPVOID param) {
    KometaAudioSlot *slot = (KometaAudioSlot *)param;
    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    HANDLE handles[2] = { slot->win.done_event, slot->win.wake_event };

    while (k_load_u32_acq(&slot->stop_flag) == 0u) {
        for (uint32_t i = 0; i < KOMETA_WIN_NUM_BUFS; i++) {
            if (slot->win.in_flight[i] &&
                (slot->win.hdrs[i].dwFlags & KOMETA_WIN_WHDR_DONE) != 0u) {
                slot->win.in_flight[i] = 0;
                uint32_t done_f = slot->win.buf_frames_sent[i];
                slot->win.buf_frames_sent[i] = 0;
                k_add_u64_rel(&slot->completed_frames, (uint64_t)done_f);
            }
        }

        uint32_t req = k_load_u32_acq(&slot->flush_req);
        if (req != k_load_u32_acq(&slot->flush_ack)) {
            if (slot->win.hwo && slot->win.api.waveOutReset) {
                (void)slot->win.api.waveOutReset(slot->win.hwo);
            }
            for (uint32_t i = 0; i < KOMETA_WIN_NUM_BUFS; i++) {
                slot->win.in_flight[i] = 0;
                slot->win.buf_frames_sent[i] = 0;
            }
            if (k_load_u32_acq(&slot->paused) != 0u &&
                slot->win.hwo && slot->win.api.waveOutPause) {
                (void)slot->win.api.waveOutPause(slot->win.hwo);
            }
            uint64_t w = k_load_u64_acq(&slot->write_cursor);
            k_store_u64_rel(&slot->read_cursor, w);
            uint64_t c = k_load_u64_acq(&slot->completed_frames);
            k_store_u64_rel(&slot->discarded_frames, (w >= c) ? (w - c) : 0u);
            k_store_u32_rel(&slot->flush_ack, req);
            if (slot->win.flush_done_event) {
                SetEvent(slot->win.flush_done_event);
            }
            continue;
        }

        if (k_load_u32_acq(&slot->paused) == 0u) {
            for (uint32_t i = 0; i < KOMETA_WIN_NUM_BUFS; i++) {
                if (slot->win.in_flight[i]) {
                    continue;
                }
                uint64_t avail = k_ring_available_read(slot);
                if (avail == 0u) {
                    break;
                }
                uint32_t want = slot->win.chunk_frames;
                uint32_t take = (avail < (uint64_t)want) ? (uint32_t)avail : want;
                uint32_t got = k_ring_pop_converted(
                    slot,
                    slot->win.bufs[i],
                    take,
                    slot->win.is_float
                );
                if (got == 0u) {
                    break;
                }
                uint32_t frame_bytes = slot->channels * (slot->win.is_float ? 4u : 2u);
                slot->win.hdrs[i].dwBufferLength = got * frame_bytes;
                slot->win.buf_frames_sent[i] = got;
                slot->win.in_flight[i] = 1;
                if (slot->win.api.waveOutWrite(
                        slot->win.hwo,
                        &slot->win.hdrs[i],
                        (UINT)sizeof(KometaWaveHdr)) != 0u) {
                    slot->win.in_flight[i] = 0;
                    slot->win.buf_frames_sent[i] = 0;
                    k_add_u64_rel(&slot->completed_frames, (uint64_t)got);
                    break;
                }
            }
        }

        if (k_load_u32_acq(&slot->stop_flag) != 0u) {
            break;
        }
        WaitForMultipleObjects(2u, handles, FALSE, 50u);
    }
    return 0;
}

static void k_win_cleanup(KometaAudioSlot *slot) {
    k_store_u32_rel(&slot->stop_flag, 1u);
    if (slot->win.wake_event) {
        SetEvent(slot->win.wake_event);
    }
    if (slot->win.thread) {
        WaitForSingleObject(slot->win.thread, 3000u);
        CloseHandle(slot->win.thread);
        slot->win.thread = NULL;
    }
    if (slot->win.hwo && slot->win.api.waveOutReset) {
        slot->win.api.waveOutReset(slot->win.hwo);
    }
    for (uint32_t i = 0; i < KOMETA_WIN_NUM_BUFS; i++) {
        if (slot->win.hwo &&
            (slot->win.hdrs[i].dwFlags & KOMETA_WIN_WHDR_PREPARED) != 0u &&
            slot->win.api.waveOutUnprepareHeader) {
            slot->win.api.waveOutUnprepareHeader(
                slot->win.hwo,
                &slot->win.hdrs[i],
                (UINT)sizeof(KometaWaveHdr)
            );
        }
        if (slot->win.bufs[i]) {
            free(slot->win.bufs[i]);
            slot->win.bufs[i] = NULL;
        }
        memset(&slot->win.hdrs[i], 0, sizeof(slot->win.hdrs[i]));
        slot->win.buf_frames_sent[i] = 0;
        slot->win.in_flight[i] = 0;
    }
    if (slot->win.hwo && slot->win.api.waveOutClose) {
        slot->win.api.waveOutClose(slot->win.hwo);
        slot->win.hwo = NULL;
    }
    if (slot->win.done_event) {
        CloseHandle(slot->win.done_event);
        slot->win.done_event = NULL;
    }
    if (slot->win.wasapi_event) {
        CloseHandle(slot->win.wasapi_event);
        slot->win.wasapi_event = NULL;
    }
    if (slot->win.init_done_event) {
        CloseHandle(slot->win.init_done_event);
        slot->win.init_done_event = NULL;
    }
    if (slot->win.flush_done_event) {
        CloseHandle(slot->win.flush_done_event);
        slot->win.flush_done_event = NULL;
    }
    if (slot->win.wake_event) {
        CloseHandle(slot->win.wake_event);
        slot->win.wake_event = NULL;
    }
    if (slot->win.api.lib) {
        FreeLibrary(slot->win.api.lib);
    }
    if (slot->win.wasapi_api.avrt_lib) {
        FreeLibrary(slot->win.wasapi_api.avrt_lib);
    }
    if (slot->win.wasapi_api.ole32_lib) {
        FreeLibrary(slot->win.wasapi_api.ole32_lib);
    }
    memset(&slot->win, 0, sizeof(slot->win));
}

static int k_wasapi_probe(void) {
    KometaWasapiApi api;
    if (!k_wasapi_load_api(&api)) {
        return 0;
    }
    int did_coinit = 0;
    int found = 0;
    void *dev_enum_raw = NULL;
    void *device_raw = NULL;

    HRESULT hr = api.CoInitializeEx(NULL, 0u);
    if (hr == 0 || hr == 1) {
        did_coinit = 1;
    } else if ((uint32_t)hr != KOMETA_WASAPI_RPC_E_CHANGED_MODE) {
        goto done;
    }

    hr = api.CoCreateInstance(
        &KOMETA_CLSID_MMDEVICE_ENUMERATOR,
        NULL,
        KOMETA_WASAPI_CLSCTX_ALL,
        &KOMETA_IID_IMMDEVICE_ENUMERATOR,
        &dev_enum_raw
    );
    if (hr >= 0 && dev_enum_raw) {
        KometaMMDeviceEnumerator *dev_enum = (KometaMMDeviceEnumerator *)dev_enum_raw;
        hr = dev_enum->lpVtbl->GetDefaultAudioEndpoint(
            dev_enum, KOMETA_WASAPI_ERENDER, KOMETA_WASAPI_EMULTIMEDIA, &device_raw
        );
        if (hr >= 0 && device_raw) {
            found = 1;
            ((KometaMMDevice *)device_raw)->lpVtbl->unk.Release(device_raw);
        }
        dev_enum->lpVtbl->unk.Release(dev_enum_raw);
    }
    if (did_coinit) {
        api.CoUninitialize();
    }
done:
    if (api.avrt_lib) {
        FreeLibrary(api.avrt_lib);
    }
    if (api.ole32_lib) {
        FreeLibrary(api.ole32_lib);
    }
    return found;
}

static int k_platform_probe(void) {
    if (k_wasapi_probe()) {
        return 1;
    }
    KometaWinmmApi api;
    if (!k_winmm_load_api(&api)) {
        return 0;
    }
    UINT devs = api.waveOutGetNumDevs();
    FreeLibrary(api.lib);
    return devs > 0u ? 1 : 0;
}

static int k_wasapi_open(KometaAudioSlot *slot) {
    if (!k_wasapi_load_api(&slot->win.wasapi_api)) {
        return 0;
    }
    slot->win.mode = KOMETA_WIN_MODE_WASAPI;
    slot->win.wasapi_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    slot->win.wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    slot->win.flush_done_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    slot->win.init_done_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!slot->win.wasapi_event || !slot->win.wake_event ||
        !slot->win.flush_done_event || !slot->win.init_done_event) {
        k_win_cleanup(slot);
        return 0;
    }

    k_store_u32_rel(&slot->win.init_ok, 0u);
    slot->win.thread = CreateThread(NULL, 0u, k_wasapi_feed_thread, slot, 0u, NULL);
    if (!slot->win.thread) {
        k_win_cleanup(slot);
        return 0;
    }
    WaitForSingleObject(slot->win.init_done_event, 5000u);
    if (k_load_u32_acq(&slot->win.init_ok) == 0u) {
        k_win_cleanup(slot);
        return 0;
    }
    return 1;
}

static int k_winmm_open(KometaAudioSlot *slot) {
    k_store_u32_rel(&slot->stop_flag, 0u);
    k_store_u32_rel(&slot->flush_req, 0u);
    k_store_u32_rel(&slot->flush_ack, 0u);

    if (!k_winmm_load_api(&slot->win.api)) {
        return 0;
    }
    if (slot->win.api.waveOutGetNumDevs() == 0u) {
        k_win_cleanup(slot);
        return 0;
    }

    slot->win.mode = KOMETA_WIN_MODE_WINMM;
    slot->win.done_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    slot->win.wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    slot->win.flush_done_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!slot->win.done_event || !slot->win.wake_event || !slot->win.flush_done_event) {
        k_win_cleanup(slot);
        return 0;
    }

    KometaWaveFormatEx wfx;
    memset(&wfx, 0, sizeof(wfx));
    wfx.wFormatTag = (uint16_t)KOMETA_WIN_WAVE_FORMAT_FLOAT;
    wfx.nChannels = (uint16_t)slot->channels;
    wfx.nSamplesPerSec = slot->sample_rate;
    wfx.wBitsPerSample = 32u;
    wfx.nBlockAlign = (uint16_t)(slot->channels * 4u);
    wfx.nAvgBytesPerSec = slot->sample_rate * (uint32_t)wfx.nBlockAlign;
    wfx.cbSize = 0u;

    slot->win.is_float = 1;
    UINT rc = slot->win.api.waveOutOpen(
        &slot->win.hwo,
        KOMETA_WIN_WAVE_MAPPER,
        &wfx,
        (uintptr_t)slot->win.done_event,
        0u,
        KOMETA_WIN_CALLBACK_EVENT
    );
    if (rc != 0u) {
        wfx.wFormatTag = (uint16_t)KOMETA_WIN_WAVE_FORMAT_PCM;
        wfx.wBitsPerSample = 16u;
        wfx.nBlockAlign = (uint16_t)(slot->channels * 2u);
        wfx.nAvgBytesPerSec = slot->sample_rate * (uint32_t)wfx.nBlockAlign;
        slot->win.is_float = 0;
        rc = slot->win.api.waveOutOpen(
            &slot->win.hwo,
            KOMETA_WIN_WAVE_MAPPER,
            &wfx,
            (uintptr_t)slot->win.done_event,
            0u,
            KOMETA_WIN_CALLBACK_EVENT
        );
    }
    if (rc != 0u || !slot->win.hwo) {
        k_win_cleanup(slot);
        return 0;
    }

    uint32_t chunk_frames = k_choose_chunk_frames(slot->capacity_frames);
    slot->win.chunk_frames = chunk_frames;
    size_t buf_bytes = (size_t)chunk_frames * (size_t)slot->channels * (slot->win.is_float ? 4u : 2u);

    for (uint32_t i = 0; i < KOMETA_WIN_NUM_BUFS; i++) {
        slot->win.bufs[i] = (uint8_t *)calloc(1u, buf_bytes);
        if (!slot->win.bufs[i]) {
            k_win_cleanup(slot);
            return 0;
        }
        slot->win.hdrs[i].lpData = (char *)slot->win.bufs[i];
        slot->win.hdrs[i].dwBufferLength = (uint32_t)buf_bytes;
        if (slot->win.api.waveOutPrepareHeader(
                slot->win.hwo,
                &slot->win.hdrs[i],
                (UINT)sizeof(KometaWaveHdr)) != 0u) {
            k_win_cleanup(slot);
            return 0;
        }
    }

    slot->win.thread = CreateThread(NULL, 0u, k_winmm_feed_thread, slot, 0u, NULL);
    if (!slot->win.thread) {
        k_win_cleanup(slot);
        return 0;
    }
    if (slot->requested_device_id_len > 0u) {
        slot->fallback_used = 1u;
    }
    return 1;
}

static int k_platform_open(KometaAudioSlot *slot) {
    if (k_wasapi_open(slot)) {
        return 1;
    }
    return k_winmm_open(slot);
}

static void k_platform_notify_write(KometaAudioSlot *slot) {
    if (slot->win.wake_event) {
        SetEvent(slot->win.wake_event);
    }
}

static int k_platform_pause(KometaAudioSlot *slot) {
    k_store_u32_rel(&slot->paused, 1u);
    if (slot->win.mode == KOMETA_WIN_MODE_WINMM && slot->win.hwo && slot->win.api.waveOutPause) {
        (void)slot->win.api.waveOutPause(slot->win.hwo);
    }
    if (slot->win.wake_event) {
        SetEvent(slot->win.wake_event);
    }
    return 1;
}

static int k_platform_resume(KometaAudioSlot *slot) {
    k_store_u32_rel(&slot->paused, 0u);
    if (slot->win.mode == KOMETA_WIN_MODE_WINMM && slot->win.hwo && slot->win.api.waveOutRestart) {
        (void)slot->win.api.waveOutRestart(slot->win.hwo);
    }
    if (slot->win.wake_event) {
        SetEvent(slot->win.wake_event);
    }
    return 1;
}

static void k_platform_flush(KometaAudioSlot *slot) {
    if (!slot->win.thread || !slot->win.wake_event || !slot->win.flush_done_event) {
        return;
    }
    ResetEvent(slot->win.flush_done_event);
    uint32_t next_req = k_load_u32_acq(&slot->flush_req) + 1u;
    k_store_u32_rel(&slot->flush_req, next_req);
    SetEvent(slot->win.wake_event);
    WaitForSingleObject(slot->win.flush_done_event, 3000u);
}

static void k_platform_close(KometaAudioSlot *slot) {
    k_win_cleanup(slot);
}

static int32_t k_platform_backend_kind(const KometaAudioSlot *slot) {
    if (slot->win.mode == KOMETA_WIN_MODE_WASAPI) {
        return 1;
    }
    if (slot->win.mode == KOMETA_WIN_MODE_WINMM) {
        return 2;
    }
    return 0;
}

static uint64_t k_monotonic_ms(void) {
    return (uint64_t)GetTickCount64();
}

static void k_sleep_ms(uint32_t ms) {
    Sleep(ms);
}

// ============================================================================
// macOS dynamic AudioToolbox (AudioQueue) backend
// ============================================================================

#elif defined(__APPLE__)

static void k_mac_aq_callback(
    void                   *inUserData,
    void                   *inAQ,
    KometaAudioQueueBuffer *inBuffer
) {
    KometaAudioSlot *slot = (KometaAudioSlot *)inUserData;
    if (!slot || !inBuffer) {
        return;
    }
    if (k_load_u32_acq(&slot->mac.flushing) != 0u) {
        inBuffer->mUserData = NULL;
        return;
    }
    uint32_t prev_frames = (uint32_t)(uintptr_t)inBuffer->mUserData;
    if (prev_frames > 0u) {
        k_add_u64_rel(&slot->completed_frames, (uint64_t)prev_frames);
        inBuffer->mUserData = NULL;
    }
    if (k_load_u32_acq(&slot->stop_flag) != 0u) {
        return;
    }

    uint32_t want = slot->mac.chunk_frames;
    uint32_t ch = slot->channels;
    uint32_t got = 0u;
    if (k_load_u32_acq(&slot->paused) == 0u) {
        got = k_ring_pop_converted(slot, inBuffer->mAudioData, want, 1);
    }
    if (got > 0u) {
        inBuffer->mAudioDataByteSize = got * ch * 4u;
        inBuffer->mUserData = (void *)(uintptr_t)got;
    } else {
        uint32_t idle_frames = want < 256u ? want : 256u;
        memset(inBuffer->mAudioData, 0, (size_t)idle_frames * (size_t)ch * 4u);
        inBuffer->mAudioDataByteSize = idle_frames * ch * 4u;
        inBuffer->mUserData = NULL;
    }
    (void)slot->mac.AudioQueueEnqueueBuffer(inAQ, inBuffer, 0u, NULL);
}

static void k_mac_cleanup(KometaAudioSlot *slot) {
    k_store_u32_rel(&slot->stop_flag, 1u);
    if (slot->mac.queue) {
        if (slot->mac.AudioQueueStop) {
            (void)slot->mac.AudioQueueStop(slot->mac.queue, 1u);
        }
        for (uint32_t i = 0; i < KOMETA_MAC_NUM_BUFS; i++) {
            if (slot->mac.bufs[i] && slot->mac.AudioQueueFreeBuffer) {
                (void)slot->mac.AudioQueueFreeBuffer(slot->mac.queue, slot->mac.bufs[i]);
                slot->mac.bufs[i] = NULL;
            }
        }
        if (slot->mac.AudioQueueDispose) {
            (void)slot->mac.AudioQueueDispose(slot->mac.queue, 1u);
        }
        slot->mac.queue = NULL;
    }
    if (slot->mac.lib) {
        dlclose(slot->mac.lib);
        memset(&slot->mac, 0, sizeof(slot->mac));
    }
}

static int k_mac_load_api(KometaMacAudio *mac) {
    memset(mac, 0, sizeof(*mac));
    void *lib = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        return 0;
    }
    mac->lib = lib;
    if (!k_load_sym(lib, &mac->AudioQueueNewOutput, "AudioQueueNewOutput") ||
        !k_load_sym(lib, &mac->AudioQueueDispose, "AudioQueueDispose") ||
        !k_load_sym(lib, &mac->AudioQueueAllocateBuffer, "AudioQueueAllocateBuffer") ||
        !k_load_sym(lib, &mac->AudioQueueFreeBuffer, "AudioQueueFreeBuffer") ||
        !k_load_sym(lib, &mac->AudioQueueEnqueueBuffer, "AudioQueueEnqueueBuffer") ||
        !k_load_sym(lib, &mac->AudioQueueStart, "AudioQueueStart") ||
        !k_load_sym(lib, &mac->AudioQueuePause, "AudioQueuePause") ||
        !k_load_sym(lib, &mac->AudioQueueStop, "AudioQueueStop")) {
        dlclose(lib);
        memset(mac, 0, sizeof(*mac));
        return 0;
    }
    return 1;
}

static int k_platform_probe(void) {
    KometaMacAudio mac;
    if (!k_mac_load_api(&mac)) {
        return 0;
    }
    dlclose(mac.lib);
    return 1;
}

static int k_platform_open(KometaAudioSlot *slot) {
    if (!k_mac_load_api(&slot->mac)) {
        return 0;
    }
    KometaAudioStreamBasicDesc asbd;
    memset(&asbd, 0, sizeof(asbd));
    asbd.mSampleRate = (double)slot->sample_rate;
    asbd.mFormatID = KOMETA_MAC_AUDIO_FMT_LPCM;
    asbd.mFormatFlags = KOMETA_MAC_AUDIO_FLAG_FLOAT | KOMETA_MAC_AUDIO_FLAG_PACKED;
    asbd.mChannelsPerFrame = slot->channels;
    asbd.mBitsPerChannel = 32u;
    asbd.mFramesPerPacket = 1u;
    asbd.mBytesPerFrame = slot->channels * 4u;
    asbd.mBytesPerPacket = asbd.mBytesPerFrame;

    if (slot->mac.AudioQueueNewOutput(
            &asbd,
            k_mac_aq_callback,
            slot,
            NULL,
            NULL,
            0u,
            &slot->mac.queue) != 0 ||
        !slot->mac.queue) {
        k_mac_cleanup(slot);
        return 0;
    }

    uint32_t chunk_frames = k_choose_chunk_frames(slot->capacity_frames);
    slot->mac.chunk_frames = chunk_frames;
    uint32_t buf_bytes = chunk_frames * slot->channels * 4u;
    uint32_t prime_frames = chunk_frames < 256u ? chunk_frames : 256u;

    for (uint32_t i = 0; i < KOMETA_MAC_NUM_BUFS; i++) {
        if (slot->mac.AudioQueueAllocateBuffer(
                slot->mac.queue,
                buf_bytes,
                &slot->mac.bufs[i]) != 0 ||
            !slot->mac.bufs[i]) {
            k_mac_cleanup(slot);
            return 0;
        }
        memset(slot->mac.bufs[i]->mAudioData, 0, (size_t)prime_frames * (size_t)slot->channels * 4u);
        slot->mac.bufs[i]->mAudioDataByteSize = prime_frames * slot->channels * 4u;
        slot->mac.bufs[i]->mUserData = NULL;
        if (slot->mac.AudioQueueEnqueueBuffer(slot->mac.queue, slot->mac.bufs[i], 0u, NULL) != 0) {
            k_mac_cleanup(slot);
            return 0;
        }
    }

    if (slot->mac.AudioQueueStart(slot->mac.queue, NULL) != 0) {
        k_mac_cleanup(slot);
        return 0;
    }
    if (slot->requested_device_id_len > 0u) {
        slot->fallback_used = 1u;
    }
    return 1;
}

static void k_platform_notify_write(KometaAudioSlot *slot) {
    (void)slot;
}

static int k_platform_pause(KometaAudioSlot *slot) {
    if (slot->mac.queue && slot->mac.AudioQueuePause) {
        if (slot->mac.AudioQueuePause(slot->mac.queue) != 0) {
            return 0;
        }
    }
    k_store_u32_rel(&slot->paused, 1u);
    return 1;
}

static int k_platform_resume(KometaAudioSlot *slot) {
    k_store_u32_rel(&slot->paused, 0u);
    if (slot->mac.queue && slot->mac.AudioQueueStart) {
        if (slot->mac.AudioQueueStart(slot->mac.queue, NULL) != 0) {
            k_store_u32_rel(&slot->paused, 1u);
            return 0;
        }
    }
    return 1;
}

static void k_platform_flush(KometaAudioSlot *slot) {
    if (!slot->mac.queue || !slot->mac.AudioQueueStop) {
        return;
    }
    k_store_u32_rel(&slot->mac.flushing, 1u);
    (void)slot->mac.AudioQueueStop(slot->mac.queue, 1u);
    k_store_u32_rel(&slot->mac.flushing, 0u);

    uint64_t w = k_load_u64_acq(&slot->write_cursor);
    k_store_u64_rel(&slot->read_cursor, w);
    uint64_t c = k_load_u64_acq(&slot->completed_frames);
    k_store_u64_rel(&slot->discarded_frames, (w >= c) ? (w - c) : 0u);

    uint32_t prime_frames = slot->mac.chunk_frames < 256u ? slot->mac.chunk_frames : 256u;
    for (uint32_t i = 0; i < KOMETA_MAC_NUM_BUFS; i++) {
        if (slot->mac.bufs[i] && slot->mac.AudioQueueEnqueueBuffer) {
            memset(slot->mac.bufs[i]->mAudioData, 0, (size_t)prime_frames * (size_t)slot->channels * 4u);
            slot->mac.bufs[i]->mAudioDataByteSize = prime_frames * slot->channels * 4u;
            slot->mac.bufs[i]->mUserData = NULL;
            (void)slot->mac.AudioQueueEnqueueBuffer(slot->mac.queue, slot->mac.bufs[i], 0u, NULL);
        }
    }
    if (k_load_u32_acq(&slot->paused) == 0u && slot->mac.AudioQueueStart) {
        (void)slot->mac.AudioQueueStart(slot->mac.queue, NULL);
    }
}

static void k_platform_close(KometaAudioSlot *slot) {
    k_mac_cleanup(slot);
}

static int32_t k_platform_backend_kind(const KometaAudioSlot *slot) {
    return slot->mac.queue ? 3 : 0;
}

static uint64_t k_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return ((uint64_t)ts.tv_sec * 1000ULL) + ((uint64_t)ts.tv_nsec / 1000000ULL);
}

static void k_sleep_ms(uint32_t ms) {
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000u);
    req.tv_nsec = (long)((ms % 1000u) * 1000000u);
    (void)nanosleep(&req, NULL);
}

// ============================================================================
// Linux dynamic PulseAudio Simple / ALSA backend
// ============================================================================

#else

static void *k_linux_feed_thread(void *param) {
    KometaAudioSlot *slot = (KometaAudioSlot *)param;
    uint32_t chunk_frames = slot->lin.chunk_frames;

    while (k_load_u32_acq(&slot->stop_flag) == 0u) {
        uint32_t req = k_load_u32_acq(&slot->flush_req);
        if (req != k_load_u32_acq(&slot->flush_ack)) {
            if (slot->lin.backend == KOMETA_LINUX_PULSE && slot->lin.pa && slot->lin.pa_simple_flush) {
                int pa_err = 0;
                (void)slot->lin.pa_simple_flush(slot->lin.pa, &pa_err);
            } else if (slot->lin.backend == KOMETA_LINUX_ALSA && slot->lin.alsa) {
                if (slot->lin.snd_pcm_drop) {
                    (void)slot->lin.snd_pcm_drop(slot->lin.alsa);
                }
                if (slot->lin.snd_pcm_prepare) {
                    (void)slot->lin.snd_pcm_prepare(slot->lin.alsa);
                }
                if (k_load_u32_acq(&slot->paused) != 0u && slot->lin.snd_pcm_pause) {
                    (void)slot->lin.snd_pcm_pause(slot->lin.alsa, 1);
                }
            }
            uint64_t w = k_load_u64_acq(&slot->write_cursor);
            k_store_u64_rel(&slot->read_cursor, w);
            uint64_t c = k_load_u64_acq(&slot->completed_frames);
            k_store_u64_rel(&slot->discarded_frames, (w >= c) ? (w - c) : 0u);

            pthread_mutex_lock(&slot->lin.mu);
            k_store_u32_rel(&slot->flush_ack, req);
            pthread_cond_signal(&slot->lin.flush_cv);
            pthread_mutex_unlock(&slot->lin.mu);
            continue;
        }

        if (k_load_u32_acq(&slot->paused) != 0u || k_ring_available_read(slot) == 0u) {
            pthread_mutex_lock(&slot->lin.mu);
            while (k_load_u32_acq(&slot->stop_flag) == 0u &&
                   k_load_u32_acq(&slot->flush_req) == k_load_u32_acq(&slot->flush_ack) &&
                   (k_load_u32_acq(&slot->paused) != 0u || k_ring_available_read(slot) == 0u)) {
                pthread_cond_wait(&slot->lin.cv, &slot->lin.mu);
            }
            pthread_mutex_unlock(&slot->lin.mu);
            continue;
        }

        uint64_t avail = k_ring_available_read(slot);
        uint32_t want = (avail < (uint64_t)chunk_frames) ? (uint32_t)avail : chunk_frames;
        if (want == 0u) {
            continue;
        }

        if (slot->lin.backend == KOMETA_LINUX_PULSE) {
            uint32_t got = k_ring_pop_converted(slot, slot->lin.scratch, want, 1);
            if (got > 0u) {
                int pa_err = 0;
                size_t bytes = (size_t)got * (size_t)slot->channels * sizeof(float);
                (void)slot->lin.pa_simple_write(slot->lin.pa, slot->lin.scratch, bytes, &pa_err);
                k_add_u64_rel(&slot->completed_frames, (uint64_t)got);
            }
        } else if (slot->lin.backend == KOMETA_LINUX_ALSA) {
            uint32_t got = k_ring_pop_converted(slot, slot->lin.scratch, want, slot->lin.alsa_is_float);
            if (got > 0u) {
                size_t stride = (size_t)slot->channels * (slot->lin.alsa_is_float ? 4u : 2u);
                const uint8_t *ptr = (const uint8_t *)slot->lin.scratch;
                uint32_t remaining = got;
                while (remaining > 0u &&
                       k_load_u32_acq(&slot->stop_flag) == 0u &&
                       k_load_u32_acq(&slot->flush_req) == k_load_u32_acq(&slot->flush_ack)) {
                    long rc = slot->lin.snd_pcm_writei(slot->lin.alsa, ptr, (unsigned long)remaining);
                    if (rc < 0) {
                        if (rc == (long)(-EPIPE) && slot->lin.snd_pcm_prepare) {
                            (void)slot->lin.snd_pcm_prepare(slot->lin.alsa);
                            continue;
                        }
#ifdef ESTRPIPE
                        if (rc == (long)(-ESTRPIPE) && slot->lin.snd_pcm_resume) {
                            if (slot->lin.snd_pcm_resume(slot->lin.alsa) < 0 && slot->lin.snd_pcm_prepare) {
                                (void)slot->lin.snd_pcm_prepare(slot->lin.alsa);
                            }
                            continue;
                        }
#endif
                        break;
                    }
                    uint32_t wrote = (uint32_t)rc;
                    if (wrote == 0u) {
                        break;
                    }
                    ptr += (size_t)wrote * stride;
                    remaining -= wrote;
                    k_add_u64_rel(&slot->completed_frames, (uint64_t)wrote);
                }
                if (remaining > 0u &&
                    k_load_u32_acq(&slot->flush_req) == k_load_u32_acq(&slot->flush_ack)) {
                    k_add_u64_rel(&slot->completed_frames, (uint64_t)remaining);
                }
            }
        }
    }
    return NULL;
}

static void k_linux_cleanup(KometaAudioSlot *slot) {
    k_store_u32_rel(&slot->stop_flag, 1u);
    if (slot->lin.mu_init) {
        pthread_mutex_lock(&slot->lin.mu);
        if (slot->lin.cv_init) {
            pthread_cond_signal(&slot->lin.cv);
        }
        if (slot->lin.flush_cv_init) {
            pthread_cond_signal(&slot->lin.flush_cv);
        }
        pthread_mutex_unlock(&slot->lin.mu);
    }
    if (slot->lin.thread_started) {
        pthread_join(slot->lin.thread, NULL);
        slot->lin.thread_started = 0;
    }
    if (slot->lin.pa) {
        int err = 0;
        if (slot->lin.pa_simple_flush) {
            (void)slot->lin.pa_simple_flush(slot->lin.pa, &err);
        }
        if (slot->lin.pa_simple_free) {
            slot->lin.pa_simple_free(slot->lin.pa);
        }
        slot->lin.pa = NULL;
    }
    if (slot->lin.alsa) {
        if (slot->lin.snd_pcm_drop) {
            (void)slot->lin.snd_pcm_drop(slot->lin.alsa);
        }
        if (slot->lin.snd_pcm_close) {
            (void)slot->lin.snd_pcm_close(slot->lin.alsa);
        }
        slot->lin.alsa = NULL;
    }
    if (slot->lin.scratch) {
        free(slot->lin.scratch);
        slot->lin.scratch = NULL;
    }
    if (slot->lin.flush_cv_init) {
        pthread_cond_destroy(&slot->lin.flush_cv);
        slot->lin.flush_cv_init = 0;
    }
    if (slot->lin.cv_init) {
        pthread_cond_destroy(&slot->lin.cv);
        slot->lin.cv_init = 0;
    }
    if (slot->lin.mu_init) {
        pthread_mutex_destroy(&slot->lin.mu);
        slot->lin.mu_init = 0;
    }
    if (slot->lin.lib) {
        dlclose(slot->lin.lib);
        slot->lin.lib = NULL;
    }
    slot->lin.backend = KOMETA_LINUX_NONE;
}

static int k_linux_try_open_pulse(KometaAudioSlot *slot) {
    void *lib = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        return 0;
    }
    slot->lin.lib = lib;
    if (!k_load_sym(lib, &slot->lin.pa_simple_new, "pa_simple_new") ||
        !k_load_sym(lib, &slot->lin.pa_simple_free, "pa_simple_free") ||
        !k_load_sym(lib, &slot->lin.pa_simple_write, "pa_simple_write") ||
        !k_load_sym(lib, &slot->lin.pa_simple_flush, "pa_simple_flush")) {
        dlclose(lib);
        slot->lin.lib = NULL;
        return 0;
    }

    KometaPaSampleSpec ss;
    ss.format = KOMETA_PA_SAMPLE_FLOAT32LE;
    ss.rate = slot->sample_rate;
    ss.channels = (uint8_t)slot->channels;

    uint32_t frame_bytes = slot->channels * 4u;
    uint32_t tlen = slot->lin.chunk_frames * 2u * frame_bytes;
    KometaPaBufferAttr attr;
    attr.maxlength = (uint32_t)-1;
    attr.tlength = tlen;
    attr.prebuf = (uint32_t)-1;
    attr.minreq = (uint32_t)-1;
    attr.fragsize = (uint32_t)-1;

    int err = 0;
    slot->lin.pa = slot->lin.pa_simple_new(
        NULL,
        "goose-audio",
        KOMETA_PA_STREAM_PLAYBACK,
        NULL,
        "audio",
        &ss,
        NULL,
        &attr,
        &err
    );
    if (!slot->lin.pa) {
        dlclose(lib);
        slot->lin.lib = NULL;
        return 0;
    }
    slot->lin.backend = KOMETA_LINUX_PULSE;
    return 1;
}

static int k_linux_try_open_alsa(KometaAudioSlot *slot) {
    void *lib = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        return 0;
    }
    slot->lin.lib = lib;
    if (!k_load_sym(lib, &slot->lin.snd_pcm_open, "snd_pcm_open") ||
        !k_load_sym(lib, &slot->lin.snd_pcm_close, "snd_pcm_close") ||
        !k_load_sym(lib, &slot->lin.snd_pcm_set_params, "snd_pcm_set_params") ||
        !k_load_sym(lib, &slot->lin.snd_pcm_writei, "snd_pcm_writei") ||
        !k_load_sym(lib, &slot->lin.snd_pcm_prepare, "snd_pcm_prepare") ||
        !k_load_sym(lib, &slot->lin.snd_pcm_drop, "snd_pcm_drop")) {
        dlclose(lib);
        slot->lin.lib = NULL;
        return 0;
    }
    (void)k_load_sym(lib, &slot->lin.snd_pcm_pause, "snd_pcm_pause");
    (void)k_load_sym(lib, &slot->lin.snd_pcm_resume, "snd_pcm_resume");

    if (slot->lin.snd_pcm_open(&slot->lin.alsa, "default", KOMETA_SND_PCM_STREAM_PLAYBACK, 0) < 0 ||
        !slot->lin.alsa) {
        slot->lin.alsa = NULL;
        dlclose(lib);
        slot->lin.lib = NULL;
        return 0;
    }

    unsigned int latency_us = (unsigned int)(((uint64_t)slot->capacity_frames * 1000000ULL) / slot->sample_rate);
    if (latency_us < 20000u) {
        latency_us = 20000u;
    }

    slot->lin.alsa_is_float = 1;
    if (slot->lin.snd_pcm_set_params(
            slot->lin.alsa,
            KOMETA_SND_PCM_FORMAT_FLOAT_LE,
            KOMETA_SND_PCM_ACCESS_RW_INTERLEAVED,
            slot->channels,
            slot->sample_rate,
            1,
            latency_us) < 0) {
        slot->lin.alsa_is_float = 0;
        if (slot->lin.snd_pcm_set_params(
                slot->lin.alsa,
                KOMETA_SND_PCM_FORMAT_S16_LE,
                KOMETA_SND_PCM_ACCESS_RW_INTERLEAVED,
                slot->channels,
                slot->sample_rate,
                1,
                latency_us) < 0) {
            slot->lin.snd_pcm_close(slot->lin.alsa);
            slot->lin.alsa = NULL;
            dlclose(lib);
            slot->lin.lib = NULL;
            return 0;
        }
    }

    slot->lin.backend = KOMETA_LINUX_ALSA;
    return 1;
}

static int k_platform_probe(void) {
    KometaAudioSlot probe_slot;
    memset(&probe_slot, 0, sizeof(probe_slot));
    probe_slot.sample_rate = 48000u;
    probe_slot.channels = 2u;
    probe_slot.capacity_frames = 2048u;
    probe_slot.lin.chunk_frames = 512u;
    if (k_linux_try_open_pulse(&probe_slot)) {
        k_linux_cleanup(&probe_slot);
        return 1;
    }
    if (k_linux_try_open_alsa(&probe_slot)) {
        k_linux_cleanup(&probe_slot);
        return 1;
    }
    return 0;
}

static int k_platform_open(KometaAudioSlot *slot) {
    uint32_t chunk_frames = k_choose_chunk_frames(slot->capacity_frames);
    slot->lin.chunk_frames = chunk_frames;
    slot->lin.scratch = calloc((size_t)chunk_frames * (size_t)slot->channels, sizeof(float));
    if (!slot->lin.scratch) {
        return 0;
    }
    if (pthread_mutex_init(&slot->lin.mu, NULL) != 0) {
        k_linux_cleanup(slot);
        return 0;
    }
    slot->lin.mu_init = 1;
    if (pthread_cond_init(&slot->lin.cv, NULL) != 0) {
        k_linux_cleanup(slot);
        return 0;
    }
    slot->lin.cv_init = 1;
    if (pthread_cond_init(&slot->lin.flush_cv, NULL) != 0) {
        k_linux_cleanup(slot);
        return 0;
    }
    slot->lin.flush_cv_init = 1;

    if (!k_linux_try_open_pulse(slot) && !k_linux_try_open_alsa(slot)) {
        k_linux_cleanup(slot);
        return 0;
    }

    if (pthread_create(&slot->lin.thread, NULL, k_linux_feed_thread, slot) != 0) {
        k_linux_cleanup(slot);
        return 0;
    }
    slot->lin.thread_started = 1;
    if (slot->requested_device_id_len > 0u) {
        slot->fallback_used = 1u;
    }
    return 1;
}

static void k_platform_notify_write(KometaAudioSlot *slot) {
    pthread_mutex_lock(&slot->lin.mu);
    pthread_cond_signal(&slot->lin.cv);
    pthread_mutex_unlock(&slot->lin.mu);
}

static int k_platform_pause(KometaAudioSlot *slot) {
    k_store_u32_rel(&slot->paused, 1u);
    if (slot->lin.backend == KOMETA_LINUX_ALSA && slot->lin.alsa && slot->lin.snd_pcm_pause) {
        (void)slot->lin.snd_pcm_pause(slot->lin.alsa, 1);
    }
    k_platform_notify_write(slot);
    return 1;
}

static int k_platform_resume(KometaAudioSlot *slot) {
    k_store_u32_rel(&slot->paused, 0u);
    if (slot->lin.backend == KOMETA_LINUX_ALSA && slot->lin.alsa && slot->lin.snd_pcm_pause) {
        (void)slot->lin.snd_pcm_pause(slot->lin.alsa, 0);
    }
    k_platform_notify_write(slot);
    return 1;
}

static void k_platform_flush(KometaAudioSlot *slot) {
    if (!slot->lin.mu_init || !slot->lin.cv_init || !slot->lin.flush_cv_init) {
        return;
    }
    pthread_mutex_lock(&slot->lin.mu);
    uint32_t next_req = k_load_u32_acq(&slot->flush_req) + 1u;
    k_store_u32_rel(&slot->flush_req, next_req);
    pthread_cond_signal(&slot->lin.cv);
    while (k_load_u32_acq(&slot->flush_ack) != next_req &&
           k_load_u32_acq(&slot->stop_flag) == 0u) {
        pthread_cond_wait(&slot->lin.flush_cv, &slot->lin.mu);
    }
    pthread_mutex_unlock(&slot->lin.mu);
}

static void k_platform_close(KometaAudioSlot *slot) {
    k_linux_cleanup(slot);
}

static int32_t k_platform_backend_kind(const KometaAudioSlot *slot) {
    if (slot->lin.backend == KOMETA_LINUX_PULSE) {
        return 4;
    }
    if (slot->lin.backend == KOMETA_LINUX_ALSA) {
        return 5;
    }
    return 0;
}

static uint64_t k_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return ((uint64_t)ts.tv_sec * 1000ULL) + ((uint64_t)ts.tv_nsec / 1000000ULL);
}

static void k_sleep_ms(uint32_t ms) {
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000u);
    req.tv_nsec = (long)((ms % 1000u) * 1000000u);
    (void)nanosleep(&req, NULL);
}

#endif

// ============================================================================
// Exported C11 bridge API called by audio.goose
// ============================================================================

int32_t goose_audio_native_probe(void) {
    return k_platform_probe();
}

static uint64_t k_audio_open_impl(
    uint32_t       sample_rate,
    int32_t        channels,
    uint32_t       buffer_frames,
    const uint8_t *dev_data,
    int64_t        dev_len
) {
    if (sample_rate < KOMETA_AUDIO_MIN_RATE || sample_rate > KOMETA_AUDIO_MAX_RATE) {
        return 0u;
    }
    if (channels < (int32_t)KOMETA_AUDIO_MIN_CH || channels > (int32_t)KOMETA_AUDIO_MAX_CH) {
        return 0u;
    }
    if (dev_len < 0 || dev_len > (int64_t)KOMETA_AUDIO_DEVICE_ID_CAP) {
        return 0u;
    }
    if (dev_len > 0 && (!dev_data || memchr(dev_data, 0, (size_t)dev_len) != NULL)) {
        return 0u;
    }
    uint32_t cap = k_round_pow2_frames(buffer_frames);
    if (cap == 0u) {
        return 0u;
    }

    float *samples = (float *)calloc((size_t)cap * (size_t)(uint32_t)channels, sizeof(float));
    if (!samples) {
        return 0u;
    }

    k_lock_table();
    int32_t found = -1;
    for (uint32_t i = 0; i < KOMETA_AUDIO_MAX_SLOTS; i++) {
        if (!g_slots[i].active) {
            found = (int32_t)i;
            break;
        }
    }
    if (found < 0) {
        k_unlock_table();
        free(samples);
        return 0u;
    }

    uint32_t idx = (uint32_t)found;
    uint32_t gen = g_slot_gen[idx] + 1u;
    if (gen == 0u) {
        gen = 1u;
    }
    g_slot_gen[idx] = gen;

    KometaAudioSlot *slot = &g_slots[idx];
    memset(slot, 0, sizeof(*slot));
    slot->active = 1;
    slot->generation = gen;
    slot->sample_rate = sample_rate;
    slot->channels = (uint32_t)channels;
    slot->capacity_frames = cap;
    slot->mask = cap - 1u;
    slot->samples = samples;
    if (dev_len > 0) {
        memcpy(slot->requested_device_id, dev_data, (size_t)dev_len);
        slot->requested_device_id[dev_len] = '\0';
        slot->requested_device_id_len = (uint8_t)dev_len;
    }

    if (!k_platform_open(slot)) {
        slot->active = 0;
        slot->generation = 0;
        free(slot->samples);
        slot->samples = NULL;
        k_unlock_table();
        return 0u;
    }

    uint64_t handle = k_make_handle(idx, gen);
    k_unlock_table();
    return handle;
}

uint64_t goose_audio_native_open(uint32_t sample_rate, int32_t channels, uint32_t buffer_frames) {
    return k_audio_open_impl(sample_rate, channels, buffer_frames, NULL, 0);
}

uint64_t goose_audio_native_open_device(
    uint32_t       sample_rate,
    int32_t        channels,
    uint32_t       buffer_frames,
    KometaAudioU8Ro device_id
) {
    return k_audio_open_impl(sample_rate, channels, buffer_frames, device_id.data, device_id.len);
}

int64_t goose_audio_native_resolved_device_id(uint64_t handle, KometaAudioU8Mut out_id) {
    if (!out_id.data || out_id.len <= 0) {
        return 0;
    }
    k_lock_table();
    KometaAudioSlot *slot = k_lookup_slot_locked(handle);
    if (!slot || slot->resolved_device_id_len == 0u) {
        k_unlock_table();
        return 0;
    }
    int64_t n = (int64_t)slot->resolved_device_id_len;
    if (n > out_id.len) {
        n = out_id.len;
    }
    memcpy(out_id.data, slot->resolved_device_id, (size_t)n);
    k_unlock_table();
    return n;
}

int32_t goose_audio_native_fallback_used(uint64_t handle) {
    k_lock_table();
    KometaAudioSlot *slot = k_lookup_slot_locked(handle);
    int32_t used = (slot && slot->fallback_used != 0u) ? 1 : 0;
    k_unlock_table();
    return used;
}

int goose_audio_is_active_render_device(const char *id_utf8) {
    if (!id_utf8 || id_utf8[0] == '\0') {
        return 0;
    }
    size_t id_len = strlen(id_utf8);
    int matched = 0;
    k_lock_table();
    for (uint32_t i = 0; i < KOMETA_AUDIO_MAX_SLOTS; i++) {
        const KometaAudioSlot *slot = &g_slots[i];
        if (!slot->active || slot->resolved_device_id_len == 0u) {
            continue;
        }
        if (k_ascii_eq_nocase(
                id_utf8, id_len,
                (const char *)slot->resolved_device_id,
                (size_t)slot->resolved_device_id_len)) {
            matched = 1;
            break;
        }
    }
    k_unlock_table();
    return matched;
}

void goose_audio_native_close(uint64_t handle) {
    k_lock_table();
    KometaAudioSlot *slot = k_lookup_slot_locked(handle);
    if (!slot) {
        k_unlock_table();
        return;
    }
    // Keep active=1 while draining/joining so concurrent callers won't reuse slot yet,
    // or close under table lock since open/close are control-plane operations.
    k_platform_close(slot);
    if (slot->samples) {
        free(slot->samples);
        slot->samples = NULL;
    }
    slot->active = 0;
    slot->generation = 0;
    k_unlock_table();
}

int64_t goose_audio_native_write_f32(uint64_t handle, KometaAudioF32Ro pcm) {
    if (pcm.len <= 0 || !pcm.data) {
        return 0;
    }

    k_lock_table();
    KometaAudioSlot *slot = k_lookup_slot_locked(handle);
    if (!slot || !slot->samples) {
        k_unlock_table();
        return 0;
    }

    int64_t ch = (int64_t)slot->channels;
    int64_t in_frames = pcm.len / ch;
    if (in_frames <= 0) {
        k_unlock_table();
        return 0;
    }

    uint64_t w = k_load_u64_rel(&slot->write_cursor);
    uint64_t r = k_load_u64_acq(&slot->read_cursor);
    uint64_t cap = (uint64_t)slot->capacity_frames;
    uint64_t used = (w >= r) ? (w - r) : cap;
    uint64_t avail = (used < cap) ? (cap - used) : 0u;

    int64_t to_write = ((uint64_t)in_frames < avail) ? in_frames : (int64_t)avail;
    if (in_frames > to_write) {
        k_add_u64_rel(&slot->overflow_frames, (uint64_t)(in_frames - to_write));
    }
    if (to_write <= 0) {
        k_unlock_table();
        return 0;
    }

    uint32_t start_slot = (uint32_t)(w & (uint64_t)slot->mask);
    uint32_t first_frames = ((uint32_t)to_write <= (slot->capacity_frames - start_slot))
                                ? (uint32_t)to_write
                                : (slot->capacity_frames - start_slot);
    uint32_t second_frames = (uint32_t)to_write - first_frames;

    size_t n1 = (size_t)first_frames * (size_t)ch;
    size_t off1 = (size_t)start_slot * (size_t)ch;
    if (n1 > 0u) {
        memcpy(slot->samples + off1, pcm.data, n1 * sizeof(float));
    }
    size_t n2 = (size_t)second_frames * (size_t)ch;
    if (n2 > 0u) {
        memcpy(slot->samples, pcm.data + n1, n2 * sizeof(float));
    }

    k_store_u64_rel(&slot->write_cursor, w + (uint64_t)to_write);
    k_platform_notify_write(slot);
    k_unlock_table();
    return to_write;
}

int64_t goose_audio_native_queued_frames(uint64_t handle) {
    k_lock_table();
    KometaAudioSlot *slot = k_lookup_slot_locked(handle);
    if (!slot) {
        k_unlock_table();
        return 0;
    }
    uint64_t w = k_load_u64_acq(&slot->write_cursor);
    uint64_t c = k_load_u64_acq(&slot->completed_frames);
    uint64_t d = k_load_u64_acq(&slot->discarded_frames);
    uint64_t pending = (w >= c) ? (w - c) : 0u;
    int64_t queued = (pending >= d) ? (int64_t)(pending - d) : 0;
    k_unlock_table();
    return queued;
}

int64_t goose_audio_native_available_write(uint64_t handle) {
    k_lock_table();
    KometaAudioSlot *slot = k_lookup_slot_locked(handle);
    if (!slot) {
        k_unlock_table();
        return 0;
    }
    uint64_t w = k_load_u64_acq(&slot->write_cursor);
    uint64_t r = k_load_u64_acq(&slot->read_cursor);
    uint64_t cap = (uint64_t)slot->capacity_frames;
    uint64_t used = (w >= r) ? (w - r) : cap;
    int64_t avail = (used < cap) ? (int64_t)(cap - used) : 0;
    k_unlock_table();
    return avail;
}

uint64_t goose_audio_native_played_frames(uint64_t handle) {
    k_lock_table();
    KometaAudioSlot *slot = k_lookup_slot_locked(handle);
    uint64_t v = slot ? k_load_u64_acq(&slot->completed_frames) : 0u;
    k_unlock_table();
    return v;
}

void goose_audio_native_flush(uint64_t handle) {
    k_lock_table();
    KometaAudioSlot *slot = k_lookup_slot_locked(handle);
    if (slot) {
        k_platform_flush(slot);
    }
    k_unlock_table();
}

int32_t goose_audio_native_drain(uint64_t handle, uint32_t timeout_ms) {
    uint64_t start_ms = k_monotonic_ms();
    for (;;) {
        k_lock_table();
        KometaAudioSlot *slot = k_lookup_slot_locked(handle);
        if (!slot) {
            k_unlock_table();
            return 0;
        }
        uint64_t w = k_load_u64_acq(&slot->write_cursor);
        uint64_t c = k_load_u64_acq(&slot->completed_frames);
        uint64_t d = k_load_u64_acq(&slot->discarded_frames);
        uint64_t pending = (w >= c) ? (w - c) : 0u;
        int64_t queued = (pending >= d) ? (int64_t)(pending - d) : 0;
        uint32_t paused = k_load_u32_acq(&slot->paused);
        uint32_t stopping = k_load_u32_acq(&slot->stop_flag);
        k_unlock_table();

        if (queued <= 0) {
            return 1;
        }
        if (paused != 0u || stopping != 0u) {
            return 0;
        }
        if (timeout_ms == 0u) {
            return 0;
        }
        uint64_t now_ms = k_monotonic_ms();
        if (now_ms >= start_ms && (now_ms - start_ms) >= (uint64_t)timeout_ms) {
            return 0;
        }
        k_sleep_ms(2u);
    }
}

int32_t goose_audio_native_backend_kind(uint64_t handle) {
    k_lock_table();
    KometaAudioSlot *slot = k_lookup_slot_locked(handle);
    int32_t kind = slot ? k_platform_backend_kind(slot) : 0;
    k_unlock_table();
    return kind;
}

int32_t goose_audio_native_pause(uint64_t handle) {
    k_lock_table();
    KometaAudioSlot *slot = k_lookup_slot_locked(handle);
    if (!slot) {
        k_unlock_table();
        return 0;
    }
    int32_t ok = k_platform_pause(slot);
    k_unlock_table();
    return ok;
}

int32_t goose_audio_native_resume(uint64_t handle) {
    k_lock_table();
    KometaAudioSlot *slot = k_lookup_slot_locked(handle);
    if (!slot) {
        k_unlock_table();
        return 0;
    }
    int32_t ok = k_platform_resume(slot);
    k_unlock_table();
    return ok;
}

uint64_t goose_audio_native_overflow_frames(uint64_t handle) {
    k_lock_table();
    KometaAudioSlot *slot = k_lookup_slot_locked(handle);
    uint64_t v = slot ? k_load_u64_acq(&slot->overflow_frames) : 0u;
    k_unlock_table();
    return v;
}

uint64_t goose_audio_native_underrun_frames(uint64_t handle) {
    k_lock_table();
    KometaAudioSlot *slot = k_lookup_slot_locked(handle);
    uint64_t v = slot ? k_load_u64_acq(&slot->underrun_frames) : 0u;
    k_unlock_table();
    return v;
}
