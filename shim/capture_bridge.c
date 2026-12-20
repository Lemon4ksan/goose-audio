// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// shim/capture_bridge.c - Dynamic C11 audio device enumeration and lock-free capture bridge.
//
// Compiles cleanly with `-std=c11 -Wall -Wextra -Werror -mstackrealign` and `/std:c11`
// with zero link-time audio SDK dependencies:
// - Windows: dynamic `ole32.dll`, `mmdevapi.dll`, and `avrt.dll` (WASAPI endpoint + process loopback).
// - Linux: dynamic `dlopen("libpulse-simple.so.0")` (`pa_simple_new`/`pa_simple_read`) + pthread worker.
// - macOS: dynamic `dlopen` of `AudioToolbox.framework` (`AudioQueueNewInput`) capture queue.
// - Other platforms: clean fail-closed stubs returning `KOMETA_CAP_STATUS_UNSUPPORTED`.

#ifndef _WIN32
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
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
#include <pthread.h>
#include <unistd.h>
#endif

// ============================================================================
// Goose <-> C ABI types, constants, and layout assertions
// ============================================================================

#define KOMETA_CAP_MAX_SLOTS       16u
#define KOMETA_CAP_SAMPLE_RATE     48000u
#define KOMETA_CAP_CHANNELS        2u
#define KOMETA_CAP_RING_MIN_FRAMES 2u
#define KOMETA_CAP_RING_MAX_FRAMES (1u << 20)
#define KOMETA_CAP_DEVICE_ID_CAP   128u
#define KOMETA_CAP_CACHE_LINE      128u

enum {
    KOMETA_CAP_MODE_NONE             = 0,
    KOMETA_CAP_MODE_ENDPOINT         = 1,
    KOMETA_CAP_MODE_PROCESS_LOOPBACK = 2
};

enum {
    KOMETA_CAP_STATUS_OK               = 0,
    KOMETA_CAP_STATUS_INVALID_CONFIG   = 1,
    KOMETA_CAP_STATUS_FEEDBACK_BLOCKED = 2,
    KOMETA_CAP_STATUS_DEVICE_NOT_FOUND = 3,
    KOMETA_CAP_STATUS_UNSUPPORTED      = 4,
    KOMETA_CAP_STATUS_INIT_FAILED      = 5
};

typedef struct {
    float  *data;
    int64_t len;
} KometaCapF32Mut;

typedef struct {
    const uint8_t *data;
    int64_t        len;
} KometaCapU8Ro;

typedef struct {
    uint8_t id[128];
    uint8_t id_len;
    uint8_t name[128];
    uint8_t name_len;
    uint8_t flow;
    uint8_t is_default;
} KometaAudioDeviceEntry;

_Static_assert(sizeof(KometaCapF32Mut) == 16, "KometaCapF32Mut must match Goose slice ABI");
_Static_assert(sizeof(KometaCapU8Ro) == 16, "KometaCapU8Ro must match Goose slice ABI");
// Invariant(audio.goose:34): KometaAudioDeviceEntry must remain 260 bytes with matching field offsets for AudioDeviceEntry. Cost: Goose reads misaligned device names, flow flags, or out-of-bounds strings across FFI.
_Static_assert(sizeof(KometaAudioDeviceEntry) == 260, "KometaAudioDeviceEntry must match Goose AudioDeviceEntry");
_Static_assert(offsetof(KometaAudioDeviceEntry, id) == 0, "KometaAudioDeviceEntry.id offset mismatch");
_Static_assert(offsetof(KometaAudioDeviceEntry, id_len) == 128, "KometaAudioDeviceEntry.id_len offset mismatch");
_Static_assert(offsetof(KometaAudioDeviceEntry, name) == 129, "KometaAudioDeviceEntry.name offset mismatch");
_Static_assert(offsetof(KometaAudioDeviceEntry, name_len) == 257, "KometaAudioDeviceEntry.name_len offset mismatch");
_Static_assert(offsetof(KometaAudioDeviceEntry, flow) == 258, "KometaAudioDeviceEntry.flow offset mismatch");
_Static_assert(offsetof(KometaAudioDeviceEntry, is_default) == 259, "KometaAudioDeviceEntry.is_default offset mismatch");

extern int goose_audio_is_active_render_device(const char *id_utf8);

#if defined(_MSC_VER) && !defined(__clang__)
#define KOMETA_CAP_ALIGN_CACHE __declspec(align(128))
#else
#define KOMETA_CAP_ALIGN_CACHE __attribute__((aligned(128)))
#endif

// ============================================================================
// Portable atomics, memory hygiene, and SPSC capture ring helpers
// ============================================================================

static inline uint32_t k_cap_load_u32_acq(const volatile uint32_t *p) {
#if defined(_MSC_VER) && !defined(__clang__)
    return (uint32_t)_InterlockedOr((volatile LONG *)p, 0);
#else
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#endif
}

static inline void k_cap_store_u32_rel(volatile uint32_t *p, uint32_t v) {
#if defined(_MSC_VER) && !defined(__clang__)
    (void)_InterlockedExchange((volatile LONG *)p, (LONG)v);
#else
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
#endif
}

