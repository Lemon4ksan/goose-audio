// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// Pure state-transition kernel for the `audio_engine` vertical slice.
// All state lives in the caller-owned `AudioEngineState` ledger; this file
// has zero mutable globals, zero heap allocations, and zero OS calls.
namespace audio_engine;

import std;
import ring_buffer;
import .ir;

// Caller-owned playback, clock, ring-cursor mirror, and fault ledger.
struct AudioEngineState {
    phase:                 EnginePhase           = EnginePhase.Closed,
    backend_pref:          BackendKind           = BackendKind.Auto,
    active_backend:        BackendKind           = BackendKind.Null,
    ring:                  audio::AudioRingState = audio::AudioRingState { .. },
    rate_hz:               u32                   = ENGINE_CAPTURE_RATE,
    target_rate_hz:        u32                   = ENGINE_CAPTURE_RATE,
    channels:              u8                    = ENGINE_CAPTURE_CHANNELS,
    clock_ns:              u64                   = 0,
    last_pull_ns:          u64                   = 0,
    played_frames:         u64                   = 0,
    overflow_frames:       u64                   = 0,
    underrun_frames:       u64                   = 0,
    sanitized_samples:     u64                   = 0,
    recovery_attempts:     u32                   = 0,
    max_recovery_attempts: u32                   = ENGINE_DEFAULT_MAX_REC,
    fallback_used:         bool                  = false,
    loss_epoch:            u32                   = 1,
    active_dev:            DeviceKey             = DeviceKey { .. },
    capture_open:          bool                  = false,
    capture_status:        EngineStatus          = EngineStatus.Ok,
    capture_frames:        u64                   = 0,
    last_status:           EngineStatus          = EngineStatus.Ok,
}

inline fn emit_fx(out_fx: AudioEffect[:], count: i64&, fx: AudioEffect) -> bool {
    guard count < out_fx.len else { return false; }
    out_fx[count] = fx;
    count += 1;
    return true;
}

inline fn valid_rate(rate: u32) -> bool {
    return rate >= ENGINE_MIN_SAMPLE_RATE && rate <= ENGINE_MAX_SAMPLE_RATE;
}

inline fn valid_channels(ch: u8) -> bool {
    return ch >= ENGINE_MIN_CHANNELS && ch <= ENGINE_MAX_CHANNELS;
}

inline fn advance_clock(st: AudioEngineState&, now_ns: u64) {
    // Defense(clock): clamp backward timestamp jumps so virtual and wall clocks stay monotonic. Cost: elapsed-time and drift calculations underflow or stall on NTP steps.
    if now_ns > st.clock_ns {
        st.clock_ns = now_ns;
    }
}

inline fn bump_loss_epoch(st: AudioEngineState&) {
    var next = st.loss_epoch + 1;
    if next == 0 {
        next = 1;
    }
    st.loss_epoch = next;
}

fn validate_window(
    window: FrameWindow,
    pcm_in: const f32[:],
    rate:   u32,
    ch:     u8,
) -> i64, bool {
    guard window.sample_rate == rate && window.channels == ch else { return 0, false; }
    let ch_i64:     i64 = window.channels;
    let frames_i64: i64 = window.frames;
    let base_i64:   i64 = window.base_offset;
    guard ch_i64 >= 1 && frames_i64 >= 0 && base_i64 >= 0 else { return 0, false; }
    // Defense(overflow): check frames * channels against pcm_in.len via division before multiplication. Cost: wrapped offset or length lets WritePcm read past caller PCM slice.
    let rem = pcm_in.len - base_i64;
    guard rem >= 0 && frames_i64 <= rem / ch_i64 else { return 0, false; }
    return frames_i64 * ch_i64, true;
}

fn count_non_finite(pcm_in: const f32[:], base: i64, samples: i64) -> u64 {
    var bad: i64 = 0;
    let end = base + samples;
    guard base >= 0 && end >= base && end <= pcm_in.len else { return 0; }
    for i in base..end {
        let x = pcm_in[i];
        if (x - x) != 0.0 {
            bad += 1;
        }
    }
    return bad as! u64;
}

