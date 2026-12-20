// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// RUN: goose build -O2 -o %t.exe %s
// RUN: %t.exe
// CHECK: audio engine sim tests ok
import std;
import audio from "..";
import audio.engine.ir;
import audio.engine.step;
import audio.engine.adapter_null;
import audio.engine.adapter_native;
import audio.engine.adapter_mixer;
import audio.engine.sim;

fn test_determinism_and_seed_sweep() {
    let s1 = audio_engine::run_sim(audio_engine::SimConfig { seed: 42, steps: 512, .. });
    let s2 = audio_engine::run_sim(audio_engine::SimConfig { seed: 42, steps: 512, .. });
    let s3 = audio_engine::run_sim(audio_engine::SimConfig { seed: 43, steps: 512, .. });

    assert(s1.invariants_ok && s2.invariants_ok && s3.invariants_ok);
    assert(s1.trace_hash == s2.trace_hash);
    assert(s1.played_frames == s2.played_frames);
    assert(s1.overflow_frames == s2.overflow_frames);
    assert(s1.underrun_frames == s2.underrun_frames);
    assert(s1.sanitized_samples == s2.sanitized_samples);
    assert(s1.trace_hash != s3.trace_hash);
    assert(s1.fallbacks >= 1);
    assert(s1.rate_switches >= 1);
    assert(s1.device_losses >= 1);
    assert(s1.sanitized_samples >= 1);

    for seed in 1..17 {
        let sum = audio_engine::run_sim(audio_engine::SimConfig {
            seed:  (seed as! u64) * 0x10203,
            steps: 256,
            ..
        });
        assert(sum.invariants_ok);
        assert(sum.total_steps == 256);
    }
}

fn test_explicit_fallback_feedback_and_epoch() {
    var st = audio_engine::AudioEngineState { .. };
    var fx: audio_engine::AudioEffect[8] = [audio_engine::AudioEffect.CloseNative; 8];
    let empty_pcm: f32[0] = [];
    let dev, ok = audio_engine::device_key_from_slice("render-ep-1", audio_engine::DeviceFlow.Render, 1);
    assert(ok);

    // OsNative open failure faults without silent fallback.
    let n1, s1 = audio_engine::step(
        st,
        audio_engine::AudioInput.OpenSink {
            rate:         48000,
            channels:     2,
            cap_frames:   256,
            backend_pref: audio_engine::BackendKind.OsNative,
            dev:          dev,
        },
        empty_pcm,
        fx[..],
    );
    assert(n1 == 1 && s1 == audio_engine::EngineStatus.Ok);
    assert(st.phase == audio_engine::EnginePhase.Opening);

    let n2, s2 = audio_engine::step(
        st,
        audio_engine::AudioInput.NativeOpenResult {
            ok:            false,
            fallback_used: false,
            resolved:      audio_engine::DeviceKey { .. },
        },
        empty_pcm,
        fx[..],
    );
    assert(n2 == 1 && s2 == audio_engine::EngineStatus.Unsupported);
    assert(st.phase == audio_engine::EnginePhase.Faulted);

    // Auto open failure transitions to Null with explicit FallbackSelected.
    let _, _ = audio_engine::step(
        st,
        audio_engine::AudioInput.OpenSink {
            rate:         48000,
            channels:     2,
            cap_frames:   256,
            backend_pref: audio_engine::BackendKind.Auto,
            dev:          dev,
        },
        empty_pcm,
        fx[..],
    );
    let n3, s3 = audio_engine::step(
        st,
        audio_engine::AudioInput.NativeOpenResult {
            ok:            false,
            fallback_used: false,
            resolved:      audio_engine::DeviceKey { .. },
        },
        empty_pcm,
        fx[..],
    );
    assert(n3 == 1 && s3 == audio_engine::EngineStatus.Ok);
    assert(st.phase == audio_engine::EnginePhase.Active && st.fallback_used);
    assert(match fx[0] { FallbackSelected => true, _ => false });

    // Feedback guard rejects Endpoint capture matching active render endpoint.
    let n4, s4 = audio_engine::step(
        st,
        audio_engine::AudioInput.CaptureOpen {
            mode:       audio_engine::CaptureKind.Endpoint,
            rate:       48000,
            channels:   2,
            target_pid: 0,
            dev:        dev,
        },
        empty_pcm,
        fx[..],
    );
    assert(n4 == 1 && s4 == audio_engine::EngineStatus.FeedbackBlocked);
    assert(!st.capture_open);

    // Invalid rate leaves rate_hz untouched.
    let _, rs_bad = audio_engine::step(st, audio_engine::AudioInput.SwitchRate { new_rate: 123 }, empty_pcm, fx[..]);
    assert(rs_bad == audio_engine::EngineStatus.InvalidRate);
    assert(st.rate_hz == 48000);

    // Valid SwitchRate computes Q32.32 ratio (48000 / 96000 = 0.5).
    let n5, rs_ok = audio_engine::step(st, audio_engine::AudioInput.SwitchRate { new_rate: 96000 }, empty_pcm, fx[..]);
    assert(n5 == 1 && rs_ok == audio_engine::EngineStatus.Ok);
    assert(st.rate_hz == 96000);
    let got_q32: u64 = match fx[0] { ReconfigureRate r => r.ratio_q32, _ => 0 };
    assert(got_q32 == (1 << 31));

    // DeviceLost bumps loss_epoch; stale handle replay is ignored.
    let old_epoch = st.loss_epoch;
    let _, _ = audio_engine::step(
        st,
        audio_engine::AudioInput.DeviceLost { key: dev, reason: audio_engine::LossReason.DriverReset },
        empty_pcm,
        fx[..],
    );
    assert(st.loss_epoch > old_epoch && st.phase == audio_engine::EnginePhase.Recovering);
    let cur_epoch = st.loss_epoch;
    let stale_n, stale_s = audio_engine::step(
        st,
        audio_engine::AudioInput.DeviceLost { key: dev, reason: audio_engine::LossReason.DriverReset },
        empty_pcm,
        fx[..],
    );
    assert(stale_n == 0 && stale_s == audio_engine::EngineStatus.Ok);
    assert(st.loss_epoch == cur_epoch);
}