// Quirk(atomics): suffix `_rel` performs a relaxed load (ReadNoFence64 on MSVC x64/ARM64, __ATOMIC_RELAXED on GCC/Clang), not a release load. Used at lines 344, 382, and 2102 for the caller's own cursor; cross-thread visibility depends on pairing with k_cap_load_u64_acq and k_cap_store_u64_rel. Cost: callers expecting acquire or release ordering from the `_rel` name can introduce data races on ARM64 or reordered cursor reads.
static inline uint64_t k_cap_load_u64_rel(const volatile uint64_t *p) {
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

static inline uint64_t k_cap_load_u64_acq(const volatile uint64_t *p) {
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

static inline void k_cap_store_u64_rel(volatile uint64_t *p, uint64_t v) {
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

static inline void k_cap_add_u64_rel(volatile uint64_t *p, uint64_t delta) {
    if (delta == 0u) {
        return;
    }
#if defined(_MSC_VER) && !defined(__clang__)
    (void)_InterlockedExchangeAdd64((volatile LONG64 *)p, (LONG64)delta);
#else
    (void)__atomic_fetch_add(p, delta, __ATOMIC_RELEASE);
#endif
}

static void k_cap_secure_zero(void *ptr, size_t nbytes) {
    if (!ptr || nbytes == 0u) {
        return;
    }
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    for (size_t i = 0; i < nbytes; i++) {
        p[i] = 0u;
    }
}

static inline float k_cap_sanitize_f32(float x) {
    uint32_t bits = 0u;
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

static uint32_t k_cap_round_pow2_frames(uint32_t min_frames) {
    if (min_frames == 0u || min_frames > KOMETA_CAP_RING_MAX_FRAMES) {
        return 0u;
    }
    uint32_t cap = KOMETA_CAP_RING_MIN_FRAMES;
    while (cap < min_frames) {
        cap <<= 1;
    }
    return cap;
}

typedef struct {
    int      active;
    uint32_t generation;
    int32_t  mode;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t capacity_frames;
    uint32_t mask;
    uint32_t target_pid;
    float   *samples;

    char     device_id[KOMETA_CAP_DEVICE_ID_CAP + 1u];
    uint8_t  device_id_len;

    // Defense(abi): isolate write_cursor and read_cursor on separate 128-byte aligned regions to avoid false sharing between capture producer and reader threads. Cost: cache-line ping-pong degrades real-time capture latency and increases underrun risk.
    KOMETA_CAP_ALIGN_CACHE volatile uint64_t write_cursor;
    uint8_t pad_w[KOMETA_CAP_CACHE_LINE - sizeof(uint64_t)];

    KOMETA_CAP_ALIGN_CACHE volatile uint64_t read_cursor;
    uint8_t pad_r[KOMETA_CAP_CACHE_LINE - sizeof(uint64_t)];

    volatile uint64_t overflow_frames;
    volatile uint64_t underrun_frames;
    volatile uint32_t stop_flag;
    volatile uint32_t flush_req;
    volatile uint32_t flush_ack;

#ifdef _WIN32
    HMODULE           ole32_lib;
    HMODULE           mmdevapi_lib;
    HMODULE           avrt_lib;
    // Defense(lifetime): resolve COM entry points dynamically via function pointers stored per slot so zero link-time Windows SDK imports are required. Cost: missing DLLs or pre-20348 Windows builds fail to load the binary at process startup.
    HRESULT (WINAPI *CoInitializeEx)(void *pvReserved, DWORD dwCoInit);
    void    (WINAPI *CoUninitialize)(void);
    HRESULT (WINAPI *CoCreateInstance)(
        const void *rclsid, void *pUnkOuter, DWORD dwClsCtx, const void *riid, void **ppv
    );
    void    (WINAPI *CoTaskMemFree)(void *pv);
    HRESULT (WINAPI *ActivateAudioInterfaceAsync)(
        LPCWSTR deviceInterfacePath,
        const void *riid,
        void *activationParams,
        void *completionHandler,
        void **activationOperation
    );
    HANDLE  (WINAPI *AvSetMmThreadCharacteristicsW)(LPCWSTR TaskName, DWORD *TaskIndex);
    BOOL    (WINAPI *AvRevertMmThreadCharacteristics)(HANDLE AvrtHandle);

    HANDLE            wasapi_event;
    HANDLE            wake_event;
    HANDLE            flush_done_event;
    HANDLE            init_done_event;
    HANDLE            thread;
    volatile uint32_t init_status;
#elif defined(__linux__)
    void     *pa_lib;
    void     *pa_handle;
    int     (*pa_read)(void *s, void *data, size_t bytes, int *err);
    int     (*pa_flush)(void *s, int *err);
    void    (*pa_free)(void *s);
    pthread_t thread;
    int       thread_started;
#elif defined(__APPLE__)
    void     *at_lib;
    void     *aq_ref;
    void     *aq_bufs[4];
    int32_t (*aq_dispose)(void *inAQ, uint8_t inImmediate);
    int32_t (*aq_stop)(void *inAQ, uint8_t inImmediate);
    int32_t (*aq_enqueue)(void *inAQ, void *inBuffer, uint32_t inNumPacketDescs, const void *inPacketDescs);
#endif
} KometaCaptureSlot;

static KometaCaptureSlot g_cap_slots[KOMETA_CAP_MAX_SLOTS];
static uint32_t          g_cap_gen[KOMETA_CAP_MAX_SLOTS];

#ifdef _WIN32
// Defense(concurrency): initialize g_cap_table_mu lazily via InitOnceExecuteOnce on Windows and serialize slot lookup/open/close with g_cap_table_mu across threads. Cost: concurrent open and close calls corrupt g_cap_slots or reuse active capture handles prematurely.
static INIT_ONCE        g_cap_mu_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_cap_table_mu;

static BOOL CALLBACK k_cap_init_mu(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&g_cap_table_mu);
    return TRUE;
}

static void k_cap_lock(void) {
    InitOnceExecuteOnce(&g_cap_mu_once, k_cap_init_mu, NULL, NULL);
    EnterCriticalSection(&g_cap_table_mu);
}

static void k_cap_unlock(void) {
    LeaveCriticalSection(&g_cap_table_mu);
}
#else
static pthread_mutex_t g_cap_table_mu = PTHREAD_MUTEX_INITIALIZER;

static void k_cap_lock(void) {
    pthread_mutex_lock(&g_cap_table_mu);
}

static void k_cap_unlock(void) {
    pthread_mutex_unlock(&g_cap_table_mu);
}
#endif

static uint64_t k_cap_make_handle(uint32_t idx, uint32_t gen) {
    return (((uint64_t)gen) << 32) | (uint64_t)(idx + 1u);
}

static KometaCaptureSlot *k_cap_lookup_locked(uint64_t handle) {
    if (handle == 0u) {
        return NULL;
    }
    uint32_t low = (uint32_t)(handle & 0xFFFFFFFFu);
    uint32_t gen = (uint32_t)(handle >> 32);
    if (low == 0u || low > KOMETA_CAP_MAX_SLOTS || gen == 0u) {
        return NULL;
    }
    KometaCaptureSlot *slot = &g_cap_slots[low - 1u];
    if (!slot->active || slot->generation != gen) {
        return NULL;
    }
    return slot;
}

#ifdef _WIN32
static void k_cap_ring_push_silence(KometaCaptureSlot *slot, uint32_t frames) {
    if (!slot || !slot->samples || frames == 0u) {
        return;
    }
    uint64_t w = k_cap_load_u64_rel(&slot->write_cursor);
    uint64_t r = k_cap_load_u64_acq(&slot->read_cursor);
    uint64_t cap = (uint64_t)slot->capacity_frames;
    uint64_t used = (w >= r) ? (w - r) : cap;
    uint64_t avail = (used < cap) ? (cap - used) : 0u;
    uint32_t to_write = ((uint64_t)frames < avail) ? frames : (uint32_t)avail;
    if (frames > to_write) {
        k_cap_add_u64_rel(&slot->overflow_frames, (uint64_t)(frames - to_write));
    }
    if (to_write == 0u) {
        return;
    }
    uint32_t start_slot = (uint32_t)(w & (uint64_t)slot->mask);
    uint32_t first_frames = (to_write <= (slot->capacity_frames - start_slot))
                                ? to_write
                                : (slot->capacity_frames - start_slot);
    uint32_t second_frames = to_write - first_frames;
    size_t ch = (size_t)slot->channels;
    if (first_frames > 0u) {
        memset(slot->samples + (size_t)start_slot * ch, 0, (size_t)first_frames * ch * sizeof(float));
    }
    if (second_frames > 0u) {
        memset(slot->samples, 0, (size_t)second_frames * ch * sizeof(float));
    }
    k_cap_store_u64_rel(&slot->write_cursor, w + (uint64_t)to_write);
}
#endif

static void k_cap_ring_push_converted(
    KometaCaptureSlot *slot,
    const uint8_t     *src_bytes,
    uint32_t           frames,
    int                is_float,
    uint32_t           src_ch
) {
    if (!slot || !slot->samples || !src_bytes || frames == 0u || src_ch == 0u) {
        return;
    }
    uint64_t w = k_cap_load_u64_rel(&slot->write_cursor);
    uint64_t r = k_cap_load_u64_acq(&slot->read_cursor);
    uint64_t cap = (uint64_t)slot->capacity_frames;
    uint64_t used = (w >= r) ? (w - r) : cap;
    uint64_t avail = (used < cap) ? (cap - used) : 0u;
    uint32_t to_write = ((uint64_t)frames < avail) ? frames : (uint32_t)avail;
    if (frames > to_write) {
        k_cap_add_u64_rel(&slot->overflow_frames, (uint64_t)(frames - to_write));
    }
    if (to_write == 0u) {
        return;
    }

    uint32_t start_slot = (uint32_t)(w & (uint64_t)slot->mask);
    if (is_float) {
        const float *in_f = (const float *)src_bytes;
        for (uint32_t i = 0; i < to_write; i++) {
            uint32_t dst_idx = (start_slot + i) & slot->mask;
            size_t in_off = (size_t)i * (size_t)src_ch;
            float l = k_cap_sanitize_f32(in_f[in_off]);
            float r_ch = (src_ch >= 2u) ? k_cap_sanitize_f32(in_f[in_off + 1u]) : l;
            slot->samples[(size_t)dst_idx * 2u] = l;
            slot->samples[(size_t)dst_idx * 2u + 1u] = r_ch;
        }
    } else {
        const int16_t *in_i = (const int16_t *)src_bytes;
        const float scale = 1.0f / 32768.0f;
        for (uint32_t i = 0; i < to_write; i++) {
            uint32_t dst_idx = (start_slot + i) & slot->mask;
            size_t in_off = (size_t)i * (size_t)src_ch;
            float l = k_cap_sanitize_f32((float)in_i[in_off] * scale);
            float r_ch = (src_ch >= 2u) ? k_cap_sanitize_f32((float)in_i[in_off + 1u] * scale) : l;
            slot->samples[(size_t)dst_idx * 2u] = l;
            slot->samples[(size_t)dst_idx * 2u + 1u] = r_ch;
        }
    }
    k_cap_store_u64_rel(&slot->write_cursor, w + (uint64_t)to_write);
}

#ifndef _WIN32
static inline void k_cap_clear_ring_cursors(KometaCaptureSlot *slot) {
    uint64_t w = k_cap_load_u64_acq(&slot->write_cursor);
    k_cap_store_u64_rel(&slot->read_cursor, w);
}
#endif

// ============================================================================
// Windows dynamic COM definitions & device enumeration (ole32.dll)
// ============================================================================

#ifdef _WIN32

#define KOMETA_CAP_CLSCTX_ALL                0x17u
#define KOMETA_CAP_DEVICE_STATE_ACTIVE       0x1u
#define KOMETA_CAP_ERENDER                   0u
#define KOMETA_CAP_ECAPTURE                  1u
#define KOMETA_CAP_EMULTIMEDIA               1u
#define KOMETA_CAP_SHAREMODE_SHARED          0u
#define KOMETA_CAP_WAVE_FORMAT_PCM           1u
#define KOMETA_CAP_WAVE_FORMAT_FLOAT         3u
#define KOMETA_CAP_WAVE_FORMAT_EXT           0xFFFEu
#define KOMETA_CAP_FLAG_LOOPBACK             0x00020000u
#define KOMETA_CAP_FLAG_EVENTCALLBACK        0x00040000u
#define KOMETA_CAP_FLAG_SRC_DEFAULT_QUAL     0x08000000u
#define KOMETA_CAP_FLAG_AUTOCONVERTPCM       0x80000000u
#define KOMETA_CAP_BUF_SILENT                0x2u
#define KOMETA_CAP_E_DEVICE_INVALIDATED      0x88890004u
#define KOMETA_CAP_RPC_E_CHANGED_MODE        0x80010106u

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} KometaCapGuid;

_Static_assert(sizeof(KometaCapGuid) == 16, "KometaCapGuid must be 16 bytes");

typedef struct {
    KometaCapGuid fmtid;
    uint32_t      pid;
} KometaCapPropKey;

_Static_assert(sizeof(KometaCapPropKey) == 20, "PROPERTYKEY must be 20 bytes");

typedef struct {
    uint32_t cbSize;
    uint8_t *pBlobData;
} KometaCapBlob;

typedef struct {
    uint16_t vt;
    uint16_t wReserved1;
    uint16_t wReserved2;
    uint16_t wReserved3;
    union {
        wchar_t      *pwszVal;
        KometaCapBlob blob;
        void         *ptr_pair[2];
    } u;
} KometaCapPropVariant;

#if defined(_WIN64)
_Static_assert(sizeof(KometaCapPropVariant) == 24, "PROPVARIANT x64 ABI must be 24 bytes");
_Static_assert(offsetof(KometaCapPropVariant, u) == 8, "PROPVARIANT.u offset must be 8");
_Static_assert(offsetof(KometaCapBlob, pBlobData) == 8, "BLOB.pBlobData x64 offset must be 8");
#else
_Static_assert(sizeof(KometaCapPropVariant) == 16, "PROPVARIANT x86 ABI must be 16 bytes");
_Static_assert(offsetof(KometaCapPropVariant, u) == 8, "PROPVARIANT.u offset must be 8");
_Static_assert(offsetof(KometaCapBlob, pBlobData) == 4, "BLOB.pBlobData x86 offset must be 4");
#endif

#pragma pack(push, 1)
typedef struct {
    uint16_t wFormatTag;
    uint16_t nChannels;
    uint32_t nSamplesPerSec;
    uint32_t nAvgBytesPerSec;
    uint16_t nBlockAlign;
    uint16_t wBitsPerSample;
    uint16_t cbSize;
} KometaCapWaveFormatEx;

typedef struct {
    KometaCapWaveFormatEx Format;
    uint16_t              wValidBitsPerSample;
    uint32_t              dwChannelMask;
    KometaCapGuid         SubFormat;
} KometaCapWaveFormatExtensible;
#pragma pack(pop)

_Static_assert(sizeof(KometaCapWaveFormatEx) == 18, "WAVEFORMATEX ABI must be 18 bytes");
_Static_assert(sizeof(KometaCapWaveFormatExtensible) == 40, "WAVEFORMATEXTENSIBLE ABI must be 40 bytes");

typedef struct {
    uint32_t targetProcessId;
    uint32_t processLoopbackMode;
} KometaCapProcessLoopbackParams;

typedef struct {
    uint32_t                       ActivationType;
    KometaCapProcessLoopbackParams ProcessLoopbackParams;
} KometaCapActivationParams;

_Static_assert(sizeof(KometaCapActivationParams) == 12, "AUDIOCLIENT_ACTIVATION_PARAMS must be 12 bytes");

typedef struct {
    HRESULT (WINAPI *QueryInterface)(void *This, const KometaCapGuid *riid, void **ppv);
    ULONG   (WINAPI *AddRef)(void *This);
    ULONG   (WINAPI *Release)(void *This);
} KometaCapUnknownVtbl;

typedef struct {
    const KometaCapUnknownVtbl *lpVtbl;
} KometaCapUnknown;

typedef struct {
    KometaCapUnknownVtbl unk;
    HRESULT (WINAPI *EnumAudioEndpoints)(void *This, uint32_t dataFlow, uint32_t dwStateMask, void **ppDevices);
    HRESULT (WINAPI *GetDefaultAudioEndpoint)(void *This, uint32_t dataFlow, uint32_t role, void **ppEndpoint);
    HRESULT (WINAPI *GetDevice)(void *This, const wchar_t *pwstrId, void **ppDevice);
} KometaCapMMDeviceEnumeratorVtbl;

typedef struct {
    const KometaCapMMDeviceEnumeratorVtbl *lpVtbl;
} KometaCapMMDeviceEnumerator;

typedef struct {
    KometaCapUnknownVtbl unk;
    HRESULT (WINAPI *GetCount)(void *This, uint32_t *pcDevices);
    HRESULT (WINAPI *Item)(void *This, uint32_t nDevice, void **ppDevice);
} KometaCapMMDeviceCollectionVtbl;

typedef struct {
    const KometaCapMMDeviceCollectionVtbl *lpVtbl;
} KometaCapMMDeviceCollection;

typedef struct {
    KometaCapUnknownVtbl unk;
    HRESULT (WINAPI *Activate)(void *This, const KometaCapGuid *iid, uint32_t dwClsCtx, void *pActivationParams, void **ppv);
    HRESULT (WINAPI *OpenPropertyStore)(void *This, uint32_t stgmAccess, void **ppProperties);
    HRESULT (WINAPI *GetId)(void *This, wchar_t **ppstrId);
} KometaCapMMDeviceVtbl;

typedef struct {
    const KometaCapMMDeviceVtbl *lpVtbl;
} KometaCapMMDevice;

typedef struct {
    KometaCapUnknownVtbl unk;
    HRESULT (WINAPI *GetDataFlow)(void *This, uint32_t *pDataFlow);
} KometaCapMMEndpointVtbl;

typedef struct {
    const KometaCapMMEndpointVtbl *lpVtbl;
} KometaCapMMEndpoint;

typedef struct {
    KometaCapUnknownVtbl unk;
    HRESULT (WINAPI *GetCount)(void *This, uint32_t *cProps);
    HRESULT (WINAPI *GetAt)(void *This, uint32_t iProp, KometaCapPropKey *pkey);
    HRESULT (WINAPI *GetValue)(void *This, const KometaCapPropKey *key, KometaCapPropVariant *pv);
} KometaCapPropertyStoreVtbl;

typedef struct {
    const KometaCapPropertyStoreVtbl *lpVtbl;
} KometaCapPropertyStore;

typedef struct {
    KometaCapUnknownVtbl unk;
    HRESULT (WINAPI *Initialize)(
        void                        *This,
        uint32_t                     ShareMode,
        uint32_t                     StreamFlags,
        int64_t                      hnsBufferDuration,
        int64_t                      hnsPeriodicity,
        const KometaCapWaveFormatEx *pFormat,
        const KometaCapGuid         *AudioSessionGuid
    );
    HRESULT (WINAPI *GetBufferSize)(void *This, uint32_t *pNumBufferFrames);
    HRESULT (WINAPI *GetStreamLatency)(void *This, int64_t *phnsLatency);
    HRESULT (WINAPI *GetCurrentPadding)(void *This, uint32_t *pNumPaddingFrames);
    HRESULT (WINAPI *IsFormatSupported)(
        void                        *This,
        uint32_t                     ShareMode,
        const KometaCapWaveFormatEx *pFormat,
        KometaCapWaveFormatEx      **ppClosestMatch
    );
    HRESULT (WINAPI *GetMixFormat)(void *This, KometaCapWaveFormatEx **ppDeviceFormat);
    HRESULT (WINAPI *GetDevicePeriod)(void *This, int64_t *phnsDefaultDevicePeriod, int64_t *phnsMinimumDevicePeriod);
    HRESULT (WINAPI *Start)(void *This);
    HRESULT (WINAPI *Stop)(void *This);
    HRESULT (WINAPI *Reset)(void *This);
    HRESULT (WINAPI *SetEventHandle)(void *This, HANDLE eventHandle);
    HRESULT (WINAPI *GetService)(void *This, const KometaCapGuid *riid, void **ppv);
} KometaCapAudioClientVtbl;

typedef struct {
    const KometaCapAudioClientVtbl *lpVtbl;
} KometaCapAudioClient;

typedef struct {
    KometaCapUnknownVtbl unk;
    HRESULT (WINAPI *GetBuffer)(
        void     *This,
        uint8_t **ppData,
        uint32_t *pNumFramesToRead,
        DWORD    *pdwFlags,
        uint64_t *pu64DevicePosition,
        uint64_t *pu64QPCPosition
    );
    HRESULT (WINAPI *ReleaseBuffer)(void *This, uint32_t NumFramesRead);
    HRESULT (WINAPI *GetNextPacketSize)(void *This, uint32_t *pNumFramesInNextPacket);
} KometaCapAudioCaptureClientVtbl;

typedef struct {
    const KometaCapAudioCaptureClientVtbl *lpVtbl;
} KometaCapAudioCaptureClient;

typedef struct {
    KometaCapUnknownVtbl unk;
    HRESULT (WINAPI *GetActivateResult)(void *This, HRESULT *activateResult, void **activatedInterface);
} KometaCapActivateAsyncOpVtbl;

typedef struct {
    const KometaCapActivateAsyncOpVtbl *lpVtbl;
} KometaCapActivateAsyncOp;

typedef struct {
    KometaCapUnknownVtbl unk;
    HRESULT (WINAPI *ActivateCompleted)(void *This, void *activateOperation);
} KometaCapActivateHandlerVtbl;

static const KometaCapGuid KOMETA_CAP_CLSID_MMDEVICE_ENUM = {
    0xbcde0395u, 0xe52fu, 0x467cu, { 0x8eu, 0x3du, 0xc4u, 0x57u, 0x92u, 0x91u, 0x69u, 0x2eu }
};
static const KometaCapGuid KOMETA_CAP_IID_IMMDEVICE_ENUM = {
    0xa95664d2u, 0x9614u, 0x4f35u, { 0xa7u, 0x46u, 0xdeu, 0x8du, 0xb6u, 0x36u, 0x17u, 0xe6u }
};
static const KometaCapGuid KOMETA_CAP_IID_IMMENDPOINT = {
    0x1be09788u, 0x6894u, 0x4089u, { 0x85u, 0x86u, 0x9au, 0x2au, 0x6cu, 0x26u, 0x5au, 0xc5u }
};
static const KometaCapGuid KOMETA_CAP_IID_IAUDIO_CLIENT = {
    0x1cb9ad4cu, 0xdbfau, 0x4c32u, { 0xb1u, 0x78u, 0xc2u, 0xf5u, 0x68u, 0xa7u, 0x03u, 0xb2u }
};
static const KometaCapGuid KOMETA_CAP_IID_IAUDIO_CAPTURE_CLIENT = {
    0xc8adbd64u, 0xe71eu, 0x48a0u, { 0xa4u, 0xdeu, 0x18u, 0x5cu, 0x39u, 0x5cu, 0xd3u, 0x17u }
};
static const KometaCapGuid KOMETA_CAP_IID_IACTIVATE_HANDLER = {
    0x41d949abu, 0x9862u, 0x444au, { 0x80u, 0xf6u, 0xc2u, 0x61u, 0x33u, 0x4du, 0xa5u, 0xebu }
};
static const KometaCapGuid KOMETA_CAP_IID_IAGILE_OBJECT = {
    0x94ea2b94u, 0xe9ccu, 0x49e0u, { 0xc0u, 0xffu, 0xeeu, 0x64u, 0xcau, 0x8fu, 0x5bu, 0x90u }
};
static const KometaCapGuid KOMETA_CAP_IID_IUNKNOWN = {
    0x00000000u, 0x0000u, 0x0000u, { 0xc0u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x46u }
};
static const KometaCapGuid KOMETA_CAP_SUBTYPE_IEEE_FLOAT = {
    0x00000003u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xaau, 0x00u, 0x38u, 0x9bu, 0x71u }
};
static const KometaCapGuid KOMETA_CAP_SUBTYPE_PCM = {
    0x00000001u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xaau, 0x00u, 0x38u, 0x9bu, 0x71u }
};
static const KometaCapPropKey KOMETA_CAP_PKEY_FRIENDLY_NAME = {
    { 0xa45c254eu, 0xdf1cu, 0x4efdu, { 0x80u, 0x20u, 0x67u, 0xd1u, 0x46u, 0xa8u, 0x50u, 0xe0u } },
    14u
};

