// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// Thin OS audio sink boundary for kometa-fm and downstream consumers (anser).
// Supports `AudioBackend.Null` (deterministic headless sink backed by a
// pure-Goose SPSC ring buffer) and `AudioBackend.OsNative` (C11 dynamic OS
// audio loading via `shim/audio_bridge.c` with zero link-time SDK deps).
namespace audio;

import std;
import slice_pool;
import .ring_buffer;
import .mixer_bus;

const AUDIO_VERSION:       const u8[:] = "0.1.0";
const AUDIO_DEVICE_ID_CAP: i64         = 128;

// Selectable audio output backend.
// `Auto` attempts `OsNative` first and falls back cleanly to `Null` if no OS audio device exists.
enum AudioBackend {
    Auto,
    OsNative,
    Null,
}

// Direction of an OS audio endpoint returned by `audio_enum_devices`.
enum AudioDeviceFlow {
    Render,
    Capture,
    All,
}

// Flat POD OS audio endpoint descriptor matching C ABI `KometaAudioDeviceEntry`.
struct AudioDeviceEntry {
    id:         u8[128] = [0; 128],
    id_len:     u8      = 0,
    name:       u8[128] = [0; 128],
    name_len:   u8      = 0,
    flow:       u8      = 0,
    is_default: bool    = false,
}

// Audio capture input mode for `AudioCapture`.
enum CaptureMode {
    None,
    Endpoint,
    ProcessLoopback,
}

// Diagnostic status of the last `AudioCapture.open` / `audio_capture_open` attempt.
enum CaptureStatus {
    Ok,
    InvalidConfig,
    FeedbackBlocked,
    DeviceNotFound,
    Unsupported,
    InitFailed,
}

// Output stream configuration for `AudioSink.open` and `audio_open`.
struct AudioOutputConfig {
    sample_rate:   u32          = AUDIO_DEFAULT_SAMPLE_RATE,
    channels:      u8           = AUDIO_DEFAULT_CHANNELS,
    buffer_frames: u32          = AUDIO_DEFAULT_BUFFER_FRAMES,
    backend:       AudioBackend = AudioBackend.Auto,
    device_id:     u8[128]      = [0; 128],
    device_id_len: u8           = 0,
}

// Active audio playback sink handle (`Null` ring-backed or `OsNative` C11 hardware thread).
struct AudioSink {
    config:                 AudioOutputConfig = AudioOutputConfig { .. },
    active_backend:         AudioBackend      = AudioBackend.Null,
    capacity_frames:        u32               = 0,
    native_handle:          u64               = 0,
    null_slot:              i32               = -1,
    null_gen:               u32               = 0,
    is_open:                bool              = false,
    paused:                 bool              = false,
    resolved_device_id:     u8[128]           = [0; 128],
    resolved_device_id_len: u8                = 0,
    fallback_used:          bool              = false,
}

type AudioDevice = AudioSink;

// Capture stream configuration for `AudioCapture.open` and `audio_capture_open`.
// Capture normalizes audio to `48000 Hz`, stereo (`2` ch), interleaved `f32`.
struct AudioCaptureConfig {
    mode:          CaptureMode = CaptureMode.None,
    sample_rate:   u32         = AUDIO_DEFAULT_SAMPLE_RATE,
    channels:      u8          = AUDIO_DEFAULT_CHANNELS,
    buffer_frames: u32         = AUDIO_DEFAULT_BUFFER_FRAMES,
    device_id:     u8[128]     = [0; 128],
    device_id_len: u8          = 0,
    target_pid:    u32         = 0,
}

// Lock-free RAM-only OS audio capture handle (`48000 Hz`, `2ch`, interleaved `f32`).
struct AudioCapture {
    config:          AudioCaptureConfig = AudioCaptureConfig { .. },
    mode:            CaptureMode        = CaptureMode.None,
    status:          CaptureStatus      = CaptureStatus.Ok,
    capacity_frames: u32                = 0,
    native_handle:   u64                = 0,
    is_open:         bool               = false,
}

struct NullSinkSlot {
    active:        bool           = false,
    generation:    u32            = 1,
    buf_offset:    i64            = 0,
    buf_len:       i64            = 0,
    played_frames: u64            = 0,
    ring:          AudioRingState = AudioRingState { .. },
}

// Pooled backing storage for `AudioBackend.Null` sinks (`2` global stacks total).
var g_null_slots:      NullSinkSlot[>..] = [];
var g_null_samples:    slice_pool<f32>   = slice_pool<f32> {};
var g_null_active_cnt: i64               = 0;

