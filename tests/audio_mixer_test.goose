// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// RUN: goose build -O2 -o %t.exe %s
// RUN: %t.exe
// CHECK: audio mixer tests ok
import std;
import audio from "..";

inline fn abs_f32(x: f32) -> f32 {
    return if x < 0.0 { -x } else { x };
}

inline fn approx_f32(a: f32, b: f32, tol: f32) -> bool {
    return abs_f32(a - b) <= tol;
}

// Polynomial sine approximation on [0, +inf) for self-contained test wave generation.
fn test_sin(rad: f64) -> f64 {
    let tau = 6.28318530717958647692;
    let pi = 3.14159265358979323846;
    let half_pi = 1.57079632679489661923;
    let turns = (rad / tau) as! i64;
    var r = rad - turns * tau;
    if r > pi { r -= tau; } else if r < -pi { r += tau; }
    if r > half_pi { r = pi - r; } else if r < -half_pi { r = -pi - r; }
    let r2 = r * r;
    var p: f64 = -2.505210838544172e-8;
    p = p * r2 + 2.755731922398589e-6;
    p = p * r2 - 1.984126984126984e-4;
    p = p * r2 + 8.333333333333333e-3;
    p = p * r2 - 1.666666666666667e-1;
    return r * (1.0 + r2 * p);
}

fn test_bus_config_and_handle_generation() {
    var bus = audio::MixerBus { .. };
    assert(!bus.init(audio::MixerBusConfig { sample_rate: 7999, .. }));
    assert(!bus.init(audio::MixerBusConfig { sample_rate: 192001, .. }));
    assert(!bus.init(audio::MixerBusConfig { max_slots: 0, .. }));
    assert(!bus.init(audio::MixerBusConfig { max_slots: 65, .. }));
    assert(!bus.init(audio::MixerBusConfig { default_ring_frames: 0, .. }));
    assert(!bus.init(audio::MixerBusConfig { master_gain: -0.1, .. }));
    assert(!bus.initialized);

    assert(bus.init(audio::MixerBusConfig {
        sample_rate:         48000,
        max_slots:           24,
        default_ring_frames: 1024,
        ..
    }));
    assert(bus.initialized);
    assert(bus.active_slot_count() == 0);

    // Invalid slot configs must fail closed.
    assert(bus.slot_open(audio::MixerSlotConfig { sample_rate: 4000, .. }) == 0);
    assert(bus.slot_open(audio::MixerSlotConfig { channels: 0, .. }) == 0);
    assert(bus.slot_open(audio::MixerSlotConfig { channels: 9, .. }) == 0);
    assert(bus.slot_open(audio::MixerSlotConfig { volume: -1.0, .. }) == 0);
    assert(bus.slot_open(audio::MixerSlotConfig { playback_rate: 0.0, .. }) == 0);
    assert(bus.slot_open(audio::MixerSlotConfig { playback_rate: 32.0, .. }) == 0);

    // Open and close a slot; stale handle must stay rejected even after reuse.
    let h1 = bus.slot_open(audio::MixerSlotConfig { ring_frames: 256, .. });
    assert(h1 != 0);
    assert(bus.slot_is_open(h1));
    assert(bus.active_slot_count() == 1);
    assert(bus.slot_close(h1));
    assert(!bus.slot_is_open(h1));
    assert(bus.active_slot_count() == 0);

    let h2 = bus.slot_open(audio::MixerSlotConfig { ring_frames: 256, .. });
    assert(h2 != 0 && h2 != h1);
    assert(!bus.slot_is_open(h1));
    assert(!bus.slot_close(h1));
    assert(!bus.slot_play(h1));
    assert(!bus.slot_pause(h1));
    assert(!bus.slot_set_volume(h1, 0.5));
    var pcm: f32[4] = [0.5; 4];
    assert(bus.slot_write_f32(h1, pcm) == 0);

    assert(bus.slot_close(h2));
    bus.close();
    assert(!bus.initialized);
}

