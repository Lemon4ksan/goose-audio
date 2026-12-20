// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// Zero-allocation pump bridge connecting `audio::MixerBus` to `audio_engine::step`.
// Unlike `audio.goose`'s `pump_to_sink`, this adapter uses a caller-owned `scratch`
// slice instead of a fixed stack array and routes frames through `step`.
namespace audio_engine;

import std;
import ring_buffer;
import mixer_bus;
import .ir;
import .step;
import .adapter_null;

// Renders up to `max_frames` stereo frames from `bus` into caller-owned `scratch`,
// then dispatches `AudioInput.WritePcm` through `step`.
// Returns `(frames_rendered, fx_written, status)`.
fn mixer_pump_step(
    bus:        audio::MixerBus&,
    st:         AudioEngineState&,
    scratch:    f32[:],
    out_fx:     AudioEffect[:],
    max_frames: i64,
    now_ns:     u64,
) -> i64, i64, EngineStatus {
    if now_ns > st.clock_ns {
        let _tick_fx, _tick_st = step(st, AudioInput.Tick { now_ns: now_ns }, scratch[0..0], out_fx[0..0]);
    }
    guard bus.initialized && st.phase == EnginePhase.Active && max_frames > 0 else {
        return 0, 0, EngineStatus.InvalidState;
    }
    guard st.rate_hz == bus.config.sample_rate && st.channels == 2 else {
        return 0, 0, EngineStatus.InvalidRate;
    }

    let avail = audio::ring_state_available_write(st.ring);
    let scratch_frames = scratch.len / 2;
    let want = min(min(max_frames, avail), scratch_frames);
    guard want > 0 else {
        return 0, 0, EngineStatus.RingFull;
    }

    let rendered = bus.render_mix(scratch[0..(want * 2)]);
    guard rendered > 0 else {
        return 0, 0, EngineStatus.Ok;
    }

    let win = FrameWindow {
        sample_rate: st.rate_hz,
        channels:    2,
        format:      PcmFormat.F32Interleaved,
        frames:      rendered as! u32,
        base_offset: 0,
        pts_frames:  st.played_frames,
    };
    let fx_n, status = step(st, AudioInput.WritePcm { window: win }, scratch[0..(rendered * 2)], out_fx);
    return rendered, fx_n, status;
}

// Pumps frames from `bus` through `step` and commits emitted effects into `arena`.
// Returns `(frames_rendered, status)`.
fn mixer_pump_to_null(
    bus:        audio::MixerBus&,
    st:         AudioEngineState&,
    arena:      NullArena&,
    backing:    f32[:],
    scratch:    f32[:],
    out_fx:     AudioEffect[:],
    max_frames: i64,
    now_ns:     u64,
) -> i64, EngineStatus {
    let rendered, fx_n, status = mixer_pump_step(bus, st, scratch, out_fx, max_frames, now_ns);
    guard rendered > 0 && fx_n > 0 else {
        return rendered, status;
    }
    let _, apply_status = null_apply_effects(arena, backing, scratch[0..(rendered * 2)], out_fx[0..fx_n]);
    if apply_status != EngineStatus.Ok {
        return rendered, apply_status;
    }
    return rendered, status;
}