// ---- C11 OS audio bridge externs (shim/audio_bridge.c) ---------------

extern fn native_audio_probe() -> i32 = "goose_audio_native_probe";
extern fn native_audio_open(
    sample_rate:   u32,
    channels:      i32,
    buffer_frames: u32,
) -> u64 = "goose_audio_native_open";
extern fn native_audio_open_device(
    sample_rate:   u32,
    channels:      i32,
    buffer_frames: u32,
    device_id:     const u8[:],
) -> u64 = "goose_audio_native_open_device";
extern fn native_audio_resolved_device_id(handle: u64, out_id: u8[:]) -> i64 = "goose_audio_native_resolved_device_id";
extern fn native_audio_fallback_used(handle: u64) -> i32 = "goose_audio_native_fallback_used";
extern fn native_audio_close(handle: u64) = "goose_audio_native_close";
extern fn native_audio_write_f32(handle: u64, pcm: const f32[:]) -> i64 = "goose_audio_native_write_f32";
extern fn native_audio_queued_frames(handle: u64) -> i64 = "goose_audio_native_queued_frames";
extern fn native_audio_pause(handle: u64) -> i32 = "goose_audio_native_pause";
extern fn native_audio_resume(handle: u64) -> i32 = "goose_audio_native_resume";
extern fn native_audio_overflow_frames(handle: u64) -> u64 = "goose_audio_native_overflow_frames";
extern fn native_audio_underrun_frames(handle: u64) -> u64 = "goose_audio_native_underrun_frames";
extern fn native_audio_played_frames(handle: u64) -> u64 = "goose_audio_native_played_frames";
extern fn native_audio_available_write(handle: u64) -> i64 = "goose_audio_native_available_write";
extern fn native_audio_flush(handle: u64) = "goose_audio_native_flush";
extern fn native_audio_drain(handle: u64, timeout_ms: u32) -> i32 = "goose_audio_native_drain";
extern fn native_audio_backend_kind(handle: u64) -> i32 = "goose_audio_native_backend_kind";

// ---- C11 OS audio capture & enum externs (shim/capture_bridge.c) -----

extern fn native_audio_enum_devices(
    flow: i32,
    out:  AudioDeviceEntry&,
    cap:  i64,
) -> i64 = "goose_audio_enum_devices";
extern fn native_audio_capture_open(
    mode:          i32,
    sample_rate:   u32,
    channels:      i32,
    buffer_frames: u32,
    device_id:     const u8[:],
    target_pid:    u32,
    out_status:    i32&,
) -> u64 = "goose_audio_capture_open";
extern fn native_audio_capture_close(handle: u64) = "goose_audio_capture_close";
extern fn native_audio_capture_read_f32(handle: u64, out_pcm: f32[:]) -> i64 = "goose_audio_capture_read_f32";
extern fn native_audio_capture_queued_frames(handle: u64) -> i64 = "goose_audio_capture_queued_frames";
extern fn native_audio_capture_overflow_frames(handle: u64) -> u64 = "goose_audio_capture_overflow_frames";
extern fn native_audio_capture_underrun_frames(handle: u64) -> u64 = "goose_audio_capture_underrun_frames";
extern fn native_audio_capture_flush(handle: u64) = "goose_audio_capture_flush";
extern fn native_audio_current_pid() -> u32 = "goose_audio_current_pid";

// Returns the current OS process ID for `CaptureMode.ProcessLoopback` callers.
fn current_pid() -> u32 {
    return native_audio_current_pid();
}

// Returns the current semantic version string of audio.
fn audio_version() -> const u8[:] {
    return AUDIO_VERSION;
}

// Probes whether an OS native audio output device is currently available.
fn audio_os_available() -> bool {
    return native_audio_probe() != 0;
}

// Returns a read-only UTF-8 slice of `entry.id`.
inline fn id_str(entry: const AudioDeviceEntry&) -> const u8[:] {
    let n = min(entry.id_len as i64, AUDIO_DEVICE_ID_CAP);
    return entry.id[0..n];
}

// Returns a read-only UTF-8 slice of `entry.name`.
inline fn name_str(entry: const AudioDeviceEntry&) -> const u8[:] {
    let n = min(entry.name_len as i64, AUDIO_DEVICE_ID_CAP);
    return entry.name[0..n];
}

