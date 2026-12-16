// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// Pure-Goose lock-free SPSC ring buffer for interleaved f32 audio frames.
// Zero heap allocations: pre-allocated once on Goose's data stack with
// power-of-two capacity, monotonic u64 cursors, and overflow/underrun tracking.
namespace audio;

import std;

// Audio stream and ring-buffer validation bounds and defaults.
const AUDIO_DEFAULT_SAMPLE_RATE:   u32 = 48000;
const AUDIO_MIN_SAMPLE_RATE:       u32 = 8000;
const AUDIO_MAX_SAMPLE_RATE:       u32 = 192000;
const AUDIO_DEFAULT_CHANNELS:      u8  = 2;
const AUDIO_MIN_CHANNELS:          u8  = 1;
const AUDIO_MAX_CHANNELS:          u8  = 8;
const AUDIO_DEFAULT_BUFFER_FRAMES: u32 = 2048;
const AUDIO_RING_MIN_FRAMES:       u32 = 2;
const AUDIO_RING_MAX_FRAMES:       u32 = 1 << 20;
const AUDIO_INV_SQRT2_F32:         f32 = 0.70710678;

// Plain metadata and monotonic cursor state for an interleaved f32 SPSC ring buffer.
struct AudioRingState {
    capacity_frames: u32  = 0,
    mask:            u32  = 0,
    channels:        u8   = AUDIO_DEFAULT_CHANNELS,
    read_cursor:     u64  = 0,
    write_cursor:    u64  = 0,
    overflow_frames: u64  = 0,
    underrun_frames: u64  = 0,
    initialized:     bool = false,
}

// Pure-Goose lock-free SPSC interleaved f32 ring buffer owning its data-stack buffer.
root struct AudioRingBuffer {
    state:   AudioRingState = AudioRingState { .. },
    samples: f32[>..]       = [],
}

// Rounds `min_frames` up to a power of two within `[AUDIO_RING_MIN_FRAMES, AUDIO_RING_MAX_FRAMES]`.
//
// Example:
//   ring_calc_pow2_frames(1500) -> 2048, true
fn ring_calc_pow2_frames(min_frames: u32) -> u32, bool {
    guard min_frames > 0 && min_frames <= AUDIO_RING_MAX_FRAMES else {
        return 0, false;
    }
    var cap: u32 = AUDIO_RING_MIN_FRAMES;
    while cap < min_frames {
        cap <<= 1;
    }
    return cap, true;
}

// Copies `count` f32 samples from `src[src_off..]` into `dst[dst_off..]` with static BCE.
checkfree fn ring_copy_span(
    dst:     f32[:],
    dst_off: i64,
    src:     const f32[:],
    src_off: i64,
    count:   i64,
) {
    guard count > 0 && dst_off >= 0 && src_off >= 0 else { return; }
    let dst_end = dst_off + count;
    let src_end = src_off + count;
    guard dst_end >= dst_off && src_end >= src_off else { return; }
    guard dst_end <= dst.len && src_end <= src.len else { return; }
    dst[dst_off..dst_end].copy_from(src[src_off..src_end]);
}

// Copies `frames` interleaved PCM frames from `pcm` into `ring` starting at `start_slot`,
// wrapping cleanly across the end of the power-of-two ring buffer.
checkfree fn ring_copy_to_buf(
    ring:       f32[:],
    pcm:        const f32[:],
    start_slot: i64,
    cap_frames: i64,
    frames:     i64,
    ch:         i64,
) {
    guard ch >= 1 && cap_frames >= 1 && frames > 0 else { return; }
    guard start_slot >= 0 && start_slot < cap_frames else { return; }
    let first_frames = min(frames, cap_frames - start_slot);
    let second_frames = frames - first_frames;
    let first_samples = first_frames * ch;
    let second_samples = second_frames * ch;
    let ring_off = start_slot * ch;
    ring_copy_span(ring, ring_off, pcm, 0, first_samples);
    ring_copy_span(ring, 0, pcm, first_samples, second_samples);
}