static int k_cap_load_sym(HMODULE lib, void *fn_out, const char *name) {
    FARPROC raw = GetProcAddress(lib, name);
    if (!raw) {
        return 0;
    }
    _Static_assert(sizeof(FARPROC) == sizeof(void *), "FARPROC size mismatch");
    memcpy(fn_out, &raw, sizeof(raw));
    return 1;
}

static uint8_t k_cap_utf8_copy_wstr(const wchar_t *wstr, uint8_t *dst, uint8_t max_bytes) {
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

static wchar_t *k_cap_get_default_id(
    KometaCapMMDeviceEnumerator *dev_enum,
    uint32_t                     flow
) {
    void *dev_raw = NULL;
    if (dev_enum->lpVtbl->GetDefaultAudioEndpoint(dev_enum, flow, KOMETA_CAP_EMULTIMEDIA, &dev_raw) < 0 ||
        !dev_raw) {
        return NULL;
    }
    KometaCapMMDevice *dev = (KometaCapMMDevice *)dev_raw;
    wchar_t *id_w = NULL;
    if (dev->lpVtbl->GetId(dev, &id_w) < 0) {
        id_w = NULL;
    }
    dev->lpVtbl->unk.Release(dev_raw);
    return id_w;
}

int64_t goose_audio_enum_devices(int32_t flow, KometaAudioDeviceEntry *out, int64_t cap) {
    if (!out || cap <= 0 || flow < 0 || flow > 2) {
        return 0;
    }

    HMODULE ole = LoadLibraryW(L"ole32.dll");
    if (!ole) {
        return 0;
    }
    HRESULT (WINAPI *pCoInitializeEx)(void *, DWORD) = NULL;
    void    (WINAPI *pCoUninitialize)(void) = NULL;
    HRESULT (WINAPI *pCoCreateInstance)(const void *, void *, DWORD, const void *, void **) = NULL;
    void    (WINAPI *pCoTaskMemFree)(void *) = NULL;
    HRESULT (WINAPI *pPropVariantClear)(KometaCapPropVariant *) = NULL;
    if (!k_cap_load_sym(ole, &pCoInitializeEx, "CoInitializeEx") ||
        !k_cap_load_sym(ole, &pCoUninitialize, "CoUninitialize") ||
        !k_cap_load_sym(ole, &pCoCreateInstance, "CoCreateInstance") ||
        !k_cap_load_sym(ole, &pCoTaskMemFree, "CoTaskMemFree")) {
        FreeLibrary(ole);
        return 0;
    }
    (void)k_cap_load_sym(ole, &pPropVariantClear, "PropVariantClear");

    int did_coinit = 0;
    int64_t written = 0;
    void *enum_raw = NULL;
    void *coll_raw = NULL;
    wchar_t *def_render_id = NULL;
    wchar_t *def_capture_id = NULL;

    HRESULT hr = pCoInitializeEx(NULL, 0u);
    if (hr == 0 || hr == 1) {
        did_coinit = 1;
    } else if ((uint32_t)hr != KOMETA_CAP_RPC_E_CHANGED_MODE) {
        goto done;
    }

    hr = pCoCreateInstance(
        &KOMETA_CAP_CLSID_MMDEVICE_ENUM,
        NULL,
        KOMETA_CAP_CLSCTX_ALL,
        &KOMETA_CAP_IID_IMMDEVICE_ENUM,
        &enum_raw
    );
    if (hr < 0 || !enum_raw) {
        goto done;
    }
    KometaCapMMDeviceEnumerator *dev_enum = (KometaCapMMDeviceEnumerator *)enum_raw;
    if (flow == 0 || flow == 2) {
        def_render_id = k_cap_get_default_id(dev_enum, KOMETA_CAP_ERENDER);
    }
    if (flow == 1 || flow == 2) {
        def_capture_id = k_cap_get_default_id(dev_enum, KOMETA_CAP_ECAPTURE);
    }

    hr = dev_enum->lpVtbl->EnumAudioEndpoints(
        dev_enum, (uint32_t)flow, KOMETA_CAP_DEVICE_STATE_ACTIVE, &coll_raw
    );
    if (hr < 0 || !coll_raw) {
        goto done;
    }
    KometaCapMMDeviceCollection *coll = (KometaCapMMDeviceCollection *)coll_raw;

    uint32_t count = 0u;
    if (coll->lpVtbl->GetCount(coll, &count) < 0) {
        goto done;
    }

    for (uint32_t i = 0u; i < count && written < cap; i++) {
        void *dev_raw = NULL;
        if (coll->lpVtbl->Item(coll, i, &dev_raw) < 0 || !dev_raw) {
            continue;
        }
        KometaCapMMDevice *dev = (KometaCapMMDevice *)dev_raw;
        KometaAudioDeviceEntry entry;
        memset(&entry, 0, sizeof(entry));

        uint32_t df = (uint32_t)flow;
        if (flow == 2) {
            void *ep_raw = NULL;
            if (dev->lpVtbl->unk.QueryInterface(dev_raw, &KOMETA_CAP_IID_IMMENDPOINT, &ep_raw) >= 0 &&
                ep_raw) {
                (void)((KometaCapMMEndpoint *)ep_raw)->lpVtbl->GetDataFlow(ep_raw, &df);
                ((KometaCapMMEndpoint *)ep_raw)->lpVtbl->unk.Release(ep_raw);
            } else {
                df = KOMETA_CAP_ERENDER;
            }
        }
        entry.flow = (uint8_t)(df == KOMETA_CAP_ECAPTURE ? 1u : 0u);

        wchar_t *id_w = NULL;
        if (dev->lpVtbl->GetId(dev, &id_w) >= 0 && id_w) {
            entry.id_len = k_cap_utf8_copy_wstr(id_w, entry.id, (uint8_t)KOMETA_CAP_DEVICE_ID_CAP);
            const wchar_t *cmp_def = (entry.flow == 1u) ? def_capture_id : def_render_id;
            if (cmp_def && wcscmp(id_w, cmp_def) == 0) {
                entry.is_default = 1u;
            }
            pCoTaskMemFree(id_w);
        }

        void *props_raw = NULL;
        if (dev->lpVtbl->OpenPropertyStore(dev, 0u, &props_raw) >= 0 && props_raw) {
            KometaCapPropertyStore *props = (KometaCapPropertyStore *)props_raw;
            KometaCapPropVariant pv;
            memset(&pv, 0, sizeof(pv));
            if (props->lpVtbl->GetValue(props, &KOMETA_CAP_PKEY_FRIENDLY_NAME, &pv) >= 0) {
                if (pv.vt == 31u && pv.u.pwszVal) {
                    entry.name_len = k_cap_utf8_copy_wstr(
                        pv.u.pwszVal, entry.name, (uint8_t)KOMETA_CAP_DEVICE_ID_CAP
                    );
                }
                if (pPropVariantClear) {
                    (void)pPropVariantClear(&pv);
                } else if (pv.vt == 31u && pv.u.pwszVal) {
                    pCoTaskMemFree(pv.u.pwszVal);
                }
            }
            props->lpVtbl->unk.Release(props_raw);
        }
        if (entry.name_len == 0u && entry.id_len > 0u) {
            memcpy(entry.name, entry.id, entry.id_len);
            entry.name_len = entry.id_len;
        }
        dev->lpVtbl->unk.Release(dev_raw);
        if (entry.id_len > 0u) {
            out[written++] = entry;
        }
    }

done:
    if (coll_raw) {
        ((KometaCapMMDeviceCollection *)coll_raw)->lpVtbl->unk.Release(coll_raw);
    }
    if (def_render_id) {
        pCoTaskMemFree(def_render_id);
    }
    if (def_capture_id) {
        pCoTaskMemFree(def_capture_id);
    }
    if (enum_raw) {
        ((KometaCapMMDeviceEnumerator *)enum_raw)->lpVtbl->unk.Release(enum_raw);
    }
    if (did_coinit) {
        pCoUninitialize();
    }
    FreeLibrary(ole);
    return written;
}

typedef struct {
    const KometaCapActivateHandlerVtbl *lpVtbl;
    volatile LONG                       ref_count;
    HANDLE                              done_event;
    HRESULT                             activate_hr;
    void                               *audio_client;
} KometaCapActivateHandler;

static int k_cap_guid_eq(const KometaCapGuid *a, const KometaCapGuid *b) {
    return memcmp(a, b, sizeof(KometaCapGuid)) == 0;
}

static ULONG WINAPI k_cap_act_addref(void *This) {
    KometaCapActivateHandler *h = (KometaCapActivateHandler *)This;
    return (ULONG)InterlockedIncrement(&h->ref_count);
}

static ULONG WINAPI k_cap_act_release(void *This) {
    KometaCapActivateHandler *h = (KometaCapActivateHandler *)This;
    LONG r = InterlockedDecrement(&h->ref_count);
    if (r == 0) {
        if (h->audio_client) {
            ((KometaCapUnknown *)h->audio_client)->lpVtbl->Release(h->audio_client);
            h->audio_client = NULL;
        }
        if (h->done_event) {
            CloseHandle(h->done_event);
            h->done_event = NULL;
        }
        free(h);
    }
    return (ULONG)r;
}

static HRESULT WINAPI k_cap_act_qi(void *This, const KometaCapGuid *riid, void **ppv) {
    if (!ppv) {
        return (HRESULT)0x80004003L;
    }
    *ppv = NULL;
    if (!riid) {
        return (HRESULT)0x80070057L;
    }
    if (k_cap_guid_eq(riid, &KOMETA_CAP_IID_IUNKNOWN) ||
        k_cap_guid_eq(riid, &KOMETA_CAP_IID_IACTIVATE_HANDLER) ||
        k_cap_guid_eq(riid, &KOMETA_CAP_IID_IAGILE_OBJECT)) {
        *ppv = This;
        (void)k_cap_act_addref(This);
        return 0;
    }
    return (HRESULT)0x80004002L;
}

static HRESULT WINAPI k_cap_act_completed(void *This, void *op_raw) {
    KometaCapActivateHandler *h = (KometaCapActivateHandler *)This;
    HRESULT act_hr = (HRESULT)0x80004005L;
    void *iface_raw = NULL;
    if (op_raw) {
        KometaCapActivateAsyncOp *op = (KometaCapActivateAsyncOp *)op_raw;
        HRESULT call_hr = op->lpVtbl->GetActivateResult(op, &act_hr, &iface_raw);
        if (call_hr < 0) {
            act_hr = call_hr;
            iface_raw = NULL;
        }
    }
    h->activate_hr = act_hr;
    h->audio_client = iface_raw;
    if (h->done_event) {
        SetEvent(h->done_event);
    }
    return 0;
}

static const KometaCapActivateHandlerVtbl KOMETA_CAP_ACTIVATE_VTBL = {
    { k_cap_act_qi, k_cap_act_addref, k_cap_act_release },
    k_cap_act_completed
};

static void k_cap_fill_wfxe_48k_2ch_f32(KometaCapWaveFormatExtensible *wfxe) {
    memset(wfxe, 0, sizeof(*wfxe));
    wfxe->Format.wFormatTag = (uint16_t)KOMETA_CAP_WAVE_FORMAT_EXT;
    wfxe->Format.nChannels = (uint16_t)KOMETA_CAP_CHANNELS;
    wfxe->Format.nSamplesPerSec = KOMETA_CAP_SAMPLE_RATE;
    wfxe->Format.wBitsPerSample = 32u;
    wfxe->Format.nBlockAlign = (uint16_t)(KOMETA_CAP_CHANNELS * 4u);
    wfxe->Format.nAvgBytesPerSec = KOMETA_CAP_SAMPLE_RATE * (uint32_t)wfxe->Format.nBlockAlign;
    wfxe->Format.cbSize = 22u;
    wfxe->wValidBitsPerSample = 32u;
    wfxe->dwChannelMask = 0x3u;
    wfxe->SubFormat = KOMETA_CAP_SUBTYPE_IEEE_FLOAT;
}

static int k_cap_is_unsupported_hr(HRESULT hr) {
    uint32_t u = (uint32_t)hr;
    return u == 0x80004001u /* E_NOTIMPL */ ||
           u == 0x80004002u /* E_NOINTERFACE */ ||
           u == 0x80070057u /* E_INVALIDARG */ ||
           u == 0x80070032u /* ERROR_NOT_SUPPORTED */ ||
           u == 0x80070490u /* ERROR_NOT_FOUND */;
}

static void *k_cap_init_endpoint(
    KometaCaptureSlot *slot,
    int               *out_is_float,
    uint32_t          *out_src_ch,
    uint32_t          *out_status
) {
    *out_is_float = 1;
    *out_src_ch = KOMETA_CAP_CHANNELS;
    *out_status = KOMETA_CAP_STATUS_INIT_FAILED;

    if (goose_audio_is_active_render_device(slot->device_id)) {
        *out_status = KOMETA_CAP_STATUS_FEEDBACK_BLOCKED;
        return NULL;
    }

    void *enum_raw = NULL;
    void *dev_raw = NULL;
    void *client_raw = NULL;

    HRESULT hr = slot->CoCreateInstance(
        &KOMETA_CAP_CLSID_MMDEVICE_ENUM,
        NULL,
        KOMETA_CAP_CLSCTX_ALL,
        &KOMETA_CAP_IID_IMMDEVICE_ENUM,
        &enum_raw
    );
    if (hr < 0 || !enum_raw) {
        goto fail;
    }
    KometaCapMMDeviceEnumerator *dev_enum = (KometaCapMMDeviceEnumerator *)enum_raw;

    wchar_t id_w[256];
    int wlen = MultiByteToWideChar(CP_UTF8, 0x00000008u, slot->device_id, -1, id_w, 256);
    if (wlen <= 1) {
        *out_status = KOMETA_CAP_STATUS_INVALID_CONFIG;
        goto fail;
    }

    hr = dev_enum->lpVtbl->GetDevice(dev_enum, id_w, &dev_raw);
    if (hr < 0 || !dev_raw) {
        *out_status = KOMETA_CAP_STATUS_DEVICE_NOT_FOUND;
        goto fail;
    }
    KometaCapMMDevice *dev = (KometaCapMMDevice *)dev_raw;

    wchar_t *real_id_w = NULL;
    if (dev->lpVtbl->GetId(dev, &real_id_w) >= 0 && real_id_w) {
        char real_utf8[KOMETA_CAP_DEVICE_ID_CAP + 1u];
        uint8_t real_len = k_cap_utf8_copy_wstr(
            real_id_w, (uint8_t *)real_utf8, (uint8_t)KOMETA_CAP_DEVICE_ID_CAP
        );
        real_utf8[real_len] = '\0';
        slot->CoTaskMemFree(real_id_w);
        if (goose_audio_is_active_render_device(real_utf8)) {
            *out_status = KOMETA_CAP_STATUS_FEEDBACK_BLOCKED;
            goto fail;
        }
    }

    void *ep_raw = NULL;
    if (dev->lpVtbl->unk.QueryInterface(dev_raw, &KOMETA_CAP_IID_IMMENDPOINT, &ep_raw) >= 0 && ep_raw) {
        uint32_t df = 0u;
        hr = ((KometaCapMMEndpoint *)ep_raw)->lpVtbl->GetDataFlow(ep_raw, &df);
        ((KometaCapMMEndpoint *)ep_raw)->lpVtbl->unk.Release(ep_raw);
        if (hr >= 0 && df != KOMETA_CAP_ECAPTURE) {
            *out_status = KOMETA_CAP_STATUS_FEEDBACK_BLOCKED;
            goto fail;
        }
    }

    hr = dev->lpVtbl->Activate(dev, &KOMETA_CAP_IID_IAUDIO_CLIENT, KOMETA_CAP_CLSCTX_ALL, NULL, &client_raw);
    if (hr < 0 || !client_raw) {
        goto fail;
    }
    KometaCapAudioClient *client = (KometaCapAudioClient *)client_raw;

    KometaCapWaveFormatExtensible wfxe;
    k_cap_fill_wfxe_48k_2ch_f32(&wfxe);
    uint32_t conv_flags = KOMETA_CAP_FLAG_EVENTCALLBACK |
                          KOMETA_CAP_FLAG_AUTOCONVERTPCM |
                          KOMETA_CAP_FLAG_SRC_DEFAULT_QUAL;
    hr = client->lpVtbl->Initialize(
        client, KOMETA_CAP_SHAREMODE_SHARED, conv_flags, 400000, 0, &wfxe.Format, NULL
    );
    if (hr < 0) {
        KometaCapWaveFormatEx wfx;
        memset(&wfx, 0, sizeof(wfx));
        wfx.wFormatTag = (uint16_t)KOMETA_CAP_WAVE_FORMAT_FLOAT;
        wfx.nChannels = (uint16_t)KOMETA_CAP_CHANNELS;
        wfx.nSamplesPerSec = KOMETA_CAP_SAMPLE_RATE;
        wfx.wBitsPerSample = 32u;
        wfx.nBlockAlign = (uint16_t)(KOMETA_CAP_CHANNELS * 4u);
        wfx.nAvgBytesPerSec = KOMETA_CAP_SAMPLE_RATE * (uint32_t)wfx.nBlockAlign;
        hr = client->lpVtbl->Initialize(
            client, KOMETA_CAP_SHAREMODE_SHARED, conv_flags, 400000, 0, &wfx, NULL
        );
    }
    if (hr < 0) {
        KometaCapWaveFormatEx wfx_pcm;
        memset(&wfx_pcm, 0, sizeof(wfx_pcm));
        wfx_pcm.wFormatTag = (uint16_t)KOMETA_CAP_WAVE_FORMAT_PCM;
        wfx_pcm.nChannels = (uint16_t)KOMETA_CAP_CHANNELS;
        wfx_pcm.nSamplesPerSec = KOMETA_CAP_SAMPLE_RATE;
        wfx_pcm.wBitsPerSample = 16u;
        wfx_pcm.nBlockAlign = (uint16_t)(KOMETA_CAP_CHANNELS * 2u);
        wfx_pcm.nAvgBytesPerSec = KOMETA_CAP_SAMPLE_RATE * (uint32_t)wfx_pcm.nBlockAlign;
        hr = client->lpVtbl->Initialize(
            client, KOMETA_CAP_SHAREMODE_SHARED, conv_flags, 400000, 0, &wfx_pcm, NULL
        );
        if (hr >= 0) {
            *out_is_float = 0;
        }
    }
    if (hr < 0) {
        KometaCapWaveFormatEx *mix_fmt = NULL;
        if (client->lpVtbl->GetMixFormat(client, &mix_fmt) >= 0 && mix_fmt) {
            int mix_ok = 0;
            int mix_float = 1;
            if (mix_fmt->nSamplesPerSec == KOMETA_CAP_SAMPLE_RATE && mix_fmt->nChannels >= 1u) {
                if (mix_fmt->wFormatTag == (uint16_t)KOMETA_CAP_WAVE_FORMAT_FLOAT &&
                    mix_fmt->wBitsPerSample == 32u) {
                    mix_ok = 1;
                    mix_float = 1;
                } else if (mix_fmt->wFormatTag == (uint16_t)KOMETA_CAP_WAVE_FORMAT_PCM &&
                           mix_fmt->wBitsPerSample == 16u) {
                    mix_ok = 1;
                    mix_float = 0;
                } else if (mix_fmt->wFormatTag == (uint16_t)KOMETA_CAP_WAVE_FORMAT_EXT &&
                           mix_fmt->cbSize >= 22u) {
                    const KometaCapWaveFormatExtensible *ext =
                        (const KometaCapWaveFormatExtensible *)mix_fmt;
                    if (mix_fmt->wBitsPerSample == 32u &&
                        k_cap_guid_eq(&ext->SubFormat, &KOMETA_CAP_SUBTYPE_IEEE_FLOAT)) {
                        mix_ok = 1;
                        mix_float = 1;
                    } else if (mix_fmt->wBitsPerSample == 16u &&
                               k_cap_guid_eq(&ext->SubFormat, &KOMETA_CAP_SUBTYPE_PCM)) {
                        mix_ok = 1;
                        mix_float = 0;
                    }
                }
            }
            if (mix_ok) {
                hr = client->lpVtbl->Initialize(
                    client, KOMETA_CAP_SHAREMODE_SHARED, KOMETA_CAP_FLAG_EVENTCALLBACK,
                    400000, 0, mix_fmt, NULL
                );
                if (hr >= 0) {
                    *out_is_float = mix_float;
                    *out_src_ch = (uint32_t)mix_fmt->nChannels;
                }
            }
            slot->CoTaskMemFree(mix_fmt);
        }
    }

    if (hr < 0) {
        goto fail;
    }

    dev->lpVtbl->unk.Release(dev_raw);
    dev_enum->lpVtbl->unk.Release(enum_raw);
    *out_status = KOMETA_CAP_STATUS_OK;
    return client_raw;

fail:
    if (client_raw) {
        ((KometaCapAudioClient *)client_raw)->lpVtbl->unk.Release(client_raw);
    }
    if (dev_raw) {
        ((KometaCapMMDevice *)dev_raw)->lpVtbl->unk.Release(dev_raw);
    }
    if (enum_raw) {
        ((KometaCapMMDeviceEnumerator *)enum_raw)->lpVtbl->unk.Release(enum_raw);
    }
    return NULL;
}

static void *k_cap_init_process_loopback(KometaCaptureSlot *slot, uint32_t *out_status) {
    *out_status = KOMETA_CAP_STATUS_INIT_FAILED;
    if (!slot->ActivateAudioInterfaceAsync) {
        *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
        return NULL;
    }

    KometaCapActivateHandler *handler =
        (KometaCapActivateHandler *)calloc(1u, sizeof(KometaCapActivateHandler));
    if (!handler) {
        return NULL;
    }
    handler->lpVtbl = &KOMETA_CAP_ACTIVATE_VTBL;
    handler->ref_count = 1;
    handler->done_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    handler->activate_hr = (HRESULT)0x80004005L;
    if (!handler->done_event) {
        handler->lpVtbl->unk.Release(handler);
        return NULL;
    }

    KometaCapActivationParams params;
    memset(&params, 0, sizeof(params));
    params.ActivationType = 1u;
    params.ProcessLoopbackParams.targetProcessId = slot->target_pid;
    params.ProcessLoopbackParams.processLoopbackMode = 0u;

    KometaCapPropVariant pv;
    memset(&pv, 0, sizeof(pv));
    pv.vt = 65u;
    pv.u.blob.cbSize = (uint32_t)sizeof(params);
    pv.u.blob.pBlobData = (uint8_t *)&params;

    void *async_op_raw = NULL;
    HRESULT hr = slot->ActivateAudioInterfaceAsync(
        L"VAD\\Process_Loopback",
        &KOMETA_CAP_IID_IAUDIO_CLIENT,
        &pv,
        handler,
        &async_op_raw
    );
    if (hr < 0) {
        if (k_cap_is_unsupported_hr(hr)) {
            *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
        }
        handler->lpVtbl->unk.Release(handler);
        return NULL;
    }

    HANDLE wait_handles[2] = { handler->done_event, slot->wake_event };
    DWORD wait_rc = WaitForMultipleObjects(2u, wait_handles, FALSE, 5000u);
    if (async_op_raw) {
        ((KometaCapActivateAsyncOp *)async_op_raw)->lpVtbl->unk.Release(async_op_raw);
    }
    if (wait_rc != WAIT_OBJECT_0) {
        handler->lpVtbl->unk.Release(handler);
        return NULL;
    }

    HRESULT act_hr = handler->activate_hr;
    void *iface_raw = handler->audio_client;
    handler->audio_client = NULL;
    handler->lpVtbl->unk.Release(handler);

    if (act_hr < 0 || !iface_raw) {
        if (k_cap_is_unsupported_hr(act_hr)) {
            *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
        }
        if (iface_raw) {
            ((KometaCapUnknown *)iface_raw)->lpVtbl->Release(iface_raw);
        }
        return NULL;
    }

    void *client_raw = NULL;
    hr = ((KometaCapUnknown *)iface_raw)->lpVtbl->QueryInterface(
        iface_raw, &KOMETA_CAP_IID_IAUDIO_CLIENT, &client_raw
    );
    ((KometaCapUnknown *)iface_raw)->lpVtbl->Release(iface_raw);
    if (hr < 0 || !client_raw) {
        if (k_cap_is_unsupported_hr(hr)) {
            *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
        }
        return NULL;
    }

    KometaCapWaveFormatExtensible wfxe;
    k_cap_fill_wfxe_48k_2ch_f32(&wfxe);
    uint32_t flags = KOMETA_CAP_FLAG_LOOPBACK |
                     KOMETA_CAP_FLAG_EVENTCALLBACK |
                     KOMETA_CAP_FLAG_AUTOCONVERTPCM |
                     KOMETA_CAP_FLAG_SRC_DEFAULT_QUAL;
    KometaCapAudioClient *client = (KometaCapAudioClient *)client_raw;
    hr = client->lpVtbl->Initialize(
        client, KOMETA_CAP_SHAREMODE_SHARED, flags, 0, 0, &wfxe.Format, NULL
    );
    if (hr < 0) {
        if (k_cap_is_unsupported_hr(hr)) {
            *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
        }
        client->lpVtbl->unk.Release(client_raw);
        return NULL;
    }

    *out_status = KOMETA_CAP_STATUS_OK;
    return client_raw;
}

static DWORD WINAPI k_cap_worker_thread(LPVOID param) {
    KometaCaptureSlot *slot = (KometaCaptureSlot *)param;
    void *client_raw = NULL;
    void *capture_raw = NULL;
    HANDLE avrt_handle = NULL;
    int did_coinit = 0;
    int is_float = 1;
    uint32_t src_ch = KOMETA_CAP_CHANNELS;
    uint32_t fail_status = KOMETA_CAP_STATUS_INIT_FAILED;

    HRESULT hr = slot->CoInitializeEx(NULL, 0u);
    if (hr == 0 || hr == 1) {
        did_coinit = 1;
    } else if ((uint32_t)hr != KOMETA_CAP_RPC_E_CHANGED_MODE) {
        goto init_fail;
    }

    if (slot->mode == KOMETA_CAP_MODE_ENDPOINT) {
        client_raw = k_cap_init_endpoint(slot, &is_float, &src_ch, &fail_status);
    } else if (slot->mode == KOMETA_CAP_MODE_PROCESS_LOOPBACK) {
        client_raw = k_cap_init_process_loopback(slot, &fail_status);
    }
    if (!client_raw) {
        goto init_fail;
    }

    KometaCapAudioClient *client = (KometaCapAudioClient *)client_raw;
    uint32_t buf_frames = 0u;
    if (client->lpVtbl->GetBufferSize(client, &buf_frames) < 0 || buf_frames == 0u) {
        goto init_fail;
    }
    if (client->lpVtbl->SetEventHandle(client, slot->wasapi_event) < 0) {
        goto init_fail;
    }
    if (client->lpVtbl->GetService(client, &KOMETA_CAP_IID_IAUDIO_CAPTURE_CLIENT, &capture_raw) < 0 ||
        !capture_raw) {
        goto init_fail;
    }
    KometaCapAudioCaptureClient *capture = (KometaCapAudioCaptureClient *)capture_raw;

    if (client->lpVtbl->Start(client) < 0) {
        goto init_fail;
    }

    if (slot->AvSetMmThreadCharacteristicsW) {
        DWORD task_idx = 0u;
        avrt_handle = slot->AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);
    }
    if (!avrt_handle) {
        (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }

    k_cap_store_u32_rel(&slot->init_status, KOMETA_CAP_STATUS_OK);
    SetEvent(slot->init_done_event);

    HANDLE wait_handles[2] = { slot->wasapi_event, slot->wake_event };
    int started = 1;
    int device_lost = 0;

    while (k_cap_load_u32_acq(&slot->stop_flag) == 0u) {
        uint32_t req = k_cap_load_u32_acq(&slot->flush_req);
        if (req != k_cap_load_u32_acq(&slot->flush_ack)) {
            if (started && !device_lost) {
                (void)client->lpVtbl->Stop(client);
                started = 0;
            }
            if (!device_lost) {
                (void)client->lpVtbl->Reset(client);
            }
            k_cap_secure_zero(
                slot->samples,
                (size_t)slot->capacity_frames * (size_t)slot->channels * sizeof(float)
            );
            k_cap_store_u64_rel(&slot->read_cursor, 0u);
            k_cap_store_u64_rel(&slot->write_cursor, 0u);
            k_cap_store_u32_rel(&slot->flush_ack, req);
            if (slot->flush_done_event) {
                SetEvent(slot->flush_done_event);
            }
            if (!device_lost && client->lpVtbl->Start(client) >= 0) {
                started = 1;
            }
            continue;
        }

        if (!device_lost) {
            uint32_t pkt_frames = 0u;
            while (k_cap_load_u32_acq(&slot->stop_flag) == 0u &&
                   k_cap_load_u32_acq(&slot->flush_req) == k_cap_load_u32_acq(&slot->flush_ack)) {
                hr = capture->lpVtbl->GetNextPacketSize(capture, &pkt_frames);
                if (hr < 0) {
                    if ((uint32_t)hr == KOMETA_CAP_E_DEVICE_INVALIDATED) {
                        device_lost = 1;
                    }
                    break;
                }
                if (pkt_frames == 0u) {
                    break;
                }
                uint8_t *p_data = NULL;
                uint32_t num_frames = 0u;
                DWORD flags = 0u;
                hr = capture->lpVtbl->GetBuffer(capture, &p_data, &num_frames, &flags, NULL, NULL);
                if (hr < 0) {
                    if ((uint32_t)hr == KOMETA_CAP_E_DEVICE_INVALIDATED) {
                        device_lost = 1;
                    }
                    break;
                }
                if (num_frames > 0u) {
                    if ((flags & KOMETA_CAP_BUF_SILENT) != 0u || !p_data) {
                        k_cap_ring_push_silence(slot, num_frames);
                    } else {
                        k_cap_ring_push_converted(slot, p_data, num_frames, is_float, src_ch);
                    }
                }
                (void)capture->lpVtbl->ReleaseBuffer(capture, num_frames);
            }
        }

        if (k_cap_load_u32_acq(&slot->stop_flag) != 0u) {
            break;
        }
        WaitForMultipleObjects(2u, wait_handles, FALSE, 20u);
    }

    if (started && !device_lost) {
        (void)client->lpVtbl->Stop(client);
    }
    if (avrt_handle && slot->AvRevertMmThreadCharacteristics) {
        slot->AvRevertMmThreadCharacteristics(avrt_handle);
    }
    capture->lpVtbl->unk.Release(capture_raw);
    client->lpVtbl->unk.Release(client_raw);
    if (did_coinit) {
        slot->CoUninitialize();
    }
    return 0;

init_fail:
    if (capture_raw) {
        ((KometaCapAudioCaptureClient *)capture_raw)->lpVtbl->unk.Release(capture_raw);
    }
    if (client_raw) {
        ((KometaCapAudioClient *)client_raw)->lpVtbl->unk.Release(client_raw);
    }
    if (did_coinit) {
        slot->CoUninitialize();
    }
    k_cap_store_u32_rel(&slot->init_status, fail_status);
    if (slot->init_done_event) {
        SetEvent(slot->init_done_event);
    }
    return 0;
}

static void k_cap_platform_cleanup(KometaCaptureSlot *slot) {
    k_cap_store_u32_rel(&slot->stop_flag, 1u);
    if (slot->wake_event) {
        SetEvent(slot->wake_event);
    }
    if (slot->thread) {
        WaitForSingleObject(slot->thread, 5000u);
        CloseHandle(slot->thread);
        slot->thread = NULL;
    }
    if (slot->wasapi_event) {
        CloseHandle(slot->wasapi_event);
        slot->wasapi_event = NULL;
    }
    if (slot->wake_event) {
        CloseHandle(slot->wake_event);
        slot->wake_event = NULL;
    }
    if (slot->flush_done_event) {
        CloseHandle(slot->flush_done_event);
        slot->flush_done_event = NULL;
    }
    if (slot->init_done_event) {
        CloseHandle(slot->init_done_event);
        slot->init_done_event = NULL;
    }
    if (slot->avrt_lib) {
        FreeLibrary(slot->avrt_lib);
        slot->avrt_lib = NULL;
    }
    if (slot->mmdevapi_lib) {
        FreeLibrary(slot->mmdevapi_lib);
        slot->mmdevapi_lib = NULL;
    }
    if (slot->ole32_lib) {
        FreeLibrary(slot->ole32_lib);
        slot->ole32_lib = NULL;
    }
}

static int k_cap_platform_open(KometaCaptureSlot *slot, int32_t *out_status) {
    HMODULE ole = LoadLibraryW(L"ole32.dll");
    if (!ole) {
        *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
        return 0;
    }
    slot->ole32_lib = ole;
    if (!k_cap_load_sym(ole, &slot->CoInitializeEx, "CoInitializeEx") ||
        !k_cap_load_sym(ole, &slot->CoUninitialize, "CoUninitialize") ||
        !k_cap_load_sym(ole, &slot->CoCreateInstance, "CoCreateInstance") ||
        !k_cap_load_sym(ole, &slot->CoTaskMemFree, "CoTaskMemFree")) {
        *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
        k_cap_platform_cleanup(slot);
        return 0;
    }

    if (slot->mode == KOMETA_CAP_MODE_PROCESS_LOOPBACK) {
        HMODULE mmdev = LoadLibraryW(L"mmdevapi.dll");
        if (!mmdev ||
            !k_cap_load_sym(mmdev, &slot->ActivateAudioInterfaceAsync, "ActivateAudioInterfaceAsync")) {
            if (mmdev) {
                FreeLibrary(mmdev);
            }
            *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
            k_cap_platform_cleanup(slot);
            return 0;
        }
        slot->mmdevapi_lib = mmdev;
    }

    HMODULE avrt = LoadLibraryW(L"avrt.dll");
    if (avrt) {
        if (k_cap_load_sym(avrt, &slot->AvSetMmThreadCharacteristicsW, "AvSetMmThreadCharacteristicsW") &&
            k_cap_load_sym(avrt, &slot->AvRevertMmThreadCharacteristics, "AvRevertMmThreadCharacteristics")) {
            slot->avrt_lib = avrt;
        } else {
            slot->AvSetMmThreadCharacteristicsW = NULL;
            slot->AvRevertMmThreadCharacteristics = NULL;
            FreeLibrary(avrt);
        }
    }

    slot->wasapi_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    slot->wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    slot->flush_done_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    slot->init_done_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!slot->wasapi_event || !slot->wake_event ||
        !slot->flush_done_event || !slot->init_done_event) {
        *out_status = KOMETA_CAP_STATUS_INIT_FAILED;
        k_cap_platform_cleanup(slot);
        return 0;
    }

    k_cap_store_u32_rel(&slot->init_status, KOMETA_CAP_STATUS_INIT_FAILED);
    slot->thread = CreateThread(NULL, 0u, k_cap_worker_thread, slot, 0u, NULL);
    if (!slot->thread) {
        *out_status = KOMETA_CAP_STATUS_INIT_FAILED;
        k_cap_platform_cleanup(slot);
        return 0;
    }

    WaitForSingleObject(slot->init_done_event, 6000u);
    uint32_t st = k_cap_load_u32_acq(&slot->init_status);
    if (st != KOMETA_CAP_STATUS_OK) {
        *out_status = (int32_t)st;
        k_cap_platform_cleanup(slot);
        return 0;
    }
    *out_status = KOMETA_CAP_STATUS_OK;
    return 1;
}