// Enumerates active OS audio endpoints matching `flow` into `out`, returning count written.
// Returns `0` cleanly on non-Windows targets or when no active endpoints exist.
//
// Example:
//   var devs: AudioDeviceEntry[16] = [AudioDeviceEntry { .. }; 16];
//   let n = audio_enum_devices(AudioDeviceFlow.Render, devs[..]);
fn audio_enum_devices(flow: AudioDeviceFlow, out: AudioDeviceEntry[:]) -> i64 {
    guard out.len > 0 else { return 0; }
    let flow_i32: i32 = match flow {
        Render => 0,
        Capture => 1,
        All => 2,
    };
    return native_audio_enum_devices(flow_i32, out[0], out.len);
}

fn audio_device_id_valid(buf: const u8[:], len: u8) -> bool {
    let n: i64 = len;
    guard n <= buf.len && n <= AUDIO_DEVICE_ID_CAP else { return false; }
    for i in n {
        if buf[i] == 0 {
            return false;
        }
    }
    return true;
}

fn audio_copy_device_id(dst: u8[:], src: const u8[:]) -> u8, bool {
    guard dst.len >= AUDIO_DEVICE_ID_CAP && src.len <= AUDIO_DEVICE_ID_CAP else {
        return 0, false;
    }
    for b in src {
        if b == 0 {
            return 0, false;
        }
    }
    fill(dst, 0);
    if src.len > 0 {
        dst[0..src.len].copy_from(src);
    }
    return src.len as! u8, true;
}

// Copies `id` into `cfg.device_id` and updates `cfg.device_id_len`.
// Rejects IDs exceeding `128` bytes or containing embedded NUL bytes.
fn set_device_id(cfg: AudioOutputConfig&, id: const u8[:]) -> bool {
    let n, ok = audio_copy_device_id(cfg.device_id[..], id);
    guard ok else { return false; }
    cfg.device_id_len = n;
    return true;
}

// Returns the requested UTF-8 output device ID slice on `cfg`.
inline fn device_id_str(cfg: const AudioOutputConfig&) -> const u8[:] {
    let n = min(cfg.device_id_len as i64, AUDIO_DEVICE_ID_CAP);
    return cfg.device_id[0..n];
}

// Returns true when `cfg` specifies a supported sample rate, channel count, ring size, and device ID.
fn audio_config_valid(cfg: AudioOutputConfig) -> bool {
    guard cfg.sample_rate >= AUDIO_MIN_SAMPLE_RATE && cfg.sample_rate <= AUDIO_MAX_SAMPLE_RATE else {
        return false;
    }
    guard cfg.channels >= AUDIO_MIN_CHANNELS && cfg.channels <= AUDIO_MAX_CHANNELS else {
        return false;
    }
    guard audio_device_id_valid(cfg.device_id, cfg.device_id_len) else {
        return false;
    }
    let _, pow_ok = ring_calc_pow2_frames(cfg.buffer_frames);
    return pow_ok;
}

fn null_slot_alloc(cap_frames: u32, channels: u8) -> i32, u32, bool {
    let total_samples = (cap_frames as i64) * channels;
    guard total_samples > 0 else { return -1, 0, false; }

    var found_idx: i64 = -1;
    for &slot, i in g_null_slots {
        if !slot.active {
            found_idx = i;
            break;
        }
    }

    let sample_slice = g_null_samples.alloc_slice(total_samples);
    let buf_off = g_null_samples.items.range_index(sample_slice, "audio null slice");
    fill(g_null_samples.items[buf_off..(buf_off + total_samples)], 0.0);

    let ring = AudioRingState {
        capacity_frames: cap_frames,
        mask:            cap_frames - 1,
        channels:        channels,
        read_cursor:     0,
        write_cursor:    0,
        overflow_frames: 0,
        underrun_frames: 0,
        initialized:     true,
    };

    if found_idx >= 0 {
        let slot .= g_null_slots[found_idx];
        var next_gen = slot.generation + 1;
        if next_gen == 0 { next_gen = 1; }
        slot.active = true;
        slot.generation = next_gen;
        slot.buf_offset = buf_off;
        slot.buf_len = total_samples;
        slot.played_frames = 0;
        slot.ring = ring;
        g_null_active_cnt += 1;
        return found_idx as! i32, next_gen, true;
    }

    let new_idx = g_null_slots.len;
    g_null_slots.push(NullSinkSlot {
        active:        true,
        generation:    1,
        buf_offset:    buf_off,
        buf_len:       total_samples,
        played_frames: 0,
        ring:          ring,
    });
    g_null_active_cnt += 1;
    return new_idx as! i32, 1, true;
}