fn test_20_concurrent_slots_multichannel_and_clip() {
    var bus = audio::MixerBus { .. };
    assert(bus.init(audio::MixerBusConfig {
        sample_rate:         48000,
        max_slots:           24,
        default_ring_frames: 256,
        master_gain:         1.0,
        clip_mode:           audio::BusClipMode.HardClamp,
    }));

    var handles: u64[20] = [0; 20];
    // Open 18 stereo slots + 1 mono slot + 1 6ch (5.1) slot = 20 concurrent slots.
    for i in 18 {
        let h = bus.slot_open(audio::MixerSlotConfig {
            sample_rate: 48000,
            channels:    2,
            volume:      0.05,
            ..
        });
        assert(h != 0);
        handles[i] = h;
        var chunk: f32[16] = [0.0; 16];
        for f in 8 {
            chunk[f * 2] = 0.5;
            chunk[f * 2 + 1] = -0.5;
        }
        assert(bus.slot_write_f32(h, chunk) == 8);
    }

    let h_mono = bus.slot_open(audio::MixerSlotConfig {
        sample_rate: 48000,
        channels:    1,
        volume:      0.2,
        ..
    });
    assert(h_mono != 0);
    handles[18] = h_mono;
    var mono_pcm: f32[8] = [0.5; 8];
    assert(bus.slot_write_f32(h_mono, mono_pcm) == 8);

    // 5.1 layout: L, R, C, LFE, Ls, Rs -> L_out = L + 0.7071*C + 0.7071*Ls
    let h_51 = bus.slot_open(audio::MixerSlotConfig {
        sample_rate: 48000,
        channels:    6,
        volume:      1.0,
        ..
    });
    assert(h_51 != 0);
    handles[19] = h_51;
    var pcm51: f32[48] = [0.0; 48];
    for f in 8 {
        pcm51[f * 6] = 0.1;
        pcm51[f * 6 + 1] = -0.1;
        pcm51[f * 6 + 2] = 0.2;
    }
    assert(bus.slot_write_f32(h_51, pcm51) == 8);
    assert(bus.active_slot_count() == 20);

    var out: f32[16] = [0.0; 16];
    let mixed = bus.render_mix(out);
    assert(mixed == 8);
    assert(bus.rendered_frames() == 8);

    // Expected L = 18*(0.5*0.05) + 0.5*0.2 + (0.1 + 0.2*0.70710678) = 0.45 + 0.1 + 0.241421 = 0.791421
    // Expected R = 18*(-0.5*0.05) + 0.5*0.2 + (-0.1 + 0.2*0.70710678) = -0.45 + 0.1 + 0.041421 = -0.308579
    assert(approx_f32(out[0], 0.791421, 1e-4));
    assert(approx_f32(out[1], -0.308579, 1e-4));
    assert(approx_f32(out[14], 0.791421, 1e-4));
    assert(approx_f32(out[15], -0.308579, 1e-4));

    // NaN/Inf sanitization + HardClamp saturation check.
    var zero_f: f32 = 0.0;
    var one_f:  f32 = 1.0;
    let nan_v: f32 = zero_f / zero_f;
    let inf_v: f32 = one_f / zero_f;
    var dirty: f32[8] = [nan_v, inf_v, 30.0, -30.0, 0.5, -0.5, 0.5, -0.5];
    assert(bus.slot_write_f32(handles[0], dirty) == 4);
    assert(bus.slot_set_volume(handles[0], 1.0, 0));
    var out2: f32[8] = [9.0; 8];
    assert(bus.render_mix(out2) == 4);
    assert(out2[0] == 0.0 && out2[1] == 0.0);
    assert(out2[2] == 1.0 && out2[3] == -1.0);

    for i in 20 {
        assert(bus.slot_close(handles[i]));
    }
    assert(bus.active_slot_count() == 0);

    // Reopening the same 20 slot geometries must reuse all spans without growing backing storage.
    let peak_samples = bus.samples.len;
    for i in 18 {
        handles[i] = bus.slot_open(audio::MixerSlotConfig {
            sample_rate: 48000,
            channels:    2,
            ..
        });
        assert(handles[i] != 0);
    }
    handles[18] = bus.slot_open(audio::MixerSlotConfig {
        sample_rate: 48000,
        channels:    1,
        ..
    });
    handles[19] = bus.slot_open(audio::MixerSlotConfig {
        sample_rate: 48000,
        channels:    6,
        ..
    });
    assert(handles[18] != 0 && handles[19] != 0);
    assert(bus.samples.len == peak_samples);
    for i in 20 {
        assert(bus.slot_close(handles[i]));
    }
    assert(bus.active_slot_count() == 0);
}