static void k_cap_platform_flush(KometaCaptureSlot *slot) {
    if (!slot->thread || !slot->wake_event || !slot->flush_done_event) {
        return;
    }
    ResetEvent(slot->flush_done_event);
    uint32_t next_req = k_cap_load_u32_acq(&slot->flush_req) + 1u;
    k_cap_store_u32_rel(&slot->flush_req, next_req);
    SetEvent(slot->wake_event);
    WaitForSingleObject(slot->flush_done_event, 3000u);
}

#elif defined(__linux__)

#include <dlfcn.h>

#define KCAP_PA_STREAM_RECORD    2
#define KCAP_PA_SAMPLE_FLOAT32LE 5

typedef struct {
    int      format;
    uint32_t rate;
    uint8_t  channels;
} KCapPaSampleSpec;

typedef struct {
    uint32_t maxlength;
    uint32_t tlength;
    uint32_t prebuf;
    uint32_t minreq;
    uint32_t fragsize;
} KCapPaBufferAttr;

typedef void *(*kcap_pa_new_fn)(
    const char *server,
    const char *name,
    int dir,
    const char *dev,
    const char *stream_name,
    const KCapPaSampleSpec *ss,
    const void *map,
    const KCapPaBufferAttr *attr,
    int *error);

static int k_cap_linux_is_default_token(const char *dev_id) {
    return !dev_id || dev_id[0] == '\0' || strcmp(dev_id, "default") == 0;
}