fn null_slot_lookup(slot_idx: i32, gen: u32) -> NullSinkSlot? {
    let idx: i64 = slot_idx;
    guard idx >= 0 && idx < g_null_slots.len && gen != 0 else { return null; }
    let slot .= g_null_slots[idx];
    guard slot.active && slot.generation == gen else { return null; }
    return slot;
}

fn null_slot_free(slot_idx: i32, gen: u32) {
    let slot = null_slot_lookup(slot_idx, gen);
    guard slot else { return; }

    let off = slot.buf_offset;
    let len = slot.buf_len;
    var next_gen = slot.generation + 1;
    if next_gen == 0 { next_gen = 1; }
    slot.active = false;
    slot.generation = next_gen;
    slot.buf_offset = 0;
    slot.buf_len = 0;
    slot.played_frames = 0;
    slot.ring = AudioRingState { .. };

    if g_null_active_cnt > 0 {
        g_null_active_cnt -= 1;
    }
    if g_null_active_cnt == 0 {
        g_null_samples.recycle_all();
    } else if len > 0 && off >= 0 && off + len <= g_null_samples.items.len {
        g_null_samples.free_slice(g_null_samples.items[off..(off + len)]);
    }
}

fn open_null_sink(sink: AudioSink&, cfg: AudioOutputConfig, cap_frames: u32) -> bool {
    let slot_idx, gen, ok = null_slot_alloc(cap_frames, cfg.channels);
    guard ok else { return false; }

    sink.config = cfg;
    sink.active_backend = AudioBackend.Null;
    sink.capacity_frames = cap_frames;
    sink.native_handle = 0;
    sink.null_slot = slot_idx;
    sink.null_gen = gen;
    sink.is_open = true;
    sink.paused = false;
    sink.resolved_device_id = [0; 128];
    sink.resolved_device_id_len = 0;
    sink.fallback_used = cfg.device_id_len > 0;
    return true;
}

fn open_native_sink(sink: AudioSink&, cfg: AudioOutputConfig, cap_frames: u32) -> bool {
    let handle = if cfg.device_id_len > 0 {
        native_audio_open_device(cfg.sample_rate, cfg.channels, cap_frames, cfg.device_id_str())
    } else {
        native_audio_open(cfg.sample_rate, cfg.channels, cap_frames)
    };
    guard handle != 0 else { return false; }

    sink.config = cfg;
    sink.active_backend = AudioBackend.OsNative;
    sink.capacity_frames = cap_frames;
    sink.native_handle = handle;
    sink.null_slot = -1;
    sink.null_gen = 0;
    sink.is_open = true;
    sink.paused = false;
    sink.resolved_device_id = [0; 128];
    let rid_len = native_audio_resolved_device_id(handle, sink.resolved_device_id[..]);
    sink.resolved_device_id_len = clamp(rid_len, 0, AUDIO_DEVICE_ID_CAP) as! u8;
    sink.fallback_used = native_audio_fallback_used(handle) != 0;
    return true;
}

// Opens an audio output sink with `cfg`, closing any previously open handle on `sink`.
// For `AudioBackend.Auto`, tries `OsNative` and falls back to `Null` if unavailable.
// For `AudioBackend.OsNative`, returns `false` cleanly if no OS audio device exists.
//
// Example:
//   var sink = audio::AudioSink { .. };
//   assert(sink.open(audio::AudioOutputConfig { backend: audio::AudioBackend.Null, .. }));
fn open(sink: AudioSink&, cfg: AudioOutputConfig = AudioOutputConfig { .. }) -> bool {
    if sink.is_open {
        sink.close();
    }
    guard audio_config_valid(cfg) else { return false; }
    let cap_frames, pow_ok = ring_calc_pow2_frames(cfg.buffer_frames);
    guard pow_ok else { return false; }

    match cfg.backend {
        Null => {
            return open_null_sink(sink, cfg, cap_frames);
        },
        OsNative => {
            return open_native_sink(sink, cfg, cap_frames);
        },
        Auto => {
            if open_native_sink(sink, cfg, cap_frames) {
                return true;
            }
            return open_null_sink(sink, cfg, cap_frames);
        },
    }
}

