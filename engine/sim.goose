// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// Deterministic seeded fault simulator ("Drift Harness") for `audio_engine`.
// Drives virtual-clock drift and stalls, random pull/write bursts, sample-rate
// switches (valid and invalid), device loss/restore flaps, NaN/Inf PCM injection,
// feedback-loop capture attempts, and Auto native-open fallback checks.
namespace audio_engine;

import std;
import ring_buffer;
import .ir;
import .step;
import .adapter_null;

// SplitMix64 deterministic PRNG state.
struct SimRng {
    state: u64 = 1,
}

fn rng_next(rng: SimRng&) -> u64 {
    rng.state += 0x9E3779B97F4A7C15;
    var z = rng.state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EB;
    return z ^ (z >> 31);
}

inline fn rng_range(rng: SimRng&, bound: u64) -> u64 {
    guard bound > 0 else { return 0; }
    return rng_next(rng) % bound;
}

// FNV-1a 64-bit trace hash accumulator.
struct TraceHash {
    val: u64 = 0xCBF29CE484222325,
}

inline fn hash_u64(h: TraceHash&, v: u64) {
    h.val ^= v;
    h.val *= 0x100000001B3;
}

// Configuration for a deterministic simulation run.
struct SimConfig {
    seed:         u64 = 0x5EED_A0D1_0001,
    steps:        i64 = 512,
    cap_frames:   u32 = 1024,
    channels:     u8  = 2,
    initial_rate: u32 = 48000,
}

// Deterministic summary and rolling FNV-1a trace hash produced by `run_sim`.
struct SimSummary {
    trace_hash:        u64  = 0,
    total_steps:       i64  = 0,
    played_frames:     u64  = 0,
    overflow_frames:   u64  = 0,
    underrun_frames:   u64  = 0,
    sanitized_samples: u64  = 0,
    rate_switches:     u32  = 0,
    device_losses:     u32  = 0,
    fallbacks:         u32  = 0,
    feedback_blocks:   u32  = 0,
    invalid_rates:     u32  = 0,
    invariants_ok:     bool = false,
}

fn fill_sim_pcm(rng: SimRng&, buf: f32[:], inject_bad: bool) {
    for i in buf.len {
        let raw = (rng_next(rng) & 0xFFFF) as f32;
        buf[i] = (raw / 32768.0) - 1.0;
    }
    if inject_bad && buf.len >= 3 {
        let zero: f32 = 0.0;
        let one:  f32 = 1.0;
        buf[0] = zero / zero;
        buf[1] = one / zero;
        buf[2] = -one / zero;
    }
}

fn sim_check_step_invariants(
    st:          const AudioEngineState&,
    prev_played: u64,
    prev_clock:  u64,
    prev_epoch:  u32,
    prev_fb:     bool,
    fx:          const AudioEffect[:],
    summary:     SimSummary&,
    hash:        TraceHash&,
) -> bool {
    guard st.ring.read_cursor <= st.ring.write_cursor else { return false; }
    let queued = st.ring.write_cursor - st.ring.read_cursor;
    let cap: u64 = st.ring.capacity_frames;
    guard queued <= cap else { return false; }
    guard st.played_frames >= prev_played else { return false; }
    guard st.clock_ns >= prev_clock else { return false; }
    guard st.loss_epoch >= prev_epoch else { return false; }

    var saw_fb_effect = false;
    var fb_add:   i64 = 0;
    var rs_add:   i64 = 0;
    var fblk_add: i64 = 0;
    var inv_add:  i64 = 0;
    for item in fx {
        hash_u64(hash, effect_tag(item));
        match item {
            FallbackSelected => {
                saw_fb_effect = true;
                fb_add += 1;
            },
            ReconfigureRate => {
                rs_add += 1;
            },
            CaptureRejected r => {
                if r.status == EngineStatus.FeedbackBlocked {
                    fblk_add += 1;
                }
            },
            Fault f => {
                if f.status == EngineStatus.InvalidRate {
                    inv_add += 1;
                }
            },
            _ => {},
        }
    }
    summary.fallbacks += fb_add as! u32;
    summary.rate_switches += rs_add as! u32;
    summary.feedback_blocks += fblk_add as! u32;
    summary.invalid_rates += inv_add as! u32;
    if !prev_fb && st.fallback_used {
        guard saw_fb_effect else { return false; }
    }
    hash_u64(hash, phase_tag(st.phase));
    hash_u64(hash, st.ring.read_cursor);
    hash_u64(hash, st.ring.write_cursor);
    hash_u64(hash, st.played_frames);
    return true;
}