// Copies `frames` interleaved PCM frames out of `ring` starting at `start_slot` into `out`.
checkfree fn ring_copy_from_buf(
    out:        f32[:],
    ring:       const f32[:],
    start_slot: i64,
    cap_frames: i64,
    frames:     i64,
    ch:         i64,
) {
    guard ch >= 1 && cap_frames >= 1 && frames > 0 else { return; }
    guard start_slot >= 0 && start_slot < cap_frames else { return; }
    let first_frames = min(frames, cap_frames - start_slot);
    let second_frames = frames - first_frames;
    let first_samples = first_frames * ch;
    let second_samples = second_frames * ch;
    let ring_off = start_slot * ch;
    ring_copy_span(out, 0, ring, ring_off, first_samples);
    ring_copy_span(out, first_samples, ring, 0, second_samples);
}

// Returns the number of queued frames currently readable in `st`.
inline fn ring_state_available_read(st: const AudioRingState&) -> i64 {
    guard st.initialized && st.write_cursor >= st.read_cursor else { return 0; }
    let queued = st.write_cursor - st.read_cursor;
    let cap: u64 = st.capacity_frames;
    return min(queued, cap) as! i64;
}

// Returns the number of vacant frames currently writable in `st`.
inline fn ring_state_available_write(st: const AudioRingState&) -> i64 {
    guard st.initialized else { return 0; }
    let cap: u64 = st.capacity_frames;
    let queued = if st.write_cursor >= st.read_cursor {
        min(st.write_cursor - st.read_cursor, cap)
    } else {
        cap
    };
    return (cap - queued) as! i64;
}

// Resets cursors and overflow/underrun counters and zeroes sample storage.
fn ring_state_reset(st: AudioRingState&, ring: f32[:]) {
    st.read_cursor = 0;
    st.write_cursor = 0;
    st.overflow_frames = 0;
    st.underrun_frames = 0;
    if ring.len > 0 {
        fill(ring, 0.0);
    }
}

// Pushes whole interleaved frames from `pcm` into `ring`, returning frames written.
// Excess frames that exceed `available_write` are dropped and added to `st.overflow_frames`.
//
// Example:
//   let n = ring_state_push_frames(st, buf, pcm_f32);
fn ring_state_push_frames(st: AudioRingState&, ring: f32[:], pcm: const f32[:]) -> i64 {
    guard st.initialized && st.channels >= AUDIO_MIN_CHANNELS else { return 0; }
    let ch:  i64 = st.channels;
    let cap: i64 = st.capacity_frames;
    guard ring.len == cap * ch else { return 0; }

    let in_frames = pcm.len / ch;
    guard in_frames > 0 else { return 0; }

    let avail = ring_state_available_write(st);
    let to_write = min(in_frames, avail);
    if in_frames > to_write {
        st.overflow_frames += (in_frames - to_write) as! u64;
    }
    guard to_write > 0 else { return 0; }

    let mask_u64: u64 = st.mask;
    let start_slot = (st.write_cursor & mask_u64) as! i64;
    ring_copy_to_buf(ring, pcm, start_slot, cap, to_write, ch);
    st.write_cursor += to_write as! u64;
    return to_write;
}

// Pops up to `out.len / channels` interleaved frames from `ring` into `out`, returning frames read.
// Any shortfall against the requested frame count is added to `st.underrun_frames`.
//
// Example:
//   let n = ring_state_pop_frames(st, buf, out_f32);
fn ring_state_pop_frames(st: AudioRingState&, ring: const f32[:], out: f32[:]) -> i64 {
    guard st.initialized && st.channels >= AUDIO_MIN_CHANNELS else { return 0; }
    let ch:  i64 = st.channels;
    let cap: i64 = st.capacity_frames;
    guard ring.len == cap * ch else { return 0; }

    let out_frames = out.len / ch;
    guard out_frames > 0 else { return 0; }

    let avail = ring_state_available_read(st);
    let to_read = min(out_frames, avail);
    if out_frames > to_read {
        st.underrun_frames += (out_frames - to_read) as! u64;
    }
    guard to_read > 0 else { return 0; }

    let mask_u64: u64 = st.mask;
    let start_slot = (st.read_cursor & mask_u64) as! i64;
    ring_copy_from_buf(out, ring, start_slot, cap, to_read, ch);
    st.read_cursor += to_read as! u64;
    return to_read;
}

