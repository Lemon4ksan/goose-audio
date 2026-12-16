// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// Software multi-source audio mixer bus feeding a shared `AudioSink`.
// Supports 16+ concurrent streaming channels/tabs with per-slot SPSC rings,
// click-free linear gain ramping, playbackRate control, 4-point Catmull-Rom
// cubic Hermite stereo resampling, and per-slot played-frame / EOS tracking.
namespace audio;

import std;
import .ring_buffer;

const MIXER_BUS_DEFAULT_SLOTS:       u32 = 32;
const MIXER_BUS_MAX_SLOTS:           u32 = 64;
const MIXER_BUS_DEFAULT_RING_FRAMES: u32 = 65536;
const MIXER_BUS_DEFAULT_RAMP_FRAMES: i64 = 128;
const MIXER_BUS_PUMP_CHUNK_FRAMES:   i64 = 1024;
const MIXER_BUS_MAX_GAIN:            f32 = 16.0;
const MIXER_BUS_MIN_PLAYBACK_RATE:   f64 = 0.0625;
const MIXER_BUS_MAX_PLAYBACK_RATE:   f64 = 16.0;

// Output limiting mode applied at the end of `render_mix`.
enum BusClipMode {
    HardClamp,
    SoftTanh,
}

// Configuration for `MixerBus.init` and `mixer_bus_open`.
struct MixerBusConfig {
    sample_rate:         u32         = AUDIO_DEFAULT_SAMPLE_RATE,
    max_slots:           u32         = MIXER_BUS_DEFAULT_SLOTS,
    default_ring_frames: u32         = MIXER_BUS_DEFAULT_RING_FRAMES,
    master_gain:         f32         = 1.0,
    clip_mode:           BusClipMode = BusClipMode.HardClamp,
}

// Per-channel source stream configuration for `MixerBus.slot_open`.
struct MixerSlotConfig {
    sample_rate:   u32  = AUDIO_DEFAULT_SAMPLE_RATE,
    channels:      u8   = AUDIO_DEFAULT_CHANNELS,
    ring_frames:   u32  = 0,
    volume:        f32  = 1.0,
    muted:         bool = false,
    playback_rate: f64  = 1.0,
    playing:       bool = true,
    live_input:    bool = false,
}

// Linear gain ramp state for click-free volume and mute transitions.
struct MixerGainRamp {
    current:          f32 = 1.0,
    target:           f32 = 1.0,
    step:             f32 = 0.0,
    remaining_frames: i64 = 0,
}

// 4-point Catmull-Rom cubic Hermite stereo resampler state for one mixer slot.
struct MixerHermiteState {
    step_ratio:     f64    = 1.0,
    frac_pos:       f64    = 0.0,
    hist_l:         f32[4] = [0.0; 4],
    hist_r:         f32[4] = [0.0; 4],
    primed:         bool   = false,
    prime_count:    i64    = 0,
    lookahead_real: i64    = 0,
}

// Per-slot streaming ring metadata, gain ramp, resampler, and clock state.
struct MixerSlotState {
    active:         bool              = false,
    generation:     u32               = 1,
    src_rate:       u32               = AUDIO_DEFAULT_SAMPLE_RATE,
    src_channels:   u8                = AUDIO_DEFAULT_CHANNELS,
    playing:        bool              = false,
    muted:          bool              = false,
    live_input:     bool              = false,
    volume:         f32               = 1.0,
    playback_rate:  f64               = 1.0,
    eos:            bool              = false,
    eos_done:       bool              = false,
    buf_offset:     i64               = 0,
    buf_len:        i64               = 0,
    buf_cap:        i64               = 0,
    ring:           AudioRingState    = AudioRingState { .. },
    ramp:           MixerGainRamp     = MixerGainRamp { .. },
    resampler:      MixerHermiteState = MixerHermiteState { .. },
    written_frames: u64               = 0,
    played_frames:  u64               = 0,
}

// Multi-source software mixer bus owning slot states and pooled PCM ring storage.
root struct MixerBus {
    config:                MixerBusConfig      = MixerBusConfig { .. },
    initialized:           bool                = false,
    slot_cap:              i64                 = 0,
    active_slots:          u32                 = 0,
    total_rendered_frames: u64                 = 0,
    master_ramp:           MixerGainRamp       = MixerGainRamp { .. },
    slots:                 MixerSlotState[>..] = [],
    samples:               f32[>..]            = [],
}