// Allocates and opens an `AudioSink` with `cfg`, returning `(sink, ok)`.
//
// Example:
//   var sink, ok = audio::audio_open(audio::AudioOutputConfig { .. });
fn audio_open(cfg: AudioOutputConfig = AudioOutputConfig { .. }) -> AudioSink, bool {
    var sink = AudioSink { .. };
    let ok = sink.open(cfg);
    return sink, ok;
}

// Opens `sink` targeting explicit UTF-8 `device_id`, falling back to the default
// endpoint when `device_id` is empty or unavailable (setting `sink.fallback_used`).
//
// Example:
//   assert(sink.open_device(audio::AudioOutputConfig { .. }, dev_id));
fn open_device(
    sink:      AudioSink&,
    cfg:       AudioOutputConfig,
    device_id: const u8[:],
) -> bool {
    var next_cfg = cfg;
    guard next_cfg.set_device_id(device_id) else {
        if sink.is_open {
            sink.close();
        }
        return false;
    }
    return sink.open(next_cfg);
}

// Returns the resolved UTF-8 endpoint ID active on `sink`.
inline fn resolved_device_id_str(sink: const AudioSink&) -> const u8[:] {
    let n = min(sink.resolved_device_id_len as i64, AUDIO_DEVICE_ID_CAP);
    return sink.resolved_device_id[0..n];
}

// Returns true when `sink` fell back to the default endpoint instead of the requested `device_id`.
inline fn used_fallback(sink: const AudioSink&) -> bool {
    return sink.fallback_used;
}

// Closes `sink` and releases its OS audio stream or backing ring-buffer slot.
fn close(sink: AudioSink&) {
    if !sink.is_open {
        return;
    }
    if sink.active_backend == AudioBackend.Null {
        null_slot_free(sink.null_slot, sink.null_gen);
    } else if sink.native_handle != 0 {
        native_audio_close(sink.native_handle);
    }
    sink = AudioSink { .. };
}

// Writes interleaved `f32` PCM frames into `sink`, returning the number of frames queued.
// Excess frames beyond free ring capacity are dropped and counted in `overflow_frames()`.
//
// Example:
//   let wrote = sink.write_f32(interleaved_pcm);
fn write_f32(sink: AudioSink&, interleaved_pcm: const f32[:]) -> i64 {
    guard sink.is_open else { return 0; }
    if sink.active_backend == AudioBackend.Null {
        let slot = null_slot_lookup(sink.null_slot, sink.null_gen);
        guard slot else { return 0; }
        let off = slot.buf_offset;
        let end = off + slot.buf_len;
        guard off >= 0 && end <= g_null_samples.items.len else { return 0; }
        return ring_state_push_frames(slot.ring, g_null_samples.items[off..end], interleaved_pcm);
    }
    return native_audio_write_f32(sink.native_handle, interleaved_pcm);
}

// Pops queued interleaved `f32` PCM frames from an `AudioBackend.Null` sink into `out_pcm`.
// Advances `played_frames()` for `Null` sinks; returns `0` for `AudioBackend.OsNative`.
fn read_f32(sink: AudioSink&, out_pcm: f32[:]) -> i64 {
    guard sink.is_open && sink.active_backend == AudioBackend.Null else { return 0; }
    let slot = null_slot_lookup(sink.null_slot, sink.null_gen);
    guard slot else { return 0; }
    let off = slot.buf_offset;
    let end = off + slot.buf_len;
    guard off >= 0 && end <= g_null_samples.items.len else { return 0; }
    let popped = ring_state_pop_frames(slot.ring, g_null_samples.items[off..end], out_pcm);
    if popped > 0 {
        slot.played_frames += popped as! u64;
    }
    return popped;
}

// Returns the number of frames currently queued in `sink` waiting to be drained or played.
fn queued_frames(sink: const AudioSink&) -> i64 {
    guard sink.is_open else { return 0; }
    if sink.active_backend == AudioBackend.Null {
        let slot = null_slot_lookup(sink.null_slot, sink.null_gen);
        guard slot else { return 0; }
        return ring_state_available_read(slot.ring);
    }
    return native_audio_queued_frames(sink.native_handle);
}

// Returns free capacity (in frames) currently writable into `sink`.
fn available_write(sink: const AudioSink&) -> i64 {
    guard sink.is_open else { return 0; }
    if sink.active_backend == AudioBackend.Null {
        let slot = null_slot_lookup(sink.null_slot, sink.null_gen);
        guard slot else { return 0; }
        return ring_state_available_write(slot.ring);
    }
    return native_audio_available_write(sink.native_handle);
}