fn step_open_sink(
    st:           AudioEngineState&,
    rate:         u32,
    channels:     u8,
    cap_frames:   u32,
    backend_pref: BackendKind,
    dev:          DeviceKey,
    out_fx:       AudioEffect[:],
    fx_n:         i64&,
) -> EngineStatus {
    guard valid_rate(rate) && valid_channels(channels) && device_key_valid(dev) else {
        let _ = emit_fx(out_fx, fx_n, AudioEffect.Fault { status: EngineStatus.InvalidConfig });
        st.last_status = EngineStatus.InvalidConfig;
        return EngineStatus.InvalidConfig;
    }
    let pow_cap, pow_ok = audio::ring_calc_pow2_frames(cap_frames);
    guard pow_ok else {
        let _ = emit_fx(out_fx, fx_n, AudioEffect.Fault { status: EngineStatus.InvalidConfig });
        st.last_status = EngineStatus.InvalidConfig;
        return EngineStatus.InvalidConfig;
    }

    if st.phase != EnginePhase.Closed && st.active_backend == BackendKind.OsNative {
        guard emit_fx(out_fx, fx_n, AudioEffect.CloseNative) else {
            return EngineStatus.EffectOverflow;
        }
    }

    let was_closed = st.phase == EnginePhase.Closed || st.phase == EnginePhase.Faulted;
    var next_dev = dev;
    if next_dev.gen == 0 {
        next_dev.gen = st.loss_epoch;
    }

    st.backend_pref = backend_pref;
    st.rate_hz = rate;
    st.target_rate_hz = rate;
    st.channels = channels;
    st.active_dev = next_dev;
    st.recovery_attempts = 0;
    st.fallback_used = false;
    if was_closed {
        st.played_frames = 0;
        st.overflow_frames = 0;
        st.underrun_frames = 0;
        st.sanitized_samples = 0;
    }
    st.ring = audio::AudioRingState {
        capacity_frames: pow_cap,
        mask:            pow_cap - 1,
        channels:        channels,
        read_cursor:     0,
        write_cursor:    0,
        overflow_frames: 0,
        underrun_frames: 0,
        initialized:     true,
    };

    match backend_pref {
        Null => {
            st.active_backend = BackendKind.Null;
            st.phase = EnginePhase.Active;
            if next_dev.id_len > 0 {
                st.fallback_used = true;
                guard emit_fx(out_fx, fx_n, AudioEffect.FallbackSelected {
                    from:   BackendKind.Null,
                    to:     BackendKind.Null,
                    reason: FallbackReason.DeviceMissing,
                }) else {
                    return EngineStatus.EffectOverflow;
                }
            }
            st.last_status = EngineStatus.Ok;
            return EngineStatus.Ok;
        },
        OsNative, Auto => {
            st.phase = EnginePhase.Opening;
            guard emit_fx(out_fx, fx_n, AudioEffect.OpenNative {
                rate:       rate,
                channels:   channels,
                cap_frames: pow_cap,
                dev:        next_dev,
            }) else {
                return EngineStatus.EffectOverflow;
            }
            st.last_status = EngineStatus.Ok;
            return EngineStatus.Ok;
        },
    }
}