fn test_soft_tanh_and_master_gain_ramp() {
    var bus = audio::MixerBus { .. };
    assert(bus.init(audio::MixerBusConfig {
        sample_rate:         48000,
        max_slots:           4,
        default_ring_frames: 256,
        master_gain:         2.0,
        clip_mode:           audio::BusClipMode.SoftTanh,
    }));

    let s = bus.slot_open(audio::MixerSlotConfig { sample_rate: 48000, channels: 2, .. });
    assert(s != 0);
    var src: f32[200] = [1.0; 200];
    assert(bus.slot_write_f32(s, src) == 100);

    var out1: f32[40] = [0.0; 40];
    assert(bus.render_mix(out1) == 20);
    // Input 1.0 * master 2.0 -> SoftTanh(2.0) in (0.9, 1.0).
    assert(out1[0] > 0.9 && out1[0] < 1.0);

    // Master gain ramps down to 0.5 over 40 frames.
    assert(bus.set_master_gain(0.5, 40));
    var out2: f32[160] = [0.0; 160];
    assert(bus.render_mix(out2) == 80);
    assert(out2[0] > out2[78]);
    // At frame 39 (index 78), master gain reaches 0.5 -> SoftTanh(0.5) < 0.5.
    assert(out2[78] > 0.45 && out2[78] < 0.5);
    assert(approx_f32(out2[158], out2[78], 1e-6));
}

fn test_gain_ramp_mute_and_pause() {
    var bus = audio::MixerBus { .. };
    assert(bus.init(audio::MixerBusConfig {
        sample_rate:         48000,
        max_slots:           4,
        default_ring_frames: 1024,
        ..
    }));

    let s = bus.slot_open(audio::MixerSlotConfig {
        sample_rate: 48000,
        channels:    2,
        volume:      1.0,
        ..
    });
    assert(s != 0);

    var src: f32[400] = [0.0; 400];
    for f in 200 {
        src[f * 2] = 1.0;
        src[f * 2 + 1] = -1.0;
    }
    assert(bus.slot_write_f32(s, src) == 200);

    // Ramp down from 1.0 to 0.25 over 100 frames.
    assert(bus.slot_set_volume(s, 0.25, 100));
    var out1: f32[200] = [0.0; 200];
    assert(bus.render_mix(out1) == 100);
    var prev = out1[0];
    assert(prev < 1.0 && prev > 0.98);
    for f in 1..100 {
        let cur = out1[f * 2];
        assert(cur < prev);
        assert(prev - cur <= 0.008);
        prev = cur;
    }
    assert(approx_f32(out1[198], 0.25, 1e-6));

    // Pause silences output without consuming remaining frames.
    assert(bus.slot_pause(s));
    assert(!bus.slot_is_playing(s));
    var idle_out: f32[32] = [5.0; 32];
    assert(bus.render_mix(idle_out) == 0);
    assert(idle_out[0] == 0.0);
    assert(bus.slot_queued_frames(s) == 100);

    // Resume + mute ramp to 0.0 over 50 frames.
    assert(bus.slot_play(s));
    assert(bus.slot_set_muted(s, true, 50));
    var out2: f32[100] = [0.0; 100];
    assert(bus.render_mix(out2) == 50);
    assert(out2[0] < 0.25 && out2[0] > 0.24);
    assert(out2[98] == 0.0 && out2[99] == 0.0);

    // Unmute ramp back to stored volume (0.25) over 50 frames.
    assert(bus.slot_set_muted(s, false, 50));
    var out3: f32[100] = [0.0; 100];
    assert(bus.render_mix(out3) == 50);
    assert(out3[0] > 0.0 && out3[0] < 0.01);
    assert(approx_f32(out3[98], 0.25, 1e-6));
}