// Returns cumulative frames that have actually finished playing (or been read/drained on `Null`).
fn played_frames(sink: const AudioSink&) -> u64 {
    guard sink.is_open else { return 0; }
    if sink.active_backend == AudioBackend.Null {
        let slot = null_slot_lookup(sink.null_slot, sink.null_gen);
        guard slot else { return 0; }
        return slot.played_frames;
    }
    return native_audio_played_frames(sink.native_handle);
}

// Discards all queued unplayed frames in `sink` without advancing `played_frames()`.
fn flush(sink: AudioSink&) {
    guard sink.is_open else { return; }
    if sink.active_backend == AudioBackend.Null {
        let slot = null_slot_lookup(sink.null_slot, sink.null_gen);
        guard slot else { return; }
        let _ = ring_state_flush(slot.ring);
        return;
    }
    native_audio_flush(sink.native_handle);
}

// Waits for queued frames to finish playing on `OsNative`, or consumes and credits `played_frames()` on `Null`.
// Returns `false` if `sink` is closed, paused with pending audio, or times out.
fn drain_pending(sink: AudioSink&, timeout_ms: u32 = 5000) -> bool {
    guard sink.is_open else { return false; }
    if sink.active_backend == AudioBackend.Null {
        let slot = null_slot_lookup(sink.null_slot, sink.null_gen);
        guard slot else { return false; }
        let avail = ring_state_available_read(slot.ring);
        if avail == 0 {
            return true;
        }
        guard !sink.paused else { return false; }
        let drained = ring_state_flush(slot.ring);
        if drained > 0 {
            slot.played_frames += drained as! u64;
        }
        return true;
    }
    if sink.paused {
        return native_audio_queued_frames(sink.native_handle) <= 0;
    }
    return native_audio_drain(sink.native_handle, timeout_ms) != 0;
}

// Pauses playback on `sink`, retaining any queued frames in the ring buffer.
fn pause(sink: AudioSink&) -> bool {
    guard sink.is_open else { return false; }
    if sink.paused {
        return true;
    }
    if sink.active_backend == AudioBackend.Null {
        sink.paused = true;
        return true;
    }
    if native_audio_pause(sink.native_handle) != 0 {
        sink.paused = true;
        return true;
    }
    return false;
}

// Resumes playback on a paused `sink`.
fn resume(sink: AudioSink&) -> bool {
    guard sink.is_open else { return false; }
    if !sink.paused {
        return true;
    }
    if sink.active_backend == AudioBackend.Null {
        sink.paused = false;
        return true;
    }
    if native_audio_resume(sink.native_handle) != 0 {
        sink.paused = false;
        return true;
    }
    return false;
}

// Returns cumulative dropped input frames due to ring buffer overflow.
fn overflow_frames(sink: const AudioSink&) -> u64 {
    guard sink.is_open else { return 0; }
    if sink.active_backend == AudioBackend.Null {
        let slot = null_slot_lookup(sink.null_slot, sink.null_gen);
        guard slot else { return 0; }
        return slot.ring.overflow_frames;
    }
    return native_audio_overflow_frames(sink.native_handle);
}

// Returns cumulative underrun shortfall frames recorded by `sink`.
fn underrun_frames(sink: const AudioSink&) -> u64 {
    guard sink.is_open else { return 0; }
    if sink.active_backend == AudioBackend.Null {
        let slot = null_slot_lookup(sink.null_slot, sink.null_gen);
        guard slot else { return 0; }
        return slot.ring.underrun_frames;
    }
    return native_audio_underrun_frames(sink.native_handle);
}

// Returns the active backend selected for `sink` (or `AudioBackend.Null` when closed).
inline fn backend(sink: const AudioSink&) -> AudioBackend {
    return sink.active_backend;
}

// Returns true while `sink` is open and paused.
inline fn is_paused(sink: const AudioSink&) -> bool {
    return sink.is_open && sink.paused;
}

// Returns the active driver name (`"wasapi"`, `"winmm"`, `"audioqueue"`, `"pulse"`, `"alsa"`, `"null"`, or `"closed"`).
fn native_driver_name(sink: const AudioSink&) -> const u8[:] {
    if !sink.is_open {
        return "closed";
    }
    if sink.active_backend == AudioBackend.Null {
        return "null";
    }
    return match native_audio_backend_kind(sink.native_handle) {
        1 => "wasapi",
        2 => "winmm",
        3 => "audioqueue",
        4 => "pulse",
        5 => "alsa",
        _ => "unknown",
    };
}