// Advances `read_cursor` by up to `max_frames` without copying samples, returning frames discarded.
fn ring_state_discard_frames(st: AudioRingState&, max_frames: i64) -> i64 {
    guard st.initialized && max_frames > 0 else { return 0; }
    let avail = ring_state_available_read(st);
    let to_drop = min(max_frames, avail);
    guard to_drop > 0 else { return 0; }
    st.read_cursor += to_drop as! u64;
    return to_drop;
}

// Discards all currently queued frames in `st` without counting underruns, returning frames discarded.
fn ring_state_flush(st: AudioRingState&) -> i64 {
    guard st.initialized else { return 0; }
    let avail = ring_state_available_read(st);
    if avail > 0 {
        st.read_cursor += avail as! u64;
    }
    return avail;
}

// Returns `x` when finite (not NaN or +/-Inf), else `0.0`.
inline fn ring_finite_or_zero(x: f32) -> f32 {
    return if (x - x) == 0.0 { x } else { 0.0 };
}

// Reads one interleaved frame at `slot_idx` from `ring` (`ch` in `[1..8]`) and folds it to stereo `(l, r)`.
// Non-finite samples are sanitized to `0.0`.
checkfree fn ring_read_stereo_slot(
    ring:     const f32[:],
    slot_idx: i64,
    ch:       i64,
) -> f32, f32 {
    guard ch >= 1 && slot_idx >= 0 else { return 0.0, 0.0; }
    let off = slot_idx * ch;
    guard off >= 0 else { return 0.0, 0.0; }
    if ch == 1 {
        guard off < ring.len else { return 0.0, 0.0; }
        let m = ring_finite_or_zero(ring[off]);
        return m, m;
    }
    let off1 = off + 1;
    guard off < ring.len && off1 > off && off1 < ring.len else { return 0.0, 0.0; }
    let l0 = ring_finite_or_zero(ring[off]);
    let r0 = ring_finite_or_zero(ring[off1]);
    if ch == 2 {
        return l0, r0;
    }
    if ch == 3 {
        guard off + 3 <= ring.len else { return l0, r0; }
        let c = ring_finite_or_zero(ring[off + 2]) * AUDIO_INV_SQRT2_F32;
        return l0 + c, r0 + c;
    }
    if ch == 4 {
        guard off + 4 <= ring.len else { return l0, r0; }
        let rl = ring_finite_or_zero(ring[off + 2]) * AUDIO_INV_SQRT2_F32;
        let rr = ring_finite_or_zero(ring[off + 3]) * AUDIO_INV_SQRT2_F32;
        return l0 + rl, r0 + rr;
    }
    if ch == 5 {
        guard off + 5 <= ring.len else { return l0, r0; }
        let c = ring_finite_or_zero(ring[off + 2]) * AUDIO_INV_SQRT2_F32;
        let ls = ring_finite_or_zero(ring[off + 3]) * AUDIO_INV_SQRT2_F32;
        let rs = ring_finite_or_zero(ring[off + 4]) * AUDIO_INV_SQRT2_F32;
        return l0 + c + ls, r0 + c + rs;
    }
    guard off + 6 <= ring.len else { return l0, r0; }
    let c = ring_finite_or_zero(ring[off + 2]) * AUDIO_INV_SQRT2_F32;
    let ls = ring_finite_or_zero(ring[off + 4]) * AUDIO_INV_SQRT2_F32;
    let rs = ring_finite_or_zero(ring[off + 5]) * AUDIO_INV_SQRT2_F32;
    return l0 + c + ls, r0 + c + rs;
}

struct AudioRingSample {
    l:  f32  = 0.0,
    r:  f32  = 0.0,
    ok: bool = false,
}