int64_t goose_audio_enum_devices(int32_t flow, KometaAudioDeviceEntry *out, int64_t cap) {
    if (!out || cap <= 0) {
        return 0;
    }
    if (flow != 1 && flow != 2) {
        return 0;
    }
    void *pa = dlopen("libpulse-simple.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!pa) {
        return 0;
    }
    dlclose(pa);
    memset(&out[0], 0, sizeof(out[0]));
    const char *id = "default";
    const char *name = "PulseAudio Default Capture";
    memcpy(out[0].id, id, 7u);
    out[0].id_len = 7u;
    memcpy(out[0].name, name, 26u);
    out[0].name_len = 26u;
    out[0].flow = 1u;
    out[0].is_default = 1u;
    return 1;
}

static void *k_cap_linux_worker(void *arg) {
    KometaCaptureSlot *slot = (KometaCaptureSlot *)arg;
    float tmp[512 * KOMETA_CAP_CHANNELS];
    while (!k_cap_load_u32_acq(&slot->stop_flag)) {
        uint32_t freq = k_cap_load_u32_acq(&slot->flush_req);
        uint32_t fack = k_cap_load_u32_acq(&slot->flush_ack);
        if (freq != fack) {
            int ferr = 0;
            if (slot->pa_flush && slot->pa_handle) {
                (void)slot->pa_flush(slot->pa_handle, &ferr);
            }
            k_cap_clear_ring_cursors(slot);
            k_cap_store_u32_rel(&slot->flush_ack, freq);
        }
        int rerr = 0;
        if (!slot->pa_read || !slot->pa_handle ||
            slot->pa_read(slot->pa_handle, tmp, sizeof(tmp), &rerr) < 0) {
            break;
        }
        k_cap_ring_push_converted(slot, (const uint8_t *)tmp, 512u, 1, KOMETA_CAP_CHANNELS);
    }
    return NULL;
}