// Mixes up to `max_frames` stereo frames from `bus` into `sink` without overflowing `sink`.
// Returns total stereo frames pushed to `sink`.
//
// Example:
//   let pumped = bus.pump_to_sink(sink, 1024);
fn pump_to_sink(
    bus:        MixerBus&,
    sink:       AudioSink&,
    max_frames: i64 = MIXER_BUS_PUMP_CHUNK_FRAMES,
) -> i64 {
    guard bus.initialized && sink.is_open && !sink.paused && max_frames > 0 else {
        return 0;
    }
    guard sink.config.sample_rate == bus.config.sample_rate && sink.config.channels == 2 else {
        return 0;
    }
    let avail = sink.available_write();
    guard avail > 0 else { return 0; }

    var remaining = min(max_frames, avail);
    var total_pumped: i64       = 0;
    var chunk:        f32[2048] = [0.0; 2048];
    while remaining > 0 {
        let req = min(remaining, MIXER_BUS_PUMP_CHUNK_FRAMES);
        let rendered = bus.render_mix(chunk[0..(req * 2)]);
        if rendered <= 0 {
            break;
        }
        let wrote = sink.write_f32(chunk[0..(rendered * 2)]);
        if wrote <= 0 {
            break;
        }
        total_pumped += wrote;
        remaining -= wrote;
        if wrote < rendered || rendered < req {
            break;
        }
    }
    return total_pumped;
}

// ---- Lock-free RAM-only AudioCapture (Endpoint & ProcessLoopback) ----------

// Copies `id` into `cfg.device_id` and updates `cfg.device_id_len`.
// Rejects IDs exceeding `128` bytes or containing embedded NUL bytes.
fn set_device_id(cfg: AudioCaptureConfig&, id: const u8[:]) -> bool {
    let n, ok = audio_copy_device_id(cfg.device_id[..], id);
    guard ok else { return false; }
    cfg.device_id_len = n;
    return true;
}

// Returns the target UTF-8 capture endpoint ID slice on `cfg`.
inline fn device_id_str(cfg: const AudioCaptureConfig&) -> const u8[:] {
    let n = min(cfg.device_id_len as i64, AUDIO_DEVICE_ID_CAP);
    return cfg.device_id[0..n];
}

fn capture_status_from_i32(code: i32) -> CaptureStatus {
    return match code {
        0 => CaptureStatus.Ok,
        1 => CaptureStatus.InvalidConfig,
        2 => CaptureStatus.FeedbackBlocked,
        3 => CaptureStatus.DeviceNotFound,
        4 => CaptureStatus.Unsupported,
        _ => CaptureStatus.InitFailed,
    };
}

// Returns true when `cfg` specifies a valid 48 kHz stereo capture configuration.
fn audio_capture_config_valid(cfg: AudioCaptureConfig) -> bool {
    guard cfg.sample_rate == AUDIO_DEFAULT_SAMPLE_RATE && cfg.channels == AUDIO_DEFAULT_CHANNELS else {
        return false;
    }
    let _, pow_ok = ring_calc_pow2_frames(cfg.buffer_frames);
    guard pow_ok else { return false; }
    match cfg.mode {
        None => {
            return false;
        },
        Endpoint => {
            guard cfg.device_id_len > 0 else { return false; }
            return audio_device_id_valid(cfg.device_id, cfg.device_id_len);
        },
        ProcessLoopback => {
            return cfg.target_pid != 0;
        },
    }
}

// Opens an OS audio capture stream with `cfg`, closing any previously open handle on `cap`.
// Sets `cap.status` on failure (`FeedbackBlocked`, `Unsupported`, `DeviceNotFound`, `InvalidConfig`, `InitFailed`).
//
// Example:
//   var cap = audio::AudioCapture { .. };
//   let ok = cap.open(audio::AudioCaptureConfig { mode: audio::CaptureMode.ProcessLoopback, target_pid: pid, .. });
fn open(cap: AudioCapture&, cfg: AudioCaptureConfig = AudioCaptureConfig { .. }) -> bool {
    if cap.is_open {
        cap.close();
    }
    guard audio_capture_config_valid(cfg) else {
        cap.status = CaptureStatus.InvalidConfig;
        return false;
    }
    let cap_frames, pow_ok = ring_calc_pow2_frames(cfg.buffer_frames);
    guard pow_ok else {
        cap.status = CaptureStatus.InvalidConfig;
        return false;
    }
    let mode_i32: i32 = match cfg.mode {
        None => 0,
        Endpoint => 1,
        ProcessLoopback => 2,
    };
    var raw_status: i32 = 5;
    let handle = native_audio_capture_open(
        mode_i32,
        cfg.sample_rate,
        cfg.channels,
        cap_frames,
        cfg.device_id_str(),
        cfg.target_pid,
        raw_status,
    );
    guard handle != 0 else {
        cap.status = capture_status_from_i32(raw_status);
        cap.is_open = false;
        return false;
    }
    cap.config = cfg;
    cap.mode = cfg.mode;
    cap.status = CaptureStatus.Ok;
    cap.capacity_frames = cap_frames;
    cap.native_handle = handle;
    cap.is_open = true;
    return true;
}