// Pops one frame from `(st, ring)` folded into sanitized stereo `AudioRingSample`.
inline fn ring_state_pop_stereo_one(st: AudioRingState&, ring: const f32[:]) -> AudioRingSample {
    let avail = ring_state_available_read(st);
    guard avail > 0 else { return AudioRingSample { .. }; }
    let ch:       i64 = st.channels;
    let mask_u64: u64 = st.mask;
    let slot_idx = (st.read_cursor & mask_u64) as! i64;
    let l, r = ring_read_stereo_slot(ring, slot_idx, ch);
    st.read_cursor += 1;
    return AudioRingSample { l: l, r: r, ok: true };
}

// Initializes `rb` for `min_frames` (rounded up to a power of two) and `channels` interleaved channels.
// Pre-sizes data-stack storage once with zero heap allocations.
//
// Example:
//   var rb = AudioRingBuffer { .. };
//   assert(rb.init(2048, 2));
fn init(
    rb:         AudioRingBuffer&,
    min_frames: u32 = AUDIO_DEFAULT_BUFFER_FRAMES,
    channels:   u8  = AUDIO_DEFAULT_CHANNELS,
) -> bool {
    guard channels >= AUDIO_MIN_CHANNELS && channels <= AUDIO_MAX_CHANNELS else {
        return false;
    }
    let cap, ok = ring_calc_pow2_frames(min_frames);
    guard ok else { return false; }

    let total_samples = (cap as i64) * channels;
    rb.samples.resize(total_samples, 0.0);
    if total_samples > 0 {
        fill(rb.samples[..], 0.0);
    }
    rb.state = AudioRingState {
        capacity_frames: cap,
        mask:            cap - 1,
        channels:        channels,
        read_cursor:     0,
        write_cursor:    0,
        overflow_frames: 0,
        underrun_frames: 0,
        initialized:     true,
    };
    return true;
}

// Resets cursors and overflow/underrun counters while retaining allocated ring storage.
inline fn reset(rb: AudioRingBuffer&) {
    ring_state_reset(rb.state, rb.samples[..]);
}

// Pushes whole interleaved frames from `interleaved` into `rb`, returning frames written.
inline fn push_frames(rb: AudioRingBuffer&, interleaved: const f32[:]) -> i64 {
    return ring_state_push_frames(rb.state, rb.samples[..], interleaved);
}

// Pops whole interleaved frames from `rb` into `out_interleaved`, returning frames read.
inline fn pop_frames(rb: AudioRingBuffer&, out_interleaved: f32[:]) -> i64 {
    return ring_state_pop_frames(rb.state, rb.samples[..], out_interleaved);
}

// Discards up to `max_frames` queued frames from `rb` without copying samples.
inline fn discard_frames(rb: AudioRingBuffer&, max_frames: i64) -> i64 {
    return ring_state_discard_frames(rb.state, max_frames);
}

// Returns the number of queued frames available to read from `rb`.
inline fn available_read(rb: const AudioRingBuffer&) -> i64 {
    return ring_state_available_read(rb.state);
}

// Returns the number of vacant frames available to write into `rb`.
inline fn available_write(rb: const AudioRingBuffer&) -> i64 {
    return ring_state_available_write(rb.state);
}

// Returns the power-of-two frame capacity of `rb`.
inline fn capacity(rb: const AudioRingBuffer&) -> u32 {
    return rb.state.capacity_frames;
}

// Returns the channel count of `rb`.
inline fn channels(rb: const AudioRingBuffer&) -> u8 {
    return rb.state.channels;
}

// Returns cumulative dropped input frames due to ring overflow.
inline fn overflow_count(rb: const AudioRingBuffer&) -> u64 {
    return rb.state.overflow_frames;
}

// Returns cumulative shortfall frames recorded during `pop_frames` underruns.
inline fn underrun_count(rb: const AudioRingBuffer&) -> u64 {
    return rb.state.underrun_frames;
}

// Returns the monotonic consumer cursor (total frames popped or discarded).
inline fn read_cursor(rb: const AudioRingBuffer&) -> u64 {
    return rb.state.read_cursor;
}

// Returns the monotonic producer cursor (total frames pushed).
inline fn write_cursor(rb: const AudioRingBuffer&) -> u64 {
    return rb.state.write_cursor;
}

// Returns true once `rb.init(...)` has succeeded.
inline fn is_initialized(rb: const AudioRingBuffer&) -> bool {
    return rb.state.initialized;
}