fn test_hermite_resample_playback_rate_and_short_eos() {
    var bus = audio::MixerBus { .. };
    assert(bus.init(audio::MixerBusConfig {
        sample_rate:         48000,
        max_slots:           8,
        default_ring_frames: 2048,
        ..
    }));

    // 44100 Hz 1000 Hz sine -> 48000 Hz bus.
    let s = bus.slot_open(audio::MixerSlotConfig {
        sample_rate: 44100,
        channels:    2,
        ..
    });
    assert(s != 0);

    let tau = 6.28318530717958647692;
    var in44: f32[882] = [0.0; 882];
    for n in 441 {
        let t = (n as f64) / 44100.0;
        let v = test_sin(tau * 1000.0 * t) as f32;
        in44[n * 2] = v;
        in44[n * 2 + 1] = -v;
    }
    assert(bus.slot_write_f32(s, in44) == 441);
    assert(bus.slot_mark_eos(s));

    var out48: f32[1200] = [0.0; 1200];
    let n_out = bus.render_mix(out48);
    assert(n_out >= 478 && n_out <= 482);
    assert(bus.slot_finished(s));
    assert(bus.slot_played_frames(s) == 441);

    for m in 4..475 {
        let t = (m as f64) / 48000.0;
        let exp = test_sin(tau * 1000.0 * t) as f32;
        assert(approx_f32(out48[m * 2], exp, 0.01));
        assert(approx_f32(out48[m * 2 + 1], -exp, 0.01));
    }

    // 2-frame short EOS flush on resampled slot must complete without hanging.
    let s_short = bus.slot_open(audio::MixerSlotConfig { sample_rate: 44100, .. });
    assert(s_short != 0);
    var two: f32[4] = [0.5, -0.5, 0.25, -0.25];
    assert(bus.slot_write_f32(s_short, two) == 2);
    assert(bus.slot_mark_eos(s_short));
    var short_out: f32[16] = [0.0; 16];
    let n_short = bus.render_mix(short_out);
    assert(n_short > 0 && n_short <= 4);
    assert(bus.slot_finished(s_short));
    assert(bus.slot_played_frames(s_short) == 2);

    // playbackRate = 2.0 advances source played_frames at 2x speed, and flush+seek updates clock.
    let s_rate = bus.slot_open(audio::MixerSlotConfig {
        sample_rate:   48000,
        channels:      2,
        playback_rate: 2.0,
        ..
    });
    assert(s_rate != 0);
    var ramp_in: f32[2000] = [0.0; 2000];
    for f in 1000 {
        let v: f32 = (f / 1000.0) as f32;
        ramp_in[f * 2] = v;
        ramp_in[f * 2 + 1] = -v;
    }
    assert(bus.slot_write_f32(s_rate, ramp_in) == 1000);
    var rate_out: f32[500] = [0.0; 500];
    assert(bus.render_mix(rate_out) == 250);
    let played_2x = bus.slot_played_frames(s_rate);
    assert(played_2x >= 496 && played_2x <= 502);

    // Flush & seek clock update.
    assert(bus.slot_flush(s_rate));
    assert(bus.slot_queued_frames(s_rate) == 0);
    assert(!bus.slot_finished(s_rate));
    assert(bus.slot_set_played_frames(s_rate, 10000));
    var tail: f32[200] = [0.3; 200];
    assert(bus.slot_set_playback_rate(s_rate, 1.0));
    assert(bus.slot_write_f32(s_rate, tail) == 100);
    assert(bus.slot_mark_eos(s_rate));
    var tail_out: f32[200] = [0.0; 200];
    assert(bus.render_mix(tail_out) == 100);
    assert(bus.slot_finished(s_rate));
    assert(bus.slot_played_frames(s_rate) == 10100);

    // Dynamic playback_rate switch 1.0 -> 0.5 -> 1.0.
    let s_dyn = bus.slot_open(audio::MixerSlotConfig { sample_rate: 48000, channels: 2, .. });
    assert(s_dyn != 0);
    var dyn_in: f32[1600] = [0.4; 1600];
    assert(bus.slot_write_f32(s_dyn, dyn_in) == 800);
    var dyn_out: f32[400] = [0.0; 400];
    assert(bus.render_mix(dyn_out) == 200);
    assert(bus.slot_played_frames(s_dyn) == 200);
    assert(bus.slot_set_playback_rate(s_dyn, 0.5));
    assert(bus.render_mix(dyn_out) == 200);
    let after_half = bus.slot_played_frames(s_dyn);
    assert(after_half >= 298 && after_half <= 302);
}