// Opens an `eCapture` endpoint stream targeting `device_id` (`48000 Hz`, `2ch`, `f32`).
// Rejects active render endpoints via `goose_audio_is_active_render_device` (`CaptureStatus.FeedbackBlocked`).
fn open_endpoint(
    cap:           AudioCapture&,
    device_id:     const u8[:],
    buffer_frames: u32 = AUDIO_DEFAULT_BUFFER_FRAMES,
) -> bool {
    var cfg = AudioCaptureConfig {
        mode:          CaptureMode.Endpoint,
        buffer_frames: buffer_frames,
        ..
    };
    guard cfg.set_device_id(device_id) else {
        if cap.is_open {
            cap.close();
        }
        cap.status = CaptureStatus.InvalidConfig;
        return false;
    }
    return cap.open(cfg);
}

// Opens a WASAPI `ProcessLoopback` capture stream for `target_pid`'s process tree.
// Returns `false` with `cap.status == CaptureStatus.Unsupported` on unsupported OS versions.
fn open_process_loopback(
    cap:           AudioCapture&,
    target_pid:    u32,
    buffer_frames: u32 = AUDIO_DEFAULT_BUFFER_FRAMES,
) -> bool {
    return cap.open(AudioCaptureConfig {
        mode:          CaptureMode.ProcessLoopback,
        buffer_frames: buffer_frames,
        target_pid:    target_pid,
        ..
    });
}

// Allocates and opens an `AudioCapture` stream with `cfg`, returning `(cap, ok)`.
fn audio_capture_open(cfg: AudioCaptureConfig = AudioCaptureConfig { .. }) -> AudioCapture, bool {
    var cap = AudioCapture { .. };
    let ok = cap.open(cfg);
    return cap, ok;
}

// Stops capture, zero-fills the RAM capture ring, and releases native OS handles.
fn close(cap: AudioCapture&) {
    if cap.is_open && cap.native_handle != 0 {
        native_audio_capture_close(cap.native_handle);
    }
    cap = AudioCapture { .. };
}

// Pops interleaved stereo `48000 Hz` `f32` frames from `cap` into `out_pcm`, returning frames read.
fn read_f32(cap: AudioCapture&, out_pcm: f32[:]) -> i64 {
    guard cap.is_open && cap.native_handle != 0 else { return 0; }
    return native_audio_capture_read_f32(cap.native_handle, out_pcm);
}

// Returns queued frames currently readable in `cap`.
fn queued_frames(cap: const AudioCapture&) -> i64 {
    guard cap.is_open && cap.native_handle != 0 else { return 0; }
    return native_audio_capture_queued_frames(cap.native_handle);
}

// Returns cumulative capture frames dropped due to ring overflow.
fn overflow_frames(cap: const AudioCapture&) -> u64 {
    guard cap.is_open && cap.native_handle != 0 else { return 0; }
    return native_audio_capture_overflow_frames(cap.native_handle);
}

// Returns cumulative reader shortfall frames observed in `read_f32`.
fn underrun_frames(cap: const AudioCapture&) -> u64 {
    guard cap.is_open && cap.native_handle != 0 else { return 0; }
    return native_audio_capture_underrun_frames(cap.native_handle);
}

// Zero-fills and discards all queued frames in `cap`'s RAM ring.
fn flush(cap: AudioCapture&) {
    guard cap.is_open && cap.native_handle != 0 else { return; }
    native_audio_capture_flush(cap.native_handle);
}

// Returns true when the last capture open attempt failed because the OS lacks support.
inline fn is_unsupported(cap: const AudioCapture&) -> bool {
    return cap.status == CaptureStatus.Unsupported;
}