fn step_native_open_result(
    st:            AudioEngineState&,
    ok:            bool,
    fallback_used: bool,
    resolved:      DeviceKey,
    out_fx:        AudioEffect[:],
    fx_n:          i64&,
) -> EngineStatus {
    guard st.phase == EnginePhase.Opening else {
        st.last_status = EngineStatus.InvalidState;
        return EngineStatus.InvalidState;
    }
    if ok {
        st.active_backend = BackendKind.OsNative;
        st.phase = EnginePhase.Active;
        st.fallback_used = fallback_used;
        st.recovery_attempts = 0;
        if resolved.id_len > 0 {
            var next_dev = resolved;
            next_dev.gen = st.loss_epoch;
            st.active_dev = next_dev;
        }
        if fallback_used {
            guard emit_fx(out_fx, fx_n, AudioEffect.FallbackSelected {
                from:   BackendKind.OsNative,
                to:     BackendKind.OsNative,
                reason: FallbackReason.DeviceMissing,
            }) else {
                return EngineStatus.EffectOverflow;
            }
        }
        st.last_status = EngineStatus.Ok;
        return EngineStatus.Ok;
    }

    if st.backend_pref == BackendKind.Auto {
        // Invariant(docs/architecture.md): every Auto fallback emits FallbackSelected before entering Active on Null. Cost: silent backend downgrades hide broken OS audio init from callers and tests.
        st.active_backend = BackendKind.Null;
        st.fallback_used = true;
        st.phase = EnginePhase.Active;
        guard emit_fx(out_fx, fx_n, AudioEffect.FallbackSelected {
            from:   BackendKind.OsNative,
            to:     BackendKind.Null,
            reason: FallbackReason.NativeUnavailable,
        }) else {
            return EngineStatus.EffectOverflow;
        }
        st.last_status = EngineStatus.Ok;
        return EngineStatus.Ok;
    }

    st.phase = EnginePhase.Faulted;
    let _ = emit_fx(out_fx, fx_n, AudioEffect.Fault { status: EngineStatus.Unsupported });
    st.last_status = EngineStatus.Unsupported;
    return EngineStatus.Unsupported;
}

fn step_write_pcm(
    st:     AudioEngineState&,
    window: FrameWindow,
    pcm_in: const f32[:],
    out_fx: AudioEffect[:],
    fx_n:   i64&,
) -> EngineStatus {
    guard st.phase == EnginePhase.Active || st.phase == EnginePhase.Paused else {
        st.last_status = EngineStatus.InvalidState;
        return EngineStatus.InvalidState;
    }
    let samples, win_ok = validate_window(window, pcm_in, st.rate_hz, st.channels);
    guard win_ok else {
        let _ = emit_fx(out_fx, fx_n, AudioEffect.Fault { status: EngineStatus.InvalidWindow });
        st.last_status = EngineStatus.InvalidWindow;
        return EngineStatus.InvalidWindow;
    }
    if window.frames == 0 {
        st.last_status = EngineStatus.Ok;
        return EngineStatus.Ok;
    }

    let bad = count_non_finite(pcm_in, window.base_offset, samples);
    if bad > 0 {
        st.sanitized_samples += bad;
    }

    let avail = audio::ring_state_available_write(st.ring);
    let req_frames: i64 = window.frames;
    let accept = min(req_frames, avail);
    let drop_frames = req_frames - accept;

    if accept > 0 {
        // Invariant(ring_buffer.goose:122): write_cursor - read_cursor never exceeds capacity_frames after WritePcm. Cost: ring producer overwrites unread frames and corrupts playback.
        st.ring.write_cursor += accept as! u64;
        guard emit_fx(out_fx, fx_n, AudioEffect.EmitPcm {
            offset:   window.base_offset,
            frames:   accept as! u32,
            channels: window.channels,
        }) else {
            return EngineStatus.EffectOverflow;
        }
    }

    if drop_frames > 0 {
        let drop_u64 = drop_frames as! u64;
        st.ring.overflow_frames += drop_u64;
        st.overflow_frames += drop_u64;
        guard emit_fx(out_fx, fx_n, AudioEffect.RecordOverflow { frames: drop_u64 }) else {
            return EngineStatus.EffectOverflow;
        }
    }

    if bad > 0 {
        st.last_status = EngineStatus.NonFiniteSample;
        return EngineStatus.NonFiniteSample;
    }
    if accept == 0 {
        st.last_status = EngineStatus.RingFull;
        return EngineStatus.RingFull;
    }
    st.last_status = EngineStatus.Ok;
    return EngineStatus.Ok;
}

