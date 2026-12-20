// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// === Audio Engine State & Effect Flow ===
//
//   AudioInput + pcm_in: const f32[:]
//                 |
//                 v
//   +----------------------------------+
//   | audio_engine::step(st, in, ...)  |
//   |   Closed -> Opening -> Active    |
//   |             |    ^        |      |
//   |             v    |        v      |
//   |          Recovering    Paused    |
//   |             |             |      |
//   |             v             v      |
//   |          Faulted       Draining  |
//   +----------------------------------+
//                 |
//                 v
//         out_fx: AudioEffect[:]
//           |          |         |
//           v          v         v
//      NullArena   AudioSink  MixerBus
//
// Flat zero-copy IR for the caller-owned `audio_engine` vertical slice.
// Contains no mutable globals, no heap allocations, and no OS calls.
namespace audio_engine;

import std;

const ENGINE_MAX_DEVICE_ID:    i64 = 128;
const ENGINE_MIN_SAMPLE_RATE:  u32 = 8000;
const ENGINE_MAX_SAMPLE_RATE:  u32 = 192000;
const ENGINE_CAPTURE_RATE:     u32 = 48000;
const ENGINE_CAPTURE_CHANNELS: u8  = 2;
const ENGINE_MIN_CHANNELS:     u8  = 1;
const ENGINE_MAX_CHANNELS:     u8  = 8;
const ENGINE_DEFAULT_MAX_REC:  u32 = 3;

// Lifecycle phase of an `AudioEngineState` ledger.
enum EnginePhase {
    Closed,
    Opening,
    Active,
    Paused,
    Draining,
    Recovering,
    Faulted,
}

// Output backend preference or active selection.
enum BackendKind {
    Auto,
    OsNative,
    Null,
}

// Sample layout stored in caller-owned PCM slices referenced by `FrameWindow`.
enum PcmFormat {
    F32Interleaved,
}

// Direction of an audio endpoint key.
enum DeviceFlow {
    Render,
    Capture,
    All,
}

// Capture input mode validated by `step`.
enum CaptureKind {
    None,
    Endpoint,
    ProcessLoopback,
}

// Reason an active stream entered device-loss recovery.
enum LossReason {
    DeviceInvalidated,
    EndpointRemoved,
    DriverReset,
    BackendTimeout,
    SimulatedFault,
}

// Reason a fallback backend or endpoint was selected.
enum FallbackReason {
    NativeUnavailable,
    DeviceMissing,
    OpenRejected,
    RecoveryExhausted,
}

// Status returned by `step` and recorded in `Fault` / `CaptureRejected` effects.
enum EngineStatus {
    Ok,
    InvalidConfig,
    InvalidState,
    InvalidRate,
    InvalidWindow,
    NonFiniteSample,
    FeedbackBlocked,
    Unsupported,
    EffectOverflow,
    RingFull,
    Recovering,
    Closed,
}

// Endpoint identity with a monotonic loss-epoch generation stamp.
struct DeviceKey {
    id:     u8[128]    = [0; 128],
    id_len: u8         = 0,
    flow:   DeviceFlow = DeviceFlow.Render,
    gen:    u32        = 0,
}

// Offset-based view into a caller-owned interleaved `f32[:]` PCM buffer.
// Avoids copying PCM samples across the IR boundary.
struct FrameWindow {
    sample_rate: u32       = 48000,
    channels:    u8        = 2,
    format:      PcmFormat = PcmFormat.F32Interleaved,
    frames:      u32       = 0,
    base_offset: u32       = 0,
    pts_frames:  u64       = 0,
}

// Tagged input event consumed by `step`.
enum AudioInput {
    OpenSink {
        rate:         u32,
        channels:     u8,
        cap_frames:   u32,
        backend_pref: BackendKind,
        dev:          DeviceKey,
    },
    NativeOpenResult {
        ok:            bool,
        fallback_used: bool,
        resolved:      DeviceKey,
    },
    CloseSink,
    WritePcm { window: FrameWindow },
    PullRender { frames: u32, now_ns: u64 },
    Pause,
    Resume,
    Flush,
    Drain { timeout_ms: u32 },
    SwitchRate { new_rate: u32 },
    DeviceLost { key: DeviceKey, reason: LossReason },
    DeviceRestored { key: DeviceKey },
    CaptureOpen {
        mode:       CaptureKind,
        rate:       u32,
        channels:   u8,
        target_pid: u32,
        dev:        DeviceKey,
    },
    CaptureFrames { window: FrameWindow },
    Tick { now_ns: u64 },
}