fn test_resampled_pump_and_sink_mismatch() {
    var bus = audio::MixerBus { .. };
    assert(bus.init(audio::MixerBusConfig {
        sample_rate:         48000,
        max_slots:           4,
        default_ring_frames: 2048,
        ..
    }));

    // Mismatched sink sample rate or mono sink fails cleanly returning 0.
    var bad_rate_sink, ok_bad = audio::audio_open(audio::AudioOutputConfig {
        sample_rate:   44100,
        channels:      2,
        buffer_frames: 1024,
        backend:       audio::AudioBackend.Null,
    });
    assert(ok_bad);
    let s = bus.slot_open(audio::MixerSlotConfig { sample_rate: 44100, channels: 2, .. });
    assert(s != 0);
    var src44: f32[882] = [0.25; 882];
    assert(bus.slot_write_f32(s, src44) == 441);
    assert(bus.slot_mark_eos(s));
    assert(bus.pump_to_sink(bad_rate_sink, 512) == 0);
    assert(bus.slot_played_frames(s) == 0);
    bad_rate_sink.close();

    var good_sink, ok_good = audio::audio_open(audio::AudioOutputConfig {
        sample_rate:   48000,
        channels:      2,
        buffer_frames: 1024,
        backend:       audio::AudioBackend.Null,
    });
    assert(ok_good);
    let pumped = bus.pump_to_sink(good_sink, 1024);
    assert(pumped >= 478 && pumped <= 482);
    assert(bus.slot_finished(s));
    assert(good_sink.drain_pending());
    assert(good_sink.played_frames() == (pumped as! u64));
    good_sink.close();
    bus.close();
}

fn test_long_streaming_track_pump_to_null_sink() {
    var bus = audio::MixerBus { .. };
    assert(bus.init(audio::MixerBusConfig {
        sample_rate:         48000,
        max_slots:           16,
        default_ring_frames: 8192,
        ..
    }));

    var sink, ok = audio::audio_open(audio::AudioOutputConfig {
        sample_rate:   48000,
        channels:      2,
        buffer_frames: 4096,
        backend:       audio::AudioBackend.Null,
    });
    assert(ok);

    let s = bus.slot_open(audio::MixerSlotConfig { sample_rate: 48000, channels: 2, .. });
    assert(s != 0);

    // Stream 24000 frames (well above 4096) in 1200-frame chunks while pumping into a 4096-frame sink.
    let total_frames: i64 = 24000;
    var fed:          i64 = 0;
    var pumped_total: i64 = 0;
    var eos_sent = false;
    var chunk:        f32[2400] = [0.0; 2400];
    var drain_buf:    f32[2048] = [0.0; 2048];
    var first_sample: f32       = 0.0;
    var last_sample:  f32       = 0.0;
    var read_total:   i64       = 0;

    while !bus.slot_finished(s) || sink.queued_frames() > 0 {
        if !eos_sent {
            while fed < total_frames && bus.slot_available_write(s) >= 1200 {
                let n = min(1200, total_frames - fed);
                for f in n {
                    let idx = fed + f;
                    let v = ((idx % 1000) as f32) * 0.0005;
                    chunk[f * 2] = v;
                    chunk[f * 2 + 1] = -v;
                }
                let w = bus.slot_write_f32(s, chunk[0..(n * 2)]);
                assert(w == n);
                fed += w;
            }
            if fed == total_frames {
                assert(bus.slot_mark_eos(s));
                eos_sent = true;
            }
        }

        let pumped = bus.pump_to_sink(sink, 1024);
        pumped_total += pumped;
        assert(sink.overflow_frames() == 0);

        let r = sink.read_f32(drain_buf);
        if r > 0 {
            if read_total == 0 {
                first_sample = drain_buf[0];
            }
            last_sample = drain_buf[(r - 1) * 2];
            read_total += r;
        }
    }

    assert(fed == total_frames);
    assert(pumped_total == total_frames);
    assert(read_total == total_frames);
    assert(bus.slot_written_frames(s) == 24000);
    assert(bus.slot_played_frames(s) == 24000);
    assert(bus.slot_overflow_frames(s) == 0);
    assert(sink.played_frames() == 24000);
    assert(approx_f32(first_sample, 0.0, 1e-6));
    assert(approx_f32(last_sample, 999.0 * 0.0005, 1e-6));

    sink.close();
    bus.close();
}

fn main() {
    test_bus_config_and_handle_generation();
    test_20_concurrent_slots_multichannel_and_clip();
    test_soft_tanh_and_master_gain_ramp();
    test_gain_ramp_mute_and_pause();
    test_hermite_resample_playback_rate_and_short_eos();
    test_long_streaming_track_pump_to_null_sink();
    test_resampled_pump_and_sink_mismatch();
    print("audio mixer tests ok\n");
}