fn step_pull_render(
    st:     AudioEngineState&,
    frames: u32,
    now_ns: u64,
    out_fx: AudioEffect[:],
    fx_n:   i64&,
) -> EngineStatus {
    advance_clock(st, now_ns);
    if frames == 0 {
        st.last_status = EngineStatus.Ok;
        return EngineStatus.Ok;
    }
    if st.phase == EnginePhase.Paused {
        st.last_status = EngineStatus.Ok;
        return EngineStatus.Ok;
    }
    if st.phase == EnginePhase.Recovering {
        guard emit_fx(out_fx, fx_n, AudioEffect.ZeroFill { frames: frames }) else {
            return EngineStatus.EffectOverflow;
        }
        st.last_status = EngineStatus.Recovering;
        return EngineStatus.Recovering;
    }
    guard st.phase == EnginePhase.Active || st.phase == EnginePhase.Draining else {
        st.last_status = EngineStatus.InvalidState;
        return EngineStatus.InvalidState;
    }

    st.last_pull_ns = st.clock_ns;
    let avail = audio::ring_state_available_read(st.ring);
    let req: i64 = frames;
    let take = min(req, avail);
    let miss = req - take;

    if take > 0 {
        let take_u64 = take as! u64;
        st.ring.read_cursor += take_u64;
        st.played_frames += take_u64;
    }

    if miss > 0 {
        let miss_u64 = miss as! u64;
        st.ring.underrun_frames += miss_u64;
        st.underrun_frames += miss_u64;
        guard emit_fx(out_fx, fx_n, AudioEffect.RecordUnderrun { frames: miss_u64 }) else {
            return EngineStatus.EffectOverflow;
        }
        guard emit_fx(out_fx, fx_n, AudioEffect.ZeroFill { frames: miss as! u32 }) else {
            return EngineStatus.EffectOverflow;
        }
    }

    if st.phase == EnginePhase.Draining && audio::ring_state_available_read(st.ring) == 0 {
        let played = st.played_frames;
        if st.active_backend == BackendKind.OsNative {
            guard emit_fx(out_fx, fx_n, AudioEffect.CloseNative) else {
                return EngineStatus.EffectOverflow;
            }
        }
        st.phase = EnginePhase.Closed;
        st.active_backend = BackendKind.Null;
        st.capture_open = false;
        guard emit_fx(out_fx, fx_n, AudioEffect.StreamEnded { played_frames: played }) else {
            return EngineStatus.EffectOverflow;
        }
    }

    st.last_status = EngineStatus.Ok;
    return EngineStatus.Ok;
}

fn step_switch_rate(
    st:       AudioEngineState&,
    new_rate: u32,
    out_fx:   AudioEffect[:],
    fx_n:     i64&,
) -> EngineStatus {
    guard st.phase == EnginePhase.Active || st.phase == EnginePhase.Paused else {
        st.last_status = EngineStatus.InvalidState;
        return EngineStatus.InvalidState;
    }
    guard valid_rate(new_rate) else {
        let _ = emit_fx(out_fx, fx_n, AudioEffect.Fault { status: EngineStatus.InvalidRate });
        st.last_status = EngineStatus.InvalidRate;
        return EngineStatus.InvalidRate;
    }
    let old_rate = st.rate_hz;
    // Defense(overflow): compute Q32.32 ratio in u64 after validating new_rate >= 8000. Cost: divide-by-zero or truncated ratio corrupts resampler pitch tracking.
    let ratio_q32 = ((old_rate as! u64) << 32) / new_rate;
    st.rate_hz = new_rate;
    st.target_rate_hz = new_rate;
    guard emit_fx(out_fx, fx_n, AudioEffect.ReconfigureRate {
        old_rate:  old_rate,
        new_rate:  new_rate,
        ratio_q32: ratio_q32,
    }) else {
        return EngineStatus.EffectOverflow;
    }
    st.last_status = EngineStatus.Ok;
    return EngineStatus.Ok;
}