fn pick_rate(rng: SimRng&) -> u32 {
    return match rng_range(rng, 7) {
        0 => 44100,
        1 => 48000,
        2 => 96000,
        3 => 192000,
        4 => 0,
        5 => 7999,
        _ => 192001,
    };
}

// Runs a deterministic fault-injection simulation for `cfg` against `step` and `NullArena`.
// Returns `SimSummary` with `invariants_ok == true` when every invariant holds.
fn run_sim(cfg: SimConfig) -> SimSummary {
    var rng = SimRng { state: cfg.seed };
    var st = AudioEngineState { .. };
    var arena = NullArena { .. };
    var backing: f32[8192]       = [0.0; 8192];
    var pcm_in:  f32[4096]       = [0.0; 4096];
    var pcm_out: f32[1024]       = [0.0; 1024];
    var fx:      AudioEffect[16] = [AudioEffect.CloseNative; 16];
    var summary = SimSummary { .. };
    var hash = TraceHash { .. };

    let cap_frames = min(cfg.cap_frames, 1024);
    let ch: u8 = if cfg.channels == 1 { 1 } else { 2 };
    let init_ok = null_arena_init(arena, backing[..], cap_frames, ch);
    guard init_ok else { return summary; }

    let dev, dev_ok = device_key_from_slice("sim-render-0", DeviceFlow.Render, 1);
    guard dev_ok else { return summary; }

    var now_ns:     i64 = 1_000_000;
    var dev_losses: i64 = 0;
    let open_n, open_st = step(
        st,
        AudioInput.OpenSink {
            rate:         cfg.initial_rate,
            channels:     ch,
            cap_frames:   cap_frames,
            backend_pref: BackendKind.Auto,
            dev:          dev,
        },
        pcm_in[0..0],
        fx[..],
    );
    hash_u64(hash, status_tag(open_st));
    if !sim_check_step_invariants(st, 0, 0, 1, false, fx[0..open_n], summary, hash) {
        return summary;
    }

    // Force an Auto native-open failure first and require explicit FallbackSelected.
    let res_n, res_st = step(
        st,
        AudioInput.NativeOpenResult {
            ok:            false,
            fallback_used: false,
            resolved:      DeviceKey { .. },
        },
        pcm_in[0..0],
        fx[..],
    );
    hash_u64(hash, status_tag(res_st));
    if !sim_check_step_invariants(st, 0, 0, 1, false, fx[0..res_n], summary, hash) {
        return summary;
    }
    guard st.phase == EnginePhase.Active && st.fallback_used && summary.fallbacks == 1 else {
        return summary;
    }

    for i in cfg.steps {
        let prev_played = st.played_frames;
        let prev_clock = st.clock_ns;
        let prev_epoch = st.loss_epoch;
        let prev_fb = st.fallback_used;

        // Drift +/-2% or occasionally jump backwards to test monotonic clock clamping.
        let jitter_roll = rng_range(rng, 20);
        if jitter_roll == 0 {
            if now_ns > 500_000 {
                now_ns -= 500_000;
            }
        } else {
            let delta = 980_000 + (rng_range(rng, 40_000) as! i64);
            now_ns += delta;
        }

        let op = rng_range(rng, 100);
        var fx_n: i64 = 0;
        var status = EngineStatus.Ok;

        if st.phase == EnginePhase.Closed || st.phase == EnginePhase.Faulted {
            let restart_played = st.played_frames;
            fx_n, status = step(
                st,
                AudioInput.OpenSink {
                    rate:         cfg.initial_rate,
                    channels:     ch,
                    cap_frames:   cap_frames,
                    backend_pref: BackendKind.Null,
                    dev:          DeviceKey { .. },
                },
                pcm_in[0..0],
                fx[..],
            );
            let _ = null_arena_init(arena, backing[..], cap_frames, ch);
            // Skip played monotonicity check across deliberate close/reopen.
            hash_u64(hash, status_tag(status));
            hash_u64(hash, restart_played);
            summary.total_steps = i + 1;
            continue;
        } else if st.phase == EnginePhase.Opening {
            fx_n, status = step(
                st,
                AudioInput.NativeOpenResult {
                    ok:            rng_range(rng, 2) == 0,
                    fallback_used: false,
                    resolved:      dev,
                },
                pcm_in[0..0],
                fx[..],
            );
        } else if st.phase == EnginePhase.Recovering {
            var rkey = dev;
            rkey.gen = if rng_range(rng, 4) == 0 && st.loss_epoch > 1 {
                st.loss_epoch - 1
            } else {
                st.loss_epoch
            };
            fx_n, status = step(st, AudioInput.DeviceRestored { key: rkey }, pcm_in[0..0], fx[..]);
        } else if op < 38 {
            let frames = rng_range(rng, 1500) as! u32;
            let max_frames = (pcm_in.len / ch) as! u32;
            let capped = min(frames, max_frames);
            let bad = rng_range(rng, 12) == 0;
            fill_sim_pcm(rng, pcm_in[0..((capped as! i64) * ch)], bad);
            let win = FrameWindow {
                sample_rate: st.rate_hz,
                channels:    ch,
                format:      PcmFormat.F32Interleaved,
                frames:      capped,
                base_offset: 0,
                pts_frames:  st.played_frames,
            };
            fx_n, status = step(st, AudioInput.WritePcm { window: win }, pcm_in[..], fx[..]);
            let _, _ = null_apply_effects(arena, backing[..], pcm_in[..], fx[0..fx_n]);
        } else if op < 72 {
            let pull_frames = rng_range(rng, 4097) as! u32;
            fx_n, status = step(
                st,
                AudioInput.PullRender { frames: pull_frames, now_ns: now_ns as! u64 },
                pcm_in[0..0],
                fx[..],
            );
            let pull_samples = min((pull_frames as! i64) * ch, pcm_out.len);
            let _ = null_pull_frames(arena, backing[..], pcm_out[0..pull_samples]);
            // Verify zero NaN/Inf escape through NullArena output.
            for k in pull_samples {
                let s = pcm_out[k];
                guard (s - s) == 0.0 else { return summary; }
            }
        } else if op < 80 {
            let new_rate = pick_rate(rng);
            fx_n, status = step(st, AudioInput.SwitchRate { new_rate: new_rate }, pcm_in[0..0], fx[..]);
        } else if op < 86 {
            var lkey = dev;
            lkey.gen = if rng_range(rng, 3) == 0 && st.loss_epoch > 1 {
                st.loss_epoch - 1
            } else {
                st.loss_epoch
            };
            fx_n, status = step(
                st,
                AudioInput.DeviceLost { key: lkey, reason: LossReason.SimulatedFault },
                pcm_in[0..0],
                fx[..],
            );
            if st.loss_epoch > prev_epoch {
                dev_losses += 1;
            }
        } else if op < 90 {
            fx_n, status = step(
                st,
                AudioInput.CaptureOpen {
                    mode:       CaptureKind.Endpoint,
                    rate:       ENGINE_CAPTURE_RATE,
                    channels:   ENGINE_CAPTURE_CHANNELS,
                    target_pid: 0,
                    dev:        st.active_dev,
                },
                pcm_in[0..0],
                fx[..],
            );
        } else if op < 94 {
            fx_n, status = step(st, AudioInput.Pause, pcm_in[0..0], fx[..]);
        } else if op < 97 {
            fx_n, status = step(st, AudioInput.Resume, pcm_in[0..0], fx[..]);
        } else {
            fx_n, status = step(st, AudioInput.Tick { now_ns: now_ns as! u64 }, pcm_in[0..0], fx[..]);
        }

        hash_u64(hash, status_tag(status));
        if !sim_check_step_invariants(st, prev_played, prev_clock, prev_epoch, prev_fb, fx[0..fx_n], summary, hash) {
            return summary;
        }
        summary.total_steps = i + 1;
    }

    summary.device_losses = dev_losses as! u32;
    summary.trace_hash = hash.val;
    summary.played_frames = st.played_frames;
    summary.overflow_frames = st.overflow_frames;
    summary.underrun_frames = st.underrun_frames;
    summary.sanitized_samples = st.sanitized_samples;
    summary.invariants_ok = true;
    return summary;
}