static void k_cap_platform_cleanup(KometaCaptureSlot *slot) {
    if (!slot) {
        return;
    }
    k_cap_store_u32_rel(&slot->stop_flag, 1u);
    if (slot->thread_started) {
        pthread_join(slot->thread, NULL);
        slot->thread_started = 0;
    }
    if (slot->pa_handle && slot->pa_free) {
        slot->pa_free(slot->pa_handle);
        slot->pa_handle = NULL;
    }
    if (slot->pa_lib) {
        dlclose(slot->pa_lib);
        slot->pa_lib = NULL;
    }
    slot->pa_read = NULL;
    slot->pa_flush = NULL;
    slot->pa_free = NULL;
}

static int k_cap_platform_open(KometaCaptureSlot *slot, int32_t *out_status) {
    if (slot->mode == KOMETA_CAP_MODE_PROCESS_LOOPBACK) {
        *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
        return 0;
    }
    void *pa = dlopen("libpulse-simple.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!pa) {
        *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
        return 0;
    }
    kcap_pa_new_fn pa_new = NULL;
    void *sym_new = dlsym(pa, "pa_simple_new");
    void *sym_read = dlsym(pa, "pa_simple_read");
    void *sym_flush = dlsym(pa, "pa_simple_flush");
    void *sym_free = dlsym(pa, "pa_simple_free");
    memcpy(&pa_new, &sym_new, sizeof(pa_new));
    memcpy(&slot->pa_read, &sym_read, sizeof(slot->pa_read));
    memcpy(&slot->pa_flush, &sym_flush, sizeof(slot->pa_flush));
    memcpy(&slot->pa_free, &sym_free, sizeof(slot->pa_free));
    if (!pa_new || !slot->pa_read || !slot->pa_free) {
        dlclose(pa);
        *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
        return 0;
    }
    slot->pa_lib = pa;

    KCapPaSampleSpec ss;
    ss.format = KCAP_PA_SAMPLE_FLOAT32LE;
    ss.rate = KOMETA_CAP_SAMPLE_RATE;
    ss.channels = (uint8_t)KOMETA_CAP_CHANNELS;

    KCapPaBufferAttr ba;
    ba.maxlength = (uint32_t)-1;
    ba.tlength = (uint32_t)-1;
    ba.prebuf = (uint32_t)-1;
    ba.minreq = (uint32_t)-1;
    ba.fragsize = 512u * KOMETA_CAP_CHANNELS * (uint32_t)sizeof(float);

    const char *dev = k_cap_linux_is_default_token(slot->device_id) ? NULL : slot->device_id;
    int pa_err = 0;
    slot->pa_handle = pa_new(
        NULL, "goose-audio", KCAP_PA_STREAM_RECORD, dev, "capture", &ss, NULL, &ba, &pa_err);
    if (!slot->pa_handle) {
        *out_status = dev ? KOMETA_CAP_STATUS_DEVICE_NOT_FOUND : KOMETA_CAP_STATUS_INIT_FAILED;
        k_cap_platform_cleanup(slot);
        return 0;
    }
    if (pthread_create(&slot->thread, NULL, k_cap_linux_worker, slot) != 0) {
        *out_status = KOMETA_CAP_STATUS_INIT_FAILED;
        k_cap_platform_cleanup(slot);
        return 0;
    }
    slot->thread_started = 1;
    *out_status = KOMETA_CAP_STATUS_OK;
    return 1;
}