fn step_device_lost(
    st:     AudioEngineState&,
    key:    DeviceKey,
    out_fx: AudioEffect[:],
    fx_n:   i64&,
) -> EngineStatus {
    if st.phase == EnginePhase.Closed || st.phase == EnginePhase.Faulted {
        st.last_status = EngineStatus.Ok;
        return EngineStatus.Ok;
    }
    // Invariant(docs/architecture.md): ignore DeviceLost events stamped below loss_epoch so stale callbacks cannot tear down a restored stream. Cost: delayed OS disconnect notifications kill the newly reopened audio device.
    if key.gen != 0 && key.gen < st.loss_epoch {
        st.last_status = EngineStatus.Ok;
        return EngineStatus.Ok;
    }

    bump_loss_epoch(st);
    if st.active_backend == BackendKind.OsNative {
        guard emit_fx(out_fx, fx_n, AudioEffect.CloseNative) else {
            return EngineStatus.EffectOverflow;
        }
    }
    st.recovery_attempts += 1;
    if st.recovery_attempts > st.max_recovery_attempts {
        if st.backend_pref == BackendKind.Auto {
            st.active_backend = BackendKind.Null;
            st.fallback_used = true;
            st.phase = EnginePhase.Active;
            st.recovery_attempts = 0;
            guard emit_fx(out_fx, fx_n, AudioEffect.FallbackSelected {
                from:   BackendKind.OsNative,
                to:     BackendKind.Null,
                reason: FallbackReason.RecoveryExhausted,
            }) else {
                return EngineStatus.EffectOverflow;
            }
            st.last_status = EngineStatus.Ok;
            return EngineStatus.Ok;
        }
        st.phase = EnginePhase.Faulted;
        let _ = emit_fx(out_fx, fx_n, AudioEffect.Fault { status: EngineStatus.Recovering });
        st.last_status = EngineStatus.Recovering;
        return EngineStatus.Recovering;
    }

    st.phase = EnginePhase.Recovering;
    st.last_status = EngineStatus.Recovering;
    return EngineStatus.Recovering;
}

fn step_device_restored(
    st:     AudioEngineState&,
    key:    DeviceKey,
    out_fx: AudioEffect[:],
    fx_n:   i64&,
) -> EngineStatus {
    guard st.phase == EnginePhase.Recovering else {
        st.last_status = EngineStatus.Ok;
        return EngineStatus.Ok;
    }
    if key.gen != 0 && key.gen < st.loss_epoch {
        st.last_status = EngineStatus.Ok;
        return EngineStatus.Ok;
    }
    var next_dev = key;
    next_dev.gen = st.loss_epoch;
    st.active_dev = next_dev;
    st.recovery_attempts = 0;

    if st.backend_pref == BackendKind.Null {
        st.active_backend = BackendKind.Null;
        st.phase = EnginePhase.Active;
        st.last_status = EngineStatus.Ok;
        return EngineStatus.Ok;
    }
    st.phase = EnginePhase.Opening;
    guard emit_fx(out_fx, fx_n, AudioEffect.OpenNative {
        rate:       st.rate_hz,
        channels:   st.channels,
        cap_frames: st.ring.capacity_frames,
        dev:        next_dev,
    }) else {
        return EngineStatus.EffectOverflow;
    }
    st.last_status = EngineStatus.Ok;
    return EngineStatus.Ok;
}