fn test_adapters_null_native_and_mixer() {
    var st = audio_engine::AudioEngineState { .. };
    var arena = audio_engine::NullArena { .. };
    var backing: f32[512]                     = [0.0; 512];
    var scratch: f32[256]                     = [0.0; 256];
    var fx:      audio_engine::AudioEffect[8] = [audio_engine::AudioEffect.CloseNative; 8];
    let empty_pcm: f32[0] = [];

    assert(audio_engine::null_arena_init(arena, backing[..], 256, 2));
    let _, _ = audio_engine::step(
        st,
        audio_engine::AudioInput.OpenSink {
            rate:         48000,
            channels:     2,
            cap_frames:   256,
            backend_pref: audio_engine::BackendKind.Null,
            dev:          audio_engine::DeviceKey { .. },
        },
        empty_pcm,
        fx[..],
    );

    // MixerBus zero-alloc pump bridge into NullArena.
    var bus = audio::MixerBus { .. };
    assert(bus.init(audio::MixerBusConfig {
        sample_rate:         48000,
        max_slots:           2,
        default_ring_frames: 256,
        ..
    }));
    let slot = bus.slot_open(audio::MixerSlotConfig { sample_rate: 48000, channels: 2, .. });
    assert(slot != 0);
    var tone: f32[64] = [0.25; 64];
    assert(bus.slot_write_f32(slot, tone[..]) == 32);

    let pumped, p_st = audio_engine::mixer_pump_to_null(
        bus, st, arena, backing[..], scratch[..], fx[..], 32, 1_000,
    );
    assert(pumped == 32 && p_st == audio_engine::EngineStatus.Ok);
    var out_pcm: f32[64] = [0.0; 64];
    assert(audio_engine::null_pull_frames(arena, backing[..], out_pcm[..]) == 32);
    assert(out_pcm[0] == 0.25 && out_pcm[63] == 0.25);

    // Native adapter round-trip using AudioBackend.Null (no OS device required).
    var sink = audio::AudioSink { .. };
    var cap = audio::AudioCapture { .. };
    var open_fx: audio_engine::AudioEffect[1] = [audio_engine::AudioEffect.OpenNative {
        rate:       48000,
        channels:   2,
        cap_frames: 256,
        dev:        audio_engine::DeviceKey { .. },
    }];
    let nat_res = audio_engine::native_apply_effects(
        sink, cap, audio_engine::BackendKind.Null, empty_pcm, open_fx[..],
    );
    assert(nat_res.did_open && nat_res.open_ok && sink.is_open);
    sink.close();
    bus.close();
}

fn main() {
    test_determinism_and_seed_sweep();
    test_explicit_fallback_feedback_and_epoch();
    test_adapters_null_native_and_mixer();
    print("audio engine sim tests ok\n");
}