// Tagged effect emitted into caller-owned `out_fx: AudioEffect[:]` by `step`.
enum AudioEffect {
    OpenNative {
        rate:       u32,
        channels:   u8,
        cap_frames: u32,
        dev:        DeviceKey,
    },
    CloseNative,
    EmitPcm { offset: u32, frames: u32, channels: u8 },
    ZeroFill { frames: u32 },
    ReconfigureRate { old_rate: u32, new_rate: u32, ratio_q32: u64 },
    FallbackSelected { from: BackendKind, to: BackendKind, reason: FallbackReason },
    RecordOverflow { frames: u64 },
    RecordUnderrun { frames: u64 },
    CaptureApproved { mode: CaptureKind, target_pid: u32, dev: DeviceKey },
    CaptureRejected { status: EngineStatus },
    CaptureQueued { offset: u32, frames: u32, channels: u8 },
    StreamEnded { played_frames: u64 },
    Fault { status: EngineStatus },
}

// Returns a read-only UTF-8 slice of `key.id`, clamped to `ENGINE_MAX_DEVICE_ID`.
inline fn device_key_slice(key: const DeviceKey&) -> const u8[:] {
    let n = min(key.id_len as i64, ENGINE_MAX_DEVICE_ID);
    return key.id[0..n];
}

// Returns true when `key.id_len` is within bounds and contains no embedded NUL bytes.
fn device_key_valid(key: const DeviceKey&) -> bool {
    let n: i64 = key.id_len;
    // Defense(abi): reject lengths above 128 bytes or embedded NULs before forwarding to C bridges. Cost: truncated or spoofed C-string device IDs reach OS audio APIs.
    guard n <= ENGINE_MAX_DEVICE_ID else { return false; }
    for i in n {
        if key.id[i] == 0 {
            return false;
        }
    }
    return true;
}

// Copies `src` into a new `DeviceKey`, returning `(key, true)` on valid input.
fn device_key_from_slice(src: const u8[:], flow: DeviceFlow, gen: u32 = 0) -> DeviceKey, bool {
    var out = DeviceKey { flow: flow, gen: gen, .. };
    guard src.len <= ENGINE_MAX_DEVICE_ID else { return out, false; }
    for b in src {
        if b == 0 {
            return out, false;
        }
    }
    if src.len > 0 {
        out.id[0..src.len].copy_from(src);
    }
    out.id_len = src.len as! u8;
    return out, true;
}

// Returns true when `a` and `b` carry identical non-empty device ID bytes.
fn device_key_id_eq(a: const DeviceKey&, b: const DeviceKey&) -> bool {
    guard a.id_len > 0 && a.id_len == b.id_len else { return false; }
    let n = min(a.id_len as i64, ENGINE_MAX_DEVICE_ID);
    for i in n {
        if a.id[i] != b.id[i] {
            return false;
        }
    }
    return true;
}

// Returns a numeric tag for `AudioEffect`, useful for deterministic trace hashing.
fn effect_tag(fx: AudioEffect) -> u64 {
    return match fx {
        OpenNative => 1,
        CloseNative => 2,
        EmitPcm => 3,
        ZeroFill => 4,
        ReconfigureRate => 5,
        FallbackSelected => 6,
        RecordOverflow => 7,
        RecordUnderrun => 8,
        CaptureApproved => 9,
        CaptureRejected => 10,
        CaptureQueued => 11,
        StreamEnded => 12,
        Fault => 13,
    };
}

// Returns a numeric tag for `EnginePhase`, useful for deterministic trace hashing.
fn phase_tag(phase: EnginePhase) -> u64 {
    return match phase {
        Closed => 0,
        Opening => 1,
        Active => 2,
        Paused => 3,
        Draining => 4,
        Recovering => 5,
        Faulted => 6,
    };
}

// Returns a numeric tag for `EngineStatus`, useful for deterministic trace hashing.
fn status_tag(status: EngineStatus) -> u64 {
    return match status {
        Ok => 0,
        InvalidConfig => 1,
        InvalidState => 2,
        InvalidRate => 3,
        InvalidWindow => 4,
        NonFiniteSample => 5,
        FeedbackBlocked => 6,
        Unsupported => 7,
        EffectOverflow => 8,
        RingFull => 9,
        Recovering => 10,
        Closed => 11,
    };
}