fn step_capture_open(
    st:         AudioEngineState&,
    mode:       CaptureKind,
    rate:       u32,
    channels:   u8,
    target_pid: u32,
    dev:        DeviceKey,
    out_fx:     AudioEffect[:],
    fx_n:       i64&,
) -> EngineStatus {
    if rate != ENGINE_CAPTURE_RATE || channels != ENGINE_CAPTURE_CHANNELS || !device_key_valid(dev) {
        st.capture_status = EngineStatus.InvalidConfig;
        let _ = emit_fx(out_fx, fx_n, AudioEffect.CaptureRejected { status: EngineStatus.InvalidConfig });
        st.last_status = EngineStatus.InvalidConfig;
        return EngineStatus.InvalidConfig;
    }
    match mode {
        None => {
            st.capture_status = EngineStatus.InvalidConfig;
            let _ = emit_fx(out_fx, fx_n, AudioEffect.CaptureRejected { status: EngineStatus.InvalidConfig });
            st.last_status = EngineStatus.InvalidConfig;
            return EngineStatus.InvalidConfig;
        },
        ProcessLoopback => {
            if target_pid == 0 {
                st.capture_status = EngineStatus.InvalidConfig;
                let _ = emit_fx(out_fx, fx_n, AudioEffect.CaptureRejected { status: EngineStatus.InvalidConfig });
                st.last_status = EngineStatus.InvalidConfig;
                return EngineStatus.InvalidConfig;
            }
        },
        Endpoint => {
            if dev.id_len == 0 {
                st.capture_status = EngineStatus.InvalidConfig;
                let _ = emit_fx(out_fx, fx_n, AudioEffect.CaptureRejected { status: EngineStatus.InvalidConfig });
                st.last_status = EngineStatus.InvalidConfig;
                return EngineStatus.InvalidConfig;
            }
            // Defense(feedback): block Endpoint capture targeting the active render endpoint ID. Cost: speaker-to-capture loop causes runaway acoustic howl and clips the ring buffer.
            if st.phase != EnginePhase.Closed && st.phase != EnginePhase.Faulted &&
               device_key_id_eq(dev, st.active_dev) {
                st.capture_open = false;
                st.capture_status = EngineStatus.FeedbackBlocked;
                let _ = emit_fx(out_fx, fx_n, AudioEffect.CaptureRejected { status: EngineStatus.FeedbackBlocked });
                st.last_status = EngineStatus.FeedbackBlocked;
                return EngineStatus.FeedbackBlocked;
            }
        },
    }

    st.capture_open = true;
    st.capture_status = EngineStatus.Ok;
    guard emit_fx(out_fx, fx_n, AudioEffect.CaptureApproved {
        mode:       mode,
        target_pid: target_pid,
        dev:        dev,
    }) else {
        return EngineStatus.EffectOverflow;
    }
    st.last_status = EngineStatus.Ok;
    return EngineStatus.Ok;
}