static void k_cap_platform_flush(KometaCaptureSlot *slot) {
    if (!slot || !slot->thread_started) {
        return;
    }
    uint32_t next_req = k_cap_load_u32_acq(&slot->flush_req) + 1u;
    k_cap_store_u32_rel(&slot->flush_req, next_req);
}

#elif defined(__APPLE__)

#include <dlfcn.h>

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
} KCapMacAsbd;

typedef struct {
    uint32_t mAudioDataBytesCapacity;
    void    *mAudioData;
    uint32_t mAudioDataByteSize;
    void    *mUserData;
    uint32_t mPacketDescriptionCapacity;
    void    *mPacketDescriptions;
    uint32_t mPacketDescriptionCount;
} KCapMacAqBuffer;

typedef void (*kcap_mac_aq_cb)(
    void *inUserData,
    void *inAQ,
    void *inBuffer,
    const void *inStartTime,
    uint32_t inNumPacketDescs,
    const void *inPacketDescs);

typedef int32_t (*kcap_mac_aq_new_in_fn)(
    const KCapMacAsbd *inFormat,
    kcap_mac_aq_cb inCallbackProc,
    void *inUserData,
    void *inCallbackRunLoop,
    const void *inCallbackRunLoopMode,
    uint32_t inFlags,
    void **outAQ);
typedef int32_t (*kcap_mac_aq_alloc_fn)(void *inAQ, uint32_t inSize, void **outBuf);
typedef int32_t (*kcap_mac_aq_start_fn)(void *inAQ, const void *inStartTime);
typedef int32_t (*kcap_mac_aq_stop_fn)(void *inAQ, uint8_t inImmediate);
typedef int32_t (*kcap_mac_aq_dispose_fn)(void *inAQ, uint8_t inImmediate);
typedef int32_t (*kcap_mac_aq_enqueue_fn)(void *inAQ, void *inBuf, uint32_t nDesc, const void *descs);

static void k_cap_mac_aq_callback(
    void *user_data,
    void *aq,
    void *buf_ptr,
    const void *start_time,
    uint32_t num_pkt_descs,
    const void *pkt_descs) {
    (void)start_time;
    (void)num_pkt_descs;
    (void)pkt_descs;
    KometaCaptureSlot *slot = (KometaCaptureSlot *)user_data;
    KCapMacAqBuffer *buf = (KCapMacAqBuffer *)buf_ptr;
    if (!slot || !buf) {
        return;
    }
    if (!k_cap_load_u32_acq(&slot->stop_flag) && buf->mAudioData && buf->mAudioDataByteSize > 0u) {
        uint32_t frames = buf->mAudioDataByteSize / (KOMETA_CAP_CHANNELS * (uint32_t)sizeof(float));
        if (frames > 0u) {
            k_cap_ring_push_converted(slot, (const uint8_t *)buf->mAudioData, frames, 1, KOMETA_CAP_CHANNELS);
        }
        if (slot->aq_enqueue) {
            (void)slot->aq_enqueue(aq, buf_ptr, 0u, NULL);
        }
    }
}

int64_t goose_audio_enum_devices(int32_t flow, KometaAudioDeviceEntry *out, int64_t cap) {
    if (!out || cap <= 0) {
        return 0;
    }
    if (flow != 1 && flow != 2) {
        return 0;
    }
    void *at = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", RTLD_LAZY | RTLD_LOCAL);
    if (!at) {
        return 0;
    }
    dlclose(at);
    memset(&out[0], 0, sizeof(out[0]));
    const char *id = "default";
    const char *name = "CoreAudio Default Input";
    memcpy(out[0].id, id, 7u);
    out[0].id_len = 7u;
    memcpy(out[0].name, name, 23u);
    out[0].name_len = 23u;
    out[0].flow = 1u;
    out[0].is_default = 1u;
    return 1;
}

static void k_cap_platform_cleanup(KometaCaptureSlot *slot) {
    if (!slot) {
        return;
    }
    k_cap_store_u32_rel(&slot->stop_flag, 1u);
    if (slot->aq_ref) {
        if (slot->aq_stop) { (void)slot->aq_stop(slot->aq_ref, 1u); }
        if (slot->aq_dispose) { (void)slot->aq_dispose(slot->aq_ref, 1u); }
        slot->aq_ref = NULL;
    }
    if (slot->at_lib) {
        dlclose(slot->at_lib);
        slot->at_lib = NULL;
    }
    slot->aq_stop = NULL;
    slot->aq_dispose = NULL;
    slot->aq_enqueue = NULL;
}

static int k_cap_platform_open(KometaCaptureSlot *slot, int32_t *out_status) {
    if (slot->mode == KOMETA_CAP_MODE_PROCESS_LOOPBACK) {
        *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
        return 0;
    }
    if (slot->device_id[0] != '\0' && strcmp(slot->device_id, "default") != 0) {
        *out_status = KOMETA_CAP_STATUS_DEVICE_NOT_FOUND;
        return 0;
    }
    void *at = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", RTLD_LAZY | RTLD_LOCAL);
    if (!at) {
        *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
        return 0;
    }
    kcap_mac_aq_new_in_fn aq_new = NULL;
    kcap_mac_aq_alloc_fn aq_alloc = NULL;
    kcap_mac_aq_start_fn aq_start = NULL;
    void *s_new = dlsym(at, "AudioQueueNewInput");
    void *s_alloc = dlsym(at, "AudioQueueAllocateBuffer");
    void *s_start = dlsym(at, "AudioQueueStart");
    void *s_stop = dlsym(at, "AudioQueueStop");
    void *s_disp = dlsym(at, "AudioQueueDispose");
    void *s_enq = dlsym(at, "AudioQueueEnqueueBuffer");
    memcpy(&aq_new, &s_new, sizeof(aq_new));
    memcpy(&aq_alloc, &s_alloc, sizeof(aq_alloc));
    memcpy(&aq_start, &s_start, sizeof(aq_start));
    memcpy(&slot->aq_stop, &s_stop, sizeof(slot->aq_stop));
    memcpy(&slot->aq_dispose, &s_disp, sizeof(slot->aq_dispose));
    memcpy(&slot->aq_enqueue, &s_enq, sizeof(slot->aq_enqueue));
    if (!aq_new || !aq_alloc || !aq_start || !slot->aq_stop || !slot->aq_dispose || !slot->aq_enqueue) {
        dlclose(at);
        *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
        return 0;
    }
    slot->at_lib = at;

    KCapMacAsbd fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate = (double)KOMETA_CAP_SAMPLE_RATE;
    fmt.mFormatID = 0x6C70636Du; // 'lpcm'
    fmt.mFormatFlags = 1u | 4u;    // kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked
    fmt.mBytesPerFrame = KOMETA_CAP_CHANNELS * (uint32_t)sizeof(float);
    fmt.mBytesPerPacket = fmt.mBytesPerFrame;
    fmt.mFramesPerPacket = 1u;
    fmt.mChannelsPerFrame = KOMETA_CAP_CHANNELS;
    fmt.mBitsPerChannel = 32u;

    if (aq_new(&fmt, k_cap_mac_aq_callback, slot, NULL, NULL, 0u, &slot->aq_ref) != 0 || !slot->aq_ref) {
        *out_status = KOMETA_CAP_STATUS_INIT_FAILED;
        k_cap_platform_cleanup(slot);
        return 0;
    }
    uint32_t buf_bytes = 512u * KOMETA_CAP_CHANNELS * (uint32_t)sizeof(float);
    for (int i = 0; i < 4; i++) {
        if (aq_alloc(slot->aq_ref, buf_bytes, &slot->aq_bufs[i]) != 0 ||
            slot->aq_enqueue(slot->aq_ref, slot->aq_bufs[i], 0u, NULL) != 0) {
            *out_status = KOMETA_CAP_STATUS_INIT_FAILED;
            k_cap_platform_cleanup(slot);
            return 0;
        }
    }
    if (aq_start(slot->aq_ref, NULL) != 0) {
        *out_status = KOMETA_CAP_STATUS_INIT_FAILED;
        k_cap_platform_cleanup(slot);
        return 0;
    }
    *out_status = KOMETA_CAP_STATUS_OK;
    return 1;
}