inline fn bus_finite_f32(x: f32) -> bool {
    return (x - x) == 0.0;
}

inline fn bus_finite_f64(x: f64) -> bool {
    return (x - x) == 0.0;
}

inline fn bus_sanitize_f32(x: f32) -> f32 {
    return if bus_finite_f32(x) { x } else { 0.0 };
}

inline fn bus_clamp_f32(x: f32) -> f32 {
    guard bus_finite_f32(x) else { return 0.0; }
    return clamp(x, -1.0, 1.0);
}

inline fn bus_tanh_f32(x: f32) -> f32 {
    guard bus_finite_f32(x) else { return 0.0; }
    if x >= 3.0 {
        return 1.0;
    }
    if x <= -3.0 {
        return -1.0;
    }
    let x2 = x * x;
    return x * (27.0 + x2) / (27.0 + 9.0 * x2);
}

inline fn bus_hermite4(y0: f32, y1: f32, y2: f32, y3: f32, t: f32) -> f32 {
    let c0: f32 = y1;
    let c1: f32 = 0.5 * (y2 - y0);
    let c2: f32 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
    let c3: f32 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

inline fn ramp_next_gain(r: MixerGainRamp&) -> f32 {
    if r.remaining_frames <= 0 {
        return bus_sanitize_f32(r.current);
    }
    r.remaining_frames -= 1;
    if r.remaining_frames == 0 {
        r.current = bus_sanitize_f32(r.target);
        r.step = 0.0;
        return r.current;
    }
    r.current = bus_sanitize_f32(r.current) + bus_sanitize_f32(r.step);
    if r.step > 0.0 && r.current > r.target {
        r.current = r.target;
    } else if r.step < 0.0 && r.current < r.target {
        r.current = r.target;
    }
    return r.current;
}

fn ramp_set_target(r: MixerGainRamp&, target_gain: f32, ramp_frames: i64) {
    let clean_target = bus_sanitize_f32(target_gain);
    r.current = bus_sanitize_f32(r.current);
    if ramp_frames <= 0 {
        r.current = clean_target;
        r.target = clean_target;
        r.step = 0.0;
        r.remaining_frames = 0;
        return;
    }
    r.target = clean_target;
    r.step = ((clean_target as f64 - r.current) / ramp_frames) as f32;
    r.remaining_frames = ramp_frames;
}

inline fn bus_make_handle(idx: i64, gen: u32) -> u64 {
    return ((gen as! u64) << 32) | ((idx + 1) as! u64);
}

fn bus_find_slot_idx(bus: const MixerBus&, handle: u64) -> i64 {
    guard bus.initialized && handle != 0 else { return -1; }
    let low = (handle & 0xFFFFFFFF) as! u32;
    let gen = (handle >> 32) as! u32;
    guard low > 0 && gen != 0 else { return -1; }
    let idx: i64 = low - 1;
    guard idx >= 0 && idx < bus.slot_cap && idx < bus.slots.len else { return -1; }
    let slot .= bus.slots[idx];
    guard slot.active && slot.generation == gen else { return -1; }
    return idx;
}

inline fn bus_valid_gain(gain: f32) -> bool {
    return bus_finite_f32(gain) && gain >= 0.0 && gain <= MIXER_BUS_MAX_GAIN;
}

inline fn bus_valid_playback_rate(rate: f64) -> bool {
    return bus_finite_f64(rate) && rate >= MIXER_BUS_MIN_PLAYBACK_RATE && rate <= MIXER_BUS_MAX_PLAYBACK_RATE;
}

// Returns true when `cfg` specifies a valid mixer bus configuration.
fn mixer_bus_config_valid(cfg: MixerBusConfig) -> bool {
    guard cfg.sample_rate >= AUDIO_MIN_SAMPLE_RATE && cfg.sample_rate <= AUDIO_MAX_SAMPLE_RATE else {
        return false;
    }
    guard cfg.max_slots >= 1 && cfg.max_slots <= MIXER_BUS_MAX_SLOTS else {
        return false;
    }
    guard bus_valid_gain(cfg.master_gain) else {
        return false;
    }
    let _, pow_ok = ring_calc_pow2_frames(cfg.default_ring_frames);
    return pow_ok;
}

// Closes all active slots and resets `bus` to uninitialized state, retaining span backing storage.
fn close(bus: MixerBus&) {
    for &slot in bus.slots {
        var next_gen = slot.generation + 1;
        if next_gen == 0 { next_gen = 1; }
        let off = slot.buf_offset;
        let cap = slot.buf_cap;
        slot = MixerSlotState {
            generation: next_gen,
            buf_offset: off,
            buf_cap:    cap,
            ..
        };
    }
    bus.active_slots = 0;
    bus.slot_cap = 0;
    bus.total_rendered_frames = 0;
    bus.initialized = false;
}

// Initializes `bus` with `cfg`, resetting any prior open slots.
//
// Example:
//   var bus = audio::MixerBus { .. };
//   assert(bus.init(audio::MixerBusConfig { .. }));
fn init(bus: MixerBus&, cfg: MixerBusConfig = MixerBusConfig { .. }) -> bool {
    bus.close();
    guard mixer_bus_config_valid(cfg) else { return false; }
    let def_cap, pow_ok = ring_calc_pow2_frames(cfg.default_ring_frames);
    guard pow_ok else { return false; }

    var resolved = cfg;
    resolved.default_ring_frames = def_cap;

    let want_slots: i64 = resolved.max_slots;
    while bus.slots.len < want_slots {
        bus.slots.push(MixerSlotState { .. });
    }
    for i in want_slots {
        var next_gen = bus.slots[i].generation + 1;
        if next_gen == 0 { next_gen = 1; }
        let off = bus.slots[i].buf_offset;
        let cap = bus.slots[i].buf_cap;
        bus.slots[i] = MixerSlotState {
            generation: next_gen,
            buf_offset: off,
            buf_cap:    cap,
            ..
        };
    }

    bus.config = resolved;
    bus.slot_cap = want_slots;
    bus.active_slots = 0;
    bus.total_rendered_frames = 0;
    bus.master_ramp = MixerGainRamp {
        current:          resolved.master_gain,
        target:           resolved.master_gain,
        step:             0.0,
        remaining_frames: 0,
    };
    bus.initialized = true;
    return true;
}

// Sets the bus master output gain with a linear ramp over `ramp_frames` output frames.
fn set_master_gain(
    bus:         MixerBus&,
    gain:        f32,
    ramp_frames: i64 = MIXER_BUS_DEFAULT_RAMP_FRAMES,
) -> bool {
    guard bus.initialized && bus_valid_gain(gain) else { return false; }
    ramp_set_target(bus.master_ramp, gain, ramp_frames);
    return true;
}

// Returns the number of currently open channel slots on `bus`.
inline fn active_slot_count(bus: const MixerBus&) -> u32 {
    return bus.active_slots;
}

// Returns total stereo output frames produced by `bus.render_mix(...)`.
inline fn rendered_frames(bus: const MixerBus&) -> u64 {
    return bus.total_rendered_frames;
}

fn bus_alloc_slot_span(bus: MixerBus&, total_samples: i64) -> i64, i64, i64, bool {
    var fit_idx:   i64 = -1;
    var fit_cap:   i64 = 0;
    var empty_idx: i64 = -1;
    var small_idx: i64 = -1;
    var small_cap: i64 = 0;
    for i in bus.slot_cap {
        let cand .= bus.slots[i];
        if cand.active {
            continue;
        }
        if cand.buf_cap >= total_samples {
            if fit_idx < 0 || cand.buf_cap < fit_cap {
                fit_idx = i;
                fit_cap = cand.buf_cap;
            }
        } else if cand.buf_cap == 0 {
            if empty_idx < 0 {
                empty_idx = i;
            }
        } else if small_idx < 0 || cand.buf_cap < small_cap {
            small_idx = i;
            small_cap = cand.buf_cap;
        }
    }

    if fit_idx >= 0 {
        let buf_off = bus.slots[fit_idx].buf_offset;
        let buf_cap = bus.slots[fit_idx].buf_cap;
        fill(bus.samples[buf_off..(buf_off + total_samples)], 0.0);
        return fit_idx, buf_off, buf_cap, true;
    }

    let found_idx = if empty_idx >= 0 { empty_idx } else { small_idx };
    guard found_idx >= 0 else { return -1, 0, 0, false; }
    let buf_off = bus.samples.len;
    bus.samples.resize(buf_off + total_samples, 0.0);
    return found_idx, buf_off, total_samples, true;
}

// Opens a streaming audio slot on `bus`, returning a non-zero generation-guarded handle (or `0` on failure).
//
// Example:
//   let s1 = bus.slot_open(audio::MixerSlotConfig { sample_rate: 44100, channels: 2, .. });
fn slot_open(bus: MixerBus&, cfg: MixerSlotConfig = MixerSlotConfig { .. }) -> u64 {
    guard bus.initialized else { return 0; }
    guard cfg.sample_rate >= AUDIO_MIN_SAMPLE_RATE && cfg.sample_rate <= AUDIO_MAX_SAMPLE_RATE else {
        return 0;
    }
    guard cfg.channels >= AUDIO_MIN_CHANNELS && cfg.channels <= AUDIO_MAX_CHANNELS else {
        return 0;
    }
    guard bus_valid_gain(cfg.volume) && bus_valid_playback_rate(cfg.playback_rate) else {
        return 0;
    }

    let req_frames = if cfg.ring_frames == 0 { bus.config.default_ring_frames } else { cfg.ring_frames };
    let cap_frames, pow_ok = ring_calc_pow2_frames(req_frames);
    guard pow_ok else { return 0; }

    let total_samples = (cap_frames as i64) * cfg.channels;
    guard total_samples > 0 else { return 0; }

    let found_idx, buf_off, buf_cap, alloc_ok = bus_alloc_slot_span(bus, total_samples);
    guard alloc_ok else { return 0; }

    let slot .= bus.slots[found_idx];
    var next_gen = slot.generation + 1;
    if next_gen == 0 { next_gen = 1; }

    let init_gain: f32 = if cfg.muted { 0.0 } else { cfg.volume };
    let ratio:     f64 = ((cfg.sample_rate as f64) / bus.config.sample_rate) * cfg.playback_rate;

    slot = MixerSlotState {
        active:        true,
        generation:    next_gen,
        src_rate:      cfg.sample_rate,
        src_channels:  cfg.channels,
        playing:       cfg.playing,
        muted:         cfg.muted,
        live_input:    cfg.live_input,
        volume:        cfg.volume,
        playback_rate: cfg.playback_rate,
        eos:           false,
        eos_done:      false,
        buf_offset:    buf_off,
        buf_len:       total_samples,
        buf_cap:       buf_cap,
        ring: AudioRingState {
            capacity_frames: cap_frames,
            mask:            cap_frames - 1,
            channels:        cfg.channels,
            read_cursor:     0,
            write_cursor:    0,
            overflow_frames: 0,
            underrun_frames: 0,
            initialized:     true,
        },
        ramp: MixerGainRamp {
            current:          init_gain,
            target:           init_gain,
            step:             0.0,
            remaining_frames: 0,
        },
        resampler: MixerHermiteState {
            step_ratio: ratio,
            ..
        },
        written_frames: 0,
        played_frames:  0,
    };
    bus.active_slots += 1;
    return bus_make_handle(found_idx, next_gen);
}

// Closes `handle` and marks its slot storage available for reuse.
fn slot_close(bus: MixerBus&, handle: u64) -> bool {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 && idx < bus.slots.len else { return false; }

    let slot .= bus.slots[idx];
    let off = slot.buf_offset;
    let cap = slot.buf_cap;
    var next_gen = slot.generation + 1;
    if next_gen == 0 { next_gen = 1; }

    slot = MixerSlotState {
        generation: next_gen,
        buf_offset: off,
        buf_cap:    cap,
        ..
    };
    if bus.active_slots > 0 {
        bus.active_slots -= 1;
    }
    return true;
}

// Returns true when `handle` refers to an open slot on `bus`.
fn slot_is_open(bus: const MixerBus&, handle: u64) -> bool {
    return bus_find_slot_idx(bus, handle) >= 0;
}

// Pushes interleaved `f32` source PCM frames into `handle`, returning frames accepted.
// Excess frames beyond ring space are dropped and counted in `slot_overflow_frames`.
fn slot_write_f32(bus: MixerBus&, handle: u64, interleaved_pcm: const f32[:]) -> i64 {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 && idx < bus.slots.len else { return 0; }
    let slot .= bus.slots[idx];
    guard !slot.eos else { return 0; }

    let off = slot.buf_offset;
    let end = off + slot.buf_len;
    guard off >= 0 && end <= bus.samples.len else { return 0; }

    let wrote = ring_state_push_frames(slot.ring, bus.samples[off..end], interleaved_pcm);
    if wrote > 0 {
        slot.written_frames += wrote as! u64;
    }
    return wrote;
}

// Returns free capacity (in source frames) currently writable into `handle`.
fn slot_available_write(bus: const MixerBus&, handle: u64) -> i64 {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 && idx < bus.slots.len else { return 0; }
    let slot .= bus.slots[idx];
    if slot.eos {
        return 0;
    }
    return ring_state_available_write(slot.ring);
}

// Returns unplayed source frames queued in `handle` (ring + resampler lookahead).
fn slot_queued_frames(bus: const MixerBus&, handle: u64) -> i64 {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 && idx < bus.slots.len else { return 0; }
    let slot .= bus.slots[idx];
    return ring_state_available_read(slot.ring) + slot.resampler.lookahead_real;
}

// Returns cumulative source frames dropped by ring overflow on `handle`.
fn slot_overflow_frames(bus: const MixerBus&, handle: u64) -> u64 {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 && idx < bus.slots.len else { return 0; }
    return bus.slots[idx].ring.overflow_frames;
}

// Marks end-of-stream on `handle` so trailing frames flush cleanly and `slot_finished` becomes true.
fn slot_mark_eos(bus: MixerBus&, handle: u64) -> bool {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 && idx < bus.slots.len else { return false; }
    let slot .= bus.slots[idx];
    slot.eos = true;
    if ring_state_available_read(slot.ring) == 0 && slot.resampler.lookahead_real == 0 {
        slot.eos_done = true;
    }
    return true;
}

// Discards all queued unplayed source frames in `handle` and resets resampler state (e.g. on seek).
fn slot_flush(bus: MixerBus&, handle: u64) -> bool {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 else { return false; }
    let slot .= bus.slots[idx];
    let _ = ring_state_flush(slot.ring);
    slot.eos = false;
    slot.eos_done = false;
    let ratio = slot.resampler.step_ratio;
    slot.resampler = MixerHermiteState { step_ratio: ratio, .. };
    return true;
}

// Sets the source played-frame clock on `handle` (e.g. after seeking to a target source frame).
fn slot_set_played_frames(bus: MixerBus&, handle: u64, frames: u64) -> bool {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 else { return false; }
    bus.slots[idx].played_frames = frames;
    return true;
}

// Starts or resumes mixing for `handle`.
fn slot_play(bus: MixerBus&, handle: u64) -> bool {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 else { return false; }
    bus.slots[idx].playing = true;
    return true;
}

// Pauses mixing for `handle`, preserving buffered source PCM and resampler phase.
fn slot_pause(bus: MixerBus&, handle: u64) -> bool {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 else { return false; }
    bus.slots[idx].playing = false;
    return true;
}

// Returns true when `handle` is open and currently playing.
fn slot_is_playing(bus: const MixerBus&, handle: u64) -> bool {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 else { return false; }
    return bus.slots[idx].playing;
}

fn slot_apply_gain(
    slot:        MixerSlotState&,
    volume:      f32,
    muted:       bool,
    ramp_frames: i64,
) -> bool {
    guard bus_valid_gain(volume) else { return false; }
    slot.volume = volume;
    slot.muted = muted;
    let target: f32 = if muted { 0.0 } else { volume };
    ramp_set_target(slot.ramp, target, ramp_frames);
    return true;
}

// Updates both `volume` and `muted` on `handle` with a click-free linear gain ramp.
fn slot_set_gain(
    bus:         MixerBus&,
    handle:      u64,
    volume:      f32,
    muted:       bool,
    ramp_frames: i64 = MIXER_BUS_DEFAULT_RAMP_FRAMES,
) -> bool {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 else { return false; }
    return slot_apply_gain(bus.slots[idx], volume, muted, ramp_frames);
}

// Updates `volume` on `handle` with a click-free linear gain ramp.
fn slot_set_volume(
    bus:         MixerBus&,
    handle:      u64,
    volume:      f32,
    ramp_frames: i64 = MIXER_BUS_DEFAULT_RAMP_FRAMES,
) -> bool {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 else { return false; }
    let slot .= bus.slots[idx];
    return slot_apply_gain(slot, volume, slot.muted, ramp_frames);
}

// Updates `muted` on `handle` with a click-free linear gain ramp.
fn slot_set_muted(
    bus:         MixerBus&,
    handle:      u64,
    muted:       bool,
    ramp_frames: i64 = MIXER_BUS_DEFAULT_RAMP_FRAMES,
) -> bool {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 else { return false; }
    let slot .= bus.slots[idx];
    return slot_apply_gain(slot, slot.volume, muted, ramp_frames);
}

// Sets `playback_rate` (`[0.0625, 16.0]`) on `handle`, preserving fractional phase.
fn slot_set_playback_rate(bus: MixerBus&, handle: u64, playback_rate: f64) -> bool {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 && bus_valid_playback_rate(playback_rate) else { return false; }
    let slot .= bus.slots[idx];
    slot.playback_rate = playback_rate;
    slot.resampler.step_ratio = ((slot.src_rate as f64) / bus.config.sample_rate) * playback_rate;
    return true;
}

// Returns cumulative source frames pushed into `handle` via `slot_write_f32`.
fn slot_written_frames(bus: const MixerBus&, handle: u64) -> u64 {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 else { return 0; }
    return bus.slots[idx].written_frames;
}

// Returns cumulative source frames rendered/played by `handle`.
fn slot_played_frames(bus: const MixerBus&, handle: u64) -> u64 {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 else { return 0; }
    return bus.slots[idx].played_frames;
}

// Returns true when `handle` has reached end-of-stream and all queued frames finished rendering.
fn slot_finished(bus: const MixerBus&, handle: u64) -> bool {
    let idx = bus_find_slot_idx(bus, handle);
    guard idx >= 0 else { return false; }
    let slot .= bus.slots[idx];
    return slot.eos && slot.eos_done;
}

// ---- Resampler & per-slot mix inner loop -----------------------------------

inline fn slot_shift_history(rs: MixerHermiteState&, l: f32, r: f32) {
    rs.hist_l[0] = rs.hist_l[1];
    rs.hist_l[1] = rs.hist_l[2];
    rs.hist_l[2] = rs.hist_l[3];
    rs.hist_l[3] = l;
    rs.hist_r[0] = rs.hist_r[1];
    rs.hist_r[1] = rs.hist_r[2];
    rs.hist_r[2] = rs.hist_r[3];
    rs.hist_r[3] = r;
}

fn slot_prime_resampler(slot: MixerSlotState&, ring_buf: const f32[:]) -> bool {
    let rs .= slot.resampler;
    while !rs.primed {
        let smp = ring_state_pop_stereo_one(slot.ring, ring_buf);
        if smp.ok {
            let l = smp.l;
            let r = smp.r;
            if rs.prime_count <= 0 {
                let prev_l = rs.hist_l[0];
                let prev_r = rs.hist_r[0];
                rs.hist_l = [prev_l, l, l, l];
                rs.hist_r = [prev_r, r, r, r];
                rs.prime_count = 1;
                rs.lookahead_real = 1;
            } else if rs.prime_count == 1 {
                rs.hist_l[2] = l;
                rs.hist_l[3] = l;
                rs.hist_r[2] = r;
                rs.hist_r[3] = r;
                rs.prime_count = 2;
                rs.lookahead_real = 2;
            } else {
                rs.hist_l[3] = l;
                rs.hist_r[3] = r;
                rs.prime_count = 3;
                rs.lookahead_real = 3;
                rs.primed = true;
            }
            continue;
        }
        if !slot.eos {
            if !slot.live_input {
                return false;
            }
            slot.ring.underrun_frames += 1;
            if rs.prime_count == 0 {
                rs.hist_l = [0.0; 4];
                rs.hist_r = [0.0; 4];
                rs.lookahead_real = 0;
            } else if rs.prime_count == 1 {
                rs.hist_l[2] = 0.0;
                rs.hist_l[3] = 0.0;
                rs.hist_r[2] = 0.0;
                rs.hist_r[3] = 0.0;
            } else {
                rs.hist_l[3] = 0.0;
                rs.hist_r[3] = 0.0;
            }
            rs.primed = true;
            break;
        }
        if rs.prime_count == 0 {
            slot.eos_done = true;
            return false;
        }
        if rs.prime_count == 1 {
            rs.hist_l[2] = 0.0;
            rs.hist_l[3] = 0.0;
            rs.hist_r[2] = 0.0;
            rs.hist_r[3] = 0.0;
        } else {
            rs.hist_l[3] = 0.0;
            rs.hist_r[3] = 0.0;
        }
        rs.primed = true;
    }
    return true;
}

fn slot_advance_frac(slot: MixerSlotState&, ring_buf: const f32[:]) -> bool {
    let rs .= slot.resampler;
    while rs.frac_pos >= 1.0 {
        let smp = ring_state_pop_stereo_one(slot.ring, ring_buf);
        if smp.ok {
            slot_shift_history(rs, smp.l, smp.r);
            if rs.lookahead_real > 0 {
                slot.played_frames += 1;
            } else {
                rs.lookahead_real = 1;
            }
            rs.frac_pos -= 1.0;
            continue;
        }
        if !slot.eos {
            if !slot.live_input {
                return false;
            }
            slot_shift_history(rs, 0.0, 0.0);
            slot.ring.underrun_frames += 1;
            if rs.lookahead_real > 0 {
                slot.played_frames += 1;
                rs.lookahead_real -= 1;
            }
            rs.frac_pos -= 1.0;
            continue;
        }
        slot_shift_history(rs, 0.0, 0.0);
        if rs.lookahead_real > 0 {
            slot.played_frames += 1;
            rs.lookahead_real -= 1;
        }
        rs.frac_pos -= 1.0;
        if rs.lookahead_real == 0 {
            slot.eos_done = true;
            return true;
        }
    }
    return true;
}

fn slot_mix_unity(
    slot:       MixerSlotState&,
    ring_buf:   const f32[:],
    out_pcm:    f32[:],
    max_frames: i64,
) -> i64 {
    let avail = ring_state_available_read(slot.ring);
    if avail <= 0 {
        if slot.eos {
            slot.eos_done = true;
            return 0;
        }
        guard slot.live_input else { return 0; }
    }
    let ch:       i64 = slot.src_channels;
    let mask_u64: u64 = slot.ring.mask;
    let n = min(avail, max_frames);
    let out_count = if slot.live_input && !slot.eos { max_frames } else { n };
    guard out_count > 0 && out_count * 2 <= out_pcm.len else { return 0; }

    var last_l: f32 = slot.resampler.hist_l[0];
    var last_r: f32 = slot.resampler.hist_r[0];
    for f in n {
        let slot_idx = ((slot.ring.read_cursor + (f as! u64)) & mask_u64) as! i64;
        let l, r = ring_read_stereo_slot(ring_buf, slot_idx, ch);
        let g = ramp_next_gain(slot.ramp);
        let out_off = f * 2;
        out_pcm[out_off] += l * g;
        out_pcm[out_off + 1] += r * g;
        last_l = l;
        last_r = r;
    }
    if n > 0 {
        slot.ring.read_cursor += n as! u64;
        slot.played_frames += n as! u64;
    }
    if out_count > n {
        for _ in n..out_count {
            let _ = ramp_next_gain(slot.ramp);
        }
        slot.ring.underrun_frames += (out_count - n) as! u64;
        last_l = 0.0;
        last_r = 0.0;
    }
    slot.resampler.hist_l[0] = last_l;
    slot.resampler.hist_r[0] = last_r;

    if slot.eos && ring_state_available_read(slot.ring) == 0 {
        slot.eos_done = true;
    }
    return out_count;
}

fn slot_mix_into(
    slot:       MixerSlotState&,
    ring_buf:   const f32[:],
    out_pcm:    f32[:],
    bus_rate:   u32,
    max_frames: i64,
) -> i64 {
    guard slot.active && slot.playing && !slot.eos_done && max_frames > 0 else { return 0; }
    let ch:  i64 = slot.src_channels;
    let cap: i64 = slot.ring.capacity_frames;
    guard ring_buf.len == cap * ch && out_pcm.len >= max_frames * 2 else { return 0; }

    let rs .= slot.resampler;
    if slot.src_rate == bus_rate && slot.playback_rate == 1.0 && rs.frac_pos == 0.0 && rs.lookahead_real == 0 {
        return slot_mix_unity(slot, ring_buf, out_pcm, max_frames);
    }

    guard bus_finite_f64(rs.step_ratio) && rs.step_ratio > 0.0 else { return 0; }
    guard bus_finite_f64(rs.frac_pos) && rs.frac_pos >= 0.0 else {
        rs.frac_pos = 0.0;
        return 0;
    }

    if !rs.primed {
        guard slot_prime_resampler(slot, ring_buf) else { return 0; }
    }

    var out_idx: i64 = 0;
    while out_idx < max_frames {
        if !slot_advance_frac(slot, ring_buf) {
            break;
        }
        if slot.eos_done || (slot.eos && rs.lookahead_real == 0) {
            slot.eos_done = true;
            break;
        }
        let t: f32 = rs.frac_pos as f32;
        let l_out = bus_hermite4(rs.hist_l[0], rs.hist_l[1], rs.hist_l[2], rs.hist_l[3], t);
        let r_out = bus_hermite4(rs.hist_r[0], rs.hist_r[1], rs.hist_r[2], rs.hist_r[3], t);
        let g = ramp_next_gain(slot.ramp);
        let out_off = out_idx * 2;
        out_pcm[out_off] += l_out * g;
        out_pcm[out_off + 1] += r_out * g;
        out_idx += 1;
        rs.frac_pos += rs.step_ratio;
    }

    if slot.eos && !slot.eos_done && ring_state_available_read(slot.ring) == 0 && rs.frac_pos >= 1.0 {
        let _ = slot_advance_frac(slot, ring_buf);
    }
    if slot.eos && !slot.eos_done && rs.lookahead_real == 0 && ring_state_available_read(slot.ring) == 0 {
        slot.eos_done = true;
    }
    return out_idx;
}

fn finalize_mix_frames(
    out_pcm:     f32[:],
    frames:      i64,
    master_ramp: MixerGainRamp&,
    clip_mode:   BusClipMode,
) {
    guard frames > 0 && frames * 2 <= out_pcm.len else { return; }
    if master_ramp.remaining_frames <= 0 {
        let mg = bus_sanitize_f32(master_ramp.current);
        for i in (frames * 2) {
            let scaled = out_pcm[i] * mg;
            out_pcm[i] = match clip_mode {
                HardClamp => bus_clamp_f32(scaled),
                SoftTanh => bus_tanh_f32(scaled),
            };
        }
        return;
    }
    for f in frames {
        let mg = ramp_next_gain(master_ramp);
        let off = f * 2;
        let l = out_pcm[off] * mg;
        let r = out_pcm[off + 1] * mg;
        match clip_mode {
            HardClamp => {
                out_pcm[off] = bus_clamp_f32(l);
                out_pcm[off + 1] = bus_clamp_f32(r);
            },
            SoftTanh => {
                out_pcm[off] = bus_tanh_f32(l);
                out_pcm[off + 1] = bus_tanh_f32(r);
            },
        }
    }
}

// Mixes all active playing slots into `out_interleaved_f32` (stereo interleaved),
// applying per-slot resamplers, gain ramps, master gain, and output limiting.
// Returns the number of stereo frames mixed (`0` when all slots are idle/paused/empty).
//
// Example:
//   let n = bus.render_mix(out_buf);
fn render_mix(bus: MixerBus&, out_interleaved_f32: f32[:]) -> i64 {
    guard bus.initialized else { return 0; }
    let out_frames = out_interleaved_f32.len / 2;
    guard out_frames > 0 else { return 0; }

    let out_view = out_interleaved_f32[0..(out_frames * 2)];
    fill(out_view, 0.0);

    var max_rendered: i64 = 0;
    for i in bus.slot_cap {
        if i >= bus.slots.len {
            break;
        }
        let slot .= bus.slots[i];
        if !slot.active || !slot.playing || slot.eos_done {
            continue;
        }
        let off = slot.buf_offset;
        let end = off + slot.buf_len;
        if off < 0 || end > bus.samples.len {
            continue;
        }
        let n = slot_mix_into(
            slot,
            bus.samples[off..end],
            out_view,
            bus.config.sample_rate,
            out_frames,
        );
        if n > max_rendered {
            max_rendered = n;
        }
    }

    guard max_rendered > 0 else { return 0; }
    finalize_mix_frames(out_view, max_rendered, bus.master_ramp, bus.config.clip_mode);
    bus.total_rendered_frames += max_rendered as! u64;
    return max_rendered;
}