// Pure transition function for `audio_engine`.
// Consumes `input` and caller PCM slice `pcm_in`, mutates `st`, and writes
// resulting `AudioEffect` records into `out_fx`. Returns `(effects_written, status)`.
fn step(
    st:     AudioEngineState&,
    input:  AudioInput,
    pcm_in: const f32[:],
    out_fx: AudioEffect[:],
) -> i64, EngineStatus {
    var fx_n: i64 = 0;
    let status = match input {
        OpenSink req => step_open_sink(
            st, req.rate, req.channels, req.cap_frames, req.backend_pref, req.dev, out_fx, fx_n,
        ),
        NativeOpenResult res => step_native_open_result(
            st, res.ok, res.fallback_used, res.resolved, out_fx, fx_n,
        ),
        CloseSink => {
            if st.phase != EnginePhase.Closed && st.active_backend == BackendKind.OsNative {
                let _ = emit_fx(out_fx, fx_n, AudioEffect.CloseNative);
            }
            let played = st.played_frames;
            st.phase = EnginePhase.Closed;
            st.active_backend = BackendKind.Null;
            st.ring.read_cursor = st.ring.write_cursor;
            st.capture_open = false;
            st.recovery_attempts = 0;
            let _ = emit_fx(out_fx, fx_n, AudioEffect.StreamEnded { played_frames: played });
            st.last_status = EngineStatus.Closed;
            EngineStatus.Ok
        },
        WritePcm req => step_write_pcm(st, req.window, pcm_in, out_fx, fx_n),
        PullRender req => step_pull_render(st, req.frames, req.now_ns, out_fx, fx_n),
        Pause => {
            if st.phase == EnginePhase.Active {
                st.phase = EnginePhase.Paused;
                st.last_status = EngineStatus.Ok;
                EngineStatus.Ok
            } else if st.phase == EnginePhase.Paused {
                st.last_status = EngineStatus.Ok;
                EngineStatus.Ok
            } else {
                st.last_status = EngineStatus.InvalidState;
                EngineStatus.InvalidState
            }
        },
        Resume => {
            if st.phase == EnginePhase.Paused {
                st.phase = EnginePhase.Active;
                st.last_status = EngineStatus.Ok;
                EngineStatus.Ok
            } else if st.phase == EnginePhase.Active {
                st.last_status = EngineStatus.Ok;
                EngineStatus.Ok
            } else {
                st.last_status = EngineStatus.InvalidState;
                EngineStatus.InvalidState
            }
        },
        Flush => {
            if st.phase == EnginePhase.Closed || st.phase == EnginePhase.Faulted {
                st.last_status = EngineStatus.InvalidState;
                EngineStatus.InvalidState
            } else {
                let _ = audio::ring_state_flush(st.ring);
                st.last_status = EngineStatus.Ok;
                EngineStatus.Ok
            }
        },
        Drain _ => {
            if st.phase == EnginePhase.Paused {
                if audio::ring_state_available_read(st.ring) == 0 {
                    st.phase = EnginePhase.Closed;
                    let _ = emit_fx(out_fx, fx_n, AudioEffect.StreamEnded { played_frames: st.played_frames });
                    st.last_status = EngineStatus.Ok;
                    EngineStatus.Ok
                } else {
                    st.last_status = EngineStatus.InvalidState;
                    EngineStatus.InvalidState
                }
            } else if st.phase == EnginePhase.Active {
                if audio::ring_state_available_read(st.ring) == 0 {
                    if st.active_backend == BackendKind.OsNative {
                        let _ = emit_fx(out_fx, fx_n, AudioEffect.CloseNative);
                    }
                    st.phase = EnginePhase.Closed;
                    st.active_backend = BackendKind.Null;
                    st.capture_open = false;
                    let _ = emit_fx(out_fx, fx_n, AudioEffect.StreamEnded { played_frames: st.played_frames });
                } else {
                    st.phase = EnginePhase.Draining;
                }
                st.last_status = EngineStatus.Ok;
                EngineStatus.Ok
            } else if st.phase == EnginePhase.Draining {
                st.last_status = EngineStatus.Ok;
                EngineStatus.Ok
            } else {
                st.last_status = EngineStatus.InvalidState;
                EngineStatus.InvalidState
            }
        },
        SwitchRate req => step_switch_rate(st, req.new_rate, out_fx, fx_n),
        DeviceLost req => step_device_lost(st, req.key, out_fx, fx_n),
        DeviceRestored req => step_device_restored(st, req.key, out_fx, fx_n),
        CaptureOpen req => step_capture_open(
            st, req.mode, req.rate, req.channels, req.target_pid, req.dev, out_fx, fx_n,
        ),
        CaptureFrames req => {
            if !st.capture_open {
                st.last_status = EngineStatus.InvalidState;
                EngineStatus.InvalidState
            } else {
                let _, win_ok = validate_window(req.window, pcm_in, ENGINE_CAPTURE_RATE, ENGINE_CAPTURE_CHANNELS);
                if !win_ok {
                    let _ = emit_fx(out_fx, fx_n, AudioEffect.Fault { status: EngineStatus.InvalidWindow });
                    st.last_status = EngineStatus.InvalidWindow;
                    EngineStatus.InvalidWindow
                } else {
                    st.capture_frames += req.window.frames;
                    let _ = emit_fx(out_fx, fx_n, AudioEffect.CaptureQueued {
                        offset:   req.window.base_offset,
                        frames:   req.window.frames,
                        channels: req.window.channels,
                    });
                    st.last_status = EngineStatus.Ok;
                    EngineStatus.Ok
                }
            }
        },
        Tick req => {
            advance_clock(st, req.now_ns);
            st.last_status = EngineStatus.Ok;
            EngineStatus.Ok
        },
    };
    return fx_n, status;
}