static void k_cap_platform_flush(KometaCaptureSlot *slot) {
    if (slot) {
        k_cap_clear_ring_cursors(slot);
    }
}

#else

int64_t goose_audio_enum_devices(int32_t flow, KometaAudioDeviceEntry *out, int64_t cap) {
    (void)flow;
    (void)out;
    (void)cap;
    return 0;
}

static int k_cap_platform_open(KometaCaptureSlot *slot, int32_t *out_status) {
    (void)slot;
    *out_status = KOMETA_CAP_STATUS_UNSUPPORTED;
    return 0;
}

static void k_cap_platform_flush(KometaCaptureSlot *slot) {
    (void)slot;
}

static void k_cap_platform_cleanup(KometaCaptureSlot *slot) {
    (void)slot;
}

#endif

// ============================================================================
// Exported C11 capture API called by audio.goose
// ============================================================================

uint64_t goose_audio_capture_open(
    int32_t      mode,
    uint32_t     sample_rate,
    int32_t      channels,
    uint32_t     buffer_frames,
    KometaCapU8Ro device_id,
    uint32_t     target_pid,
    int32_t     *out_status
) {
    int32_t dummy_status = KOMETA_CAP_STATUS_OK;
    int32_t *status_ptr = out_status ? out_status : &dummy_status;
    *status_ptr = KOMETA_CAP_STATUS_INVALID_CONFIG;

    if (sample_rate != KOMETA_CAP_SAMPLE_RATE || channels != (int32_t)KOMETA_CAP_CHANNELS) {
        return 0u;
    }
    if (mode != KOMETA_CAP_MODE_ENDPOINT && mode != KOMETA_CAP_MODE_PROCESS_LOOPBACK) {
        return 0u;
    }
    uint32_t cap = k_cap_round_pow2_frames(buffer_frames);
    if (cap == 0u) {
        return 0u;
    }
    if (mode == KOMETA_CAP_MODE_ENDPOINT) {
        if (device_id.len <= 0 || device_id.len > (int64_t)KOMETA_CAP_DEVICE_ID_CAP ||
            !device_id.data || memchr(device_id.data, 0, (size_t)device_id.len) != NULL) {
            return 0u;
        }
    } else if (target_pid == 0u) {
        return 0u;
    }

    char dev_cstr[KOMETA_CAP_DEVICE_ID_CAP + 1u];
    memset(dev_cstr, 0, sizeof(dev_cstr));
    if (mode == KOMETA_CAP_MODE_ENDPOINT) {
        memcpy(dev_cstr, device_id.data, (size_t)device_id.len);
        dev_cstr[device_id.len] = '\0';
        // Defense(feedback): reject Endpoint capture when device_id matches an active render device before allocating a slot or ring buffer. Cost: capturing an active render endpoint feeds output back into input and causes runaway clipping.
        if (goose_audio_is_active_render_device(dev_cstr)) {
            *status_ptr = KOMETA_CAP_STATUS_FEEDBACK_BLOCKED;
            return 0u;
        }
    }

    float *samples = (float *)calloc((size_t)cap * (size_t)KOMETA_CAP_CHANNELS, sizeof(float));
    if (!samples) {
        *status_ptr = KOMETA_CAP_STATUS_INIT_FAILED;
        return 0u;
    }

    k_cap_lock();
    int32_t found = -1;
    for (uint32_t i = 0u; i < KOMETA_CAP_MAX_SLOTS; i++) {
        if (!g_cap_slots[i].active) {
            found = (int32_t)i;
            break;
        }
    }
    if (found < 0) {
        k_cap_unlock();
        free(samples);
        *status_ptr = KOMETA_CAP_STATUS_INIT_FAILED;
        return 0u;
    }

    uint32_t idx = (uint32_t)found;
    uint32_t gen = g_cap_gen[idx] + 1u;
    if (gen == 0u) {
        gen = 1u;
    }
    g_cap_gen[idx] = gen;

    KometaCaptureSlot *slot = &g_cap_slots[idx];
    memset(slot, 0, sizeof(*slot));
    slot->active = 1;
    slot->generation = gen;
    slot->mode = mode;
    slot->sample_rate = sample_rate;
    slot->channels = KOMETA_CAP_CHANNELS;
    slot->capacity_frames = cap;
    slot->mask = cap - 1u;
    slot->target_pid = target_pid;
    slot->samples = samples;
    if (mode == KOMETA_CAP_MODE_ENDPOINT) {
        memcpy(slot->device_id, dev_cstr, (size_t)device_id.len + 1u);
        slot->device_id_len = (uint8_t)device_id.len;
    }

    if (!k_cap_platform_open(slot, status_ptr)) {
        slot->active = 0;
        slot->generation = 0;
        k_cap_secure_zero(slot->samples, (size_t)cap * (size_t)KOMETA_CAP_CHANNELS * sizeof(float));
        free(slot->samples);
        slot->samples = NULL;
        k_cap_unlock();
        return 0u;
    }

    uint64_t handle = k_cap_make_handle(idx, gen);
    k_cap_unlock();
    *status_ptr = KOMETA_CAP_STATUS_OK;
    return handle;
}

void goose_audio_capture_close(uint64_t handle) {
    k_cap_lock();
    KometaCaptureSlot *slot = k_cap_lookup_locked(handle);
    if (!slot) {
        k_cap_unlock();
        return;
    }
    k_cap_platform_cleanup(slot);
    if (slot->samples) {
        size_t nbytes = (size_t)slot->capacity_frames * (size_t)slot->channels * sizeof(float);
        k_cap_secure_zero(slot->samples, nbytes);
        free(slot->samples);
        slot->samples = NULL;
    }
    k_cap_secure_zero(slot->device_id, sizeof(slot->device_id));
    slot->active = 0;
    slot->generation = 0;
    k_cap_unlock();
}

int64_t goose_audio_capture_read_f32(uint64_t handle, KometaCapF32Mut out_pcm) {
    if (!out_pcm.data || out_pcm.len <= 0) {
        return 0;
    }
    k_cap_lock();
    KometaCaptureSlot *slot = k_cap_lookup_locked(handle);
    if (!slot || !slot->samples) {
        k_cap_unlock();
        return 0;
    }
    int64_t ch = (int64_t)slot->channels;
    int64_t want_frames = out_pcm.len / ch;
    if (want_frames <= 0) {
        k_cap_unlock();
        return 0;
    }

    uint64_t r = k_cap_load_u64_rel(&slot->read_cursor);
    uint64_t w = k_cap_load_u64_acq(&slot->write_cursor);
    uint64_t cap = (uint64_t)slot->capacity_frames;
    uint64_t avail = (w > r) ? (w - r) : 0u;
    if (avail > cap) {
        avail = cap;
    }
    int64_t to_read = ((uint64_t)want_frames < avail) ? want_frames : (int64_t)avail;
    if (want_frames > to_read) {
        k_cap_add_u64_rel(&slot->underrun_frames, (uint64_t)(want_frames - to_read));
    }
    if (to_read <= 0) {
        k_cap_unlock();
        return 0;
    }

    uint32_t start_slot = (uint32_t)(r & (uint64_t)slot->mask);
    uint32_t first_frames = ((uint32_t)to_read <= (slot->capacity_frames - start_slot))
                                ? (uint32_t)to_read
                                : (slot->capacity_frames - start_slot);
    uint32_t second_frames = (uint32_t)to_read - first_frames;

    size_t n1 = (size_t)first_frames * (size_t)ch;
    size_t off1 = (size_t)start_slot * (size_t)ch;
    if (n1 > 0u) {
        memcpy(out_pcm.data, slot->samples + off1, n1 * sizeof(float));
    }
    size_t n2 = (size_t)second_frames * (size_t)ch;
    if (n2 > 0u) {
        memcpy(out_pcm.data + n1, slot->samples, n2 * sizeof(float));
    }
    k_cap_store_u64_rel(&slot->read_cursor, r + (uint64_t)to_read);
    k_cap_unlock();
    return to_read;
}

int64_t goose_audio_capture_queued_frames(uint64_t handle) {
    k_cap_lock();
    KometaCaptureSlot *slot = k_cap_lookup_locked(handle);
    if (!slot) {
        k_cap_unlock();
        return 0;
    }
    uint64_t w = k_cap_load_u64_acq(&slot->write_cursor);
    uint64_t r = k_cap_load_u64_acq(&slot->read_cursor);
    uint64_t cap = (uint64_t)slot->capacity_frames;
    uint64_t avail = (w > r) ? (w - r) : 0u;
    if (avail > cap) {
        avail = cap;
    }
    k_cap_unlock();
    return (int64_t)avail;
}

uint64_t goose_audio_capture_overflow_frames(uint64_t handle) {
    k_cap_lock();
    KometaCaptureSlot *slot = k_cap_lookup_locked(handle);
    uint64_t v = slot ? k_cap_load_u64_acq(&slot->overflow_frames) : 0u;
    k_cap_unlock();
    return v;
}

uint64_t goose_audio_capture_underrun_frames(uint64_t handle) {
    k_cap_lock();
    KometaCaptureSlot *slot = k_cap_lookup_locked(handle);
    uint64_t v = slot ? k_cap_load_u64_acq(&slot->underrun_frames) : 0u;
    k_cap_unlock();
    return v;
}

void goose_audio_capture_flush(uint64_t handle) {
    k_cap_lock();
    KometaCaptureSlot *slot = k_cap_lookup_locked(handle);
    if (slot) {
        k_cap_platform_flush(slot);
    }
    k_cap_unlock();
}

uint32_t goose_audio_current_pid(void) {
#ifdef _WIN32
    return (uint32_t)GetCurrentProcessId();
#else
    return (uint32_t)getpid();
#endif
}
