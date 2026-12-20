// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// RUN: goose build -O2 -o %t.exe %s
// RUN: %t.exe
// CHECK: process_loopback=
// CHECK: audio capture tests ok
import std;
import audio from "..";

inline fn abs_f32(x: f32) -> f32 {
    return if x < 0.0 { -x } else { x };
}

fn is_valid_utf8(s: const u8[:]) -> bool {
    var i: i64 = 0;
    while i < s.len {
        let b = s[i];
        if b < 0x80 {
            i += 1;
            continue;
        }
        var need: i64 = 0;
        if (b & 0xE0) == 0xC0 {
            guard b >= 0xC2 else { return false; }
            need = 1;
        } else if (b & 0xF0) == 0xE0 {
            need = 2;
        } else if (b & 0xF8) == 0xF0 {
            guard b <= 0xF4 else { return false; }
            need = 3;
        } else {
            return false;
        }
        guard i + need < s.len else { return false; }
        for k in 1..(need + 1) {
            guard (s[i + k] & 0xC0) == 0x80 else { return false; }
        }
        i += need + 1;
    }
    return true;
}

fn test_device_entry_abi_and_enum() {
    let probe = audio::AudioDeviceEntry { .. };
    var abi_pair: audio::AudioDeviceEntry[2] = [probe; 2];
    assert(bytes_of(abi_pair).len == 520);
    assert(probe.id.len == 128 && probe.name.len == 128);
    assert(probe.id_len == 0 && probe.name_len == 0 && !probe.is_default);

    var empty: audio::AudioDeviceEntry[1] = [audio::AudioDeviceEntry { .. }; 1];
    assert(audio::audio_enum_devices(audio::AudioDeviceFlow.Render, empty[0..0]) == 0);

    var renders: audio::AudioDeviceEntry[32] = [audio::AudioDeviceEntry { .. }; 32];
    let n_render = audio::audio_enum_devices(audio::AudioDeviceFlow.Render, renders[..]);
    assert(n_render >= 0 && n_render <= 32);

    var def_render_cnt: i64 = 0;
    for i in n_render {
        let d .= renders[i];
        assert(d.id_len > 0 && d.id_len <= 128);
        assert(d.name_len <= 128);
        assert(d.flow == 0);
        assert(is_valid_utf8(d.id_str()));
        assert(is_valid_utf8(d.name_str()));
        if d.is_default {
            def_render_cnt += 1;
        }
    }
    assert(def_render_cnt <= 1);

    var captures: audio::AudioDeviceEntry[32] = [audio::AudioDeviceEntry { .. }; 32];
    let n_cap = audio::audio_enum_devices(audio::AudioDeviceFlow.Capture, captures[..]);
    assert(n_cap >= 0 && n_cap <= 32);

    var def_cap_cnt: i64 = 0;
    for i in n_cap {
        let d .= captures[i];
        assert(d.id_len > 0 && d.id_len <= 128);
        assert(d.name_len <= 128);
        assert(d.flow == 1);
        assert(is_valid_utf8(d.id_str()));
        assert(is_valid_utf8(d.name_str()));
        if d.is_default {
            def_cap_cnt += 1;
        }
    }
    assert(def_cap_cnt <= 1);

    var all_devs: audio::AudioDeviceEntry[64] = [audio::AudioDeviceEntry { .. }; 64];
    let n_all = audio::audio_enum_devices(audio::AudioDeviceFlow.All, all_devs[..]);
    assert(n_all >= 0 && n_all <= 64);
    for i in n_all {
        assert(all_devs[i].flow == 0 || all_devs[i].flow == 1);
        assert(is_valid_utf8(all_devs[i].name_str()));
    }
    if n_render > 0 && n_cap > 0 && n_render + n_cap <= 64 {
        assert(n_all >= n_render && n_all >= n_cap);
    }
}

fn test_output_device_selection_and_fallback() {
    var cfg = audio::AudioOutputConfig { backend: audio::AudioBackend.Null, .. };
    var too_long: u8[129] = [65; 129];
    assert(!cfg.set_device_id(too_long));
    var has_nul: u8[4] = [65, 0, 66, 67];
    assert(!cfg.set_device_id(has_nul));
    assert(cfg.set_device_id("dev-123"));
    assert(cfg.device_id_str() == "dev-123");

    var null_sink = audio::AudioSink { .. };
    assert(null_sink.open(audio::AudioOutputConfig {
        backend: audio::AudioBackend.Null,
        ..
    }));
    assert(!null_sink.used_fallback());
    assert(null_sink.resolved_device_id_str().len == 0);
    null_sink.close();

    assert(null_sink.open_device(audio::AudioOutputConfig {
        backend: audio::AudioBackend.Null,
        ..
    }, "missing-dev"));
    assert(null_sink.used_fallback());
    assert(!null_sink.open_device(audio::AudioOutputConfig {
        backend: audio::AudioBackend.Null,
        ..
    }, too_long));
    assert(!null_sink.is_open);

    // Non-existent device ID on Auto/OsNative must fall back cleanly and mark fallback_used.
    var fb_sink = audio::AudioSink { .. };
    assert(fb_sink.open_device(audio::AudioOutputConfig {
        backend: audio::AudioBackend.Auto,
        ..
    }, "kometa-nonexistent-render-endpoint-id"));
    assert(fb_sink.is_open);
    assert(fb_sink.used_fallback());
    if fb_sink.backend() == audio::AudioBackend.OsNative &&
       fb_sink.native_driver_name() == "wasapi" {
        assert(fb_sink.resolved_device_id_str().len > 0);
    }
    fb_sink.close();

    // If an active render endpoint is enumerated, verify exact open preserves device ID without fallback.
    var renders: audio::AudioDeviceEntry[16] = [audio::AudioDeviceEntry { .. }; 16];
    let n_render = audio::audio_enum_devices(audio::AudioDeviceFlow.Render, renders[..]);
    if n_render > 0 {
        var exact_idx: i64 = 0;
        for i in n_render {
            if renders[i].is_default {
                exact_idx = i;
                break;
            }
        }
        let target_id = renders[exact_idx].id_str();
        var exact_sink = audio::AudioSink { .. };
        if exact_sink.open_device(audio::AudioOutputConfig {
            backend: audio::AudioBackend.OsNative,
            ..
        }, target_id) {
            assert(!exact_sink.used_fallback());
            assert(exact_sink.resolved_device_id_str() == target_id);
            exact_sink.close();
        }
    }
}

fn test_capture_validation_feedback_guard_and_loopback() {
    var cap = audio::AudioCapture { .. };
    var pcm: f32[64] = [0.0; 64];

    // Closed handle operations fail closed.
    assert(!cap.is_open);
    assert(cap.read_f32(pcm) == 0);
    assert(cap.queued_frames() == 0);
    assert(cap.overflow_frames() == 0);
    assert(cap.underrun_frames() == 0);
    cap.flush();
    cap.close();

    // Invalid configs fail closed with InvalidConfig.
    assert(!cap.open(audio::AudioCaptureConfig { mode: audio::CaptureMode.None, .. }));
    assert(cap.status == audio::CaptureStatus.InvalidConfig);

    assert(!cap.open(audio::AudioCaptureConfig {
        mode:        audio::CaptureMode.ProcessLoopback,
        sample_rate: 44100,
        target_pid:  1,
        ..
    }));
    assert(cap.status == audio::CaptureStatus.InvalidConfig);

    assert(!cap.open(audio::AudioCaptureConfig {
        mode:       audio::CaptureMode.ProcessLoopback,
        channels:   1,
        target_pid: 1,
        ..
    }));
    assert(cap.status == audio::CaptureStatus.InvalidConfig);

    assert(!cap.open(audio::AudioCaptureConfig {
        mode:          audio::CaptureMode.ProcessLoopback,
        buffer_frames: 0,
        target_pid:    1,
        ..
    }));
    assert(cap.status == audio::CaptureStatus.InvalidConfig);

    assert(!cap.open_process_loopback(0, 1024));
    assert(cap.status == audio::CaptureStatus.InvalidConfig);
    assert(!cap.open_endpoint("", 1024));
    assert(cap.status == audio::CaptureStatus.InvalidConfig);

    var bad_id: u8[129] = [66; 129];
    assert(!cap.open_endpoint(bad_id, 1024));
    assert(cap.status == audio::CaptureStatus.InvalidConfig);

    // Feedback guard: opening Endpoint capture on the active OsNative render device ID MUST fail.
    var os_sink, os_ok = audio::audio_open(audio::AudioOutputConfig {
        backend: audio::AudioBackend.OsNative,
        ..
    });
    if os_ok {
        let rid = os_sink.resolved_device_id_str();
        if rid.len > 0 {
            assert(!cap.open_endpoint(rid, 1024));
            assert(cap.status == audio::CaptureStatus.FeedbackBlocked);
            assert(!cap.is_open);
        }
        os_sink.close();
    }

    // Missing capture endpoint ID fails closed without crashing.
    assert(!cap.open_endpoint("kometa-missing-capture-endpoint", 1024));
    assert(!cap.is_open);

    // ProcessLoopback lifecycle: either opens cleanly (Win10 20348+ / Win11) or returns Unsupported.
    let self_pid = audio::current_pid();
    let pl_ok = cap.open_process_loopback(self_pid, 2048);
    if pl_ok {
        assert(cap.is_open);
        assert(cap.mode == audio::CaptureMode.ProcessLoopback);
        assert(cap.status == audio::CaptureStatus.Ok);
        assert(cap.capacity_frames == 2048);
        let _ = cap.read_f32(pcm);
        cap.flush();
        assert(cap.queued_frames() == 0);
        // Re-opening replaces the previous capture stream cleanly.
        assert(cap.open_process_loopback(self_pid, 1024));
        assert(cap.is_open && cap.capacity_frames == 1024);
        cap.close();
        assert(!cap.is_open);
        print("process_loopback=exercised\n");
    } else {
        assert(!cap.is_open);
        assert(cap.is_unsupported() || cap.status == audio::CaptureStatus.InitFailed);
        print("process_loopback=unavailable status=", cap.status, "\n");
    }

    var cap2, cap2_ok = audio::audio_capture_open(audio::AudioCaptureConfig {
        mode:       audio::CaptureMode.ProcessLoopback,
        target_pid: self_pid,
        ..
    });
    if cap2_ok {
        assert(cap2.is_open);
        cap2.close();
        assert(!cap2.is_open);
    } else {
        assert(!cap2.is_open);
    }
}

fn test_mixer_live_input_silence_and_drift() {
    var bus = audio::MixerBus { .. };
    assert(bus.init(audio::MixerBusConfig {
        sample_rate:         48000,
        max_slots:           8,
        default_ring_frames: 2048,
        ..
    }));

    // Non-live slot still stalls render_mix on empty ring.
    let s_norm = bus.slot_open(audio::MixerSlotConfig {
        sample_rate: 48000,
        channels:    2,
        live_input:  false,
        ..
    });
    assert(s_norm != 0);
    var out: f32[256] = [9.0; 256];
    assert(bus.render_mix(out) == 0);
    assert(out[0] == 0.0);
    assert(bus.slot_close(s_norm));

    // Live-input unity slot emits silence on underrun instead of stalling render_mix.
    let s_live = bus.slot_open(audio::MixerSlotConfig {
        sample_rate: 48000,
        channels:    2,
        live_input:  true,
        ..
    });
    assert(s_live != 0);
    assert(bus.render_mix(out) == 128);
    assert(out[0] == 0.0 && out[255] == 0.0);
    assert(bus.slot_played_frames(s_live) == 0);
    assert(!bus.slot_finished(s_live));

    // Partial fill: 32 real frames followed by 96 silence-padded frames.
    var live_in: f32[64] = [0.0; 64];
    for f in 32 {
        live_in[f * 2] = 0.4;
        live_in[f * 2 + 1] = -0.4;
    }
    assert(bus.slot_write_f32(s_live, live_in) == 32);
    assert(bus.render_mix(out) == 128);
    assert(abs_f32(out[0] - 0.4) < 1e-6 && abs_f32(out[1] + 0.4) < 1e-6);
    assert(abs_f32(out[62] - 0.4) < 1e-6 && abs_f32(out[63] + 0.4) < 1e-6);
    assert(out[64] == 0.0 && out[255] == 0.0);
    assert(bus.slot_played_frames(s_live) == 32);

    // Paused live-input slot stops emitting silence until resumed.
    assert(bus.slot_pause(s_live));
    assert(bus.render_mix(out) == 0);
    assert(bus.slot_play(s_live));

    // Clock-drift resampled path across [0.995, 1.005].
    assert(bus.slot_set_playback_rate(s_live, 0.995));
    assert(bus.render_mix(out) == 128);
    assert(out[0] == 0.0 && out[255] == 0.0);

    var stream: f32[1024] = [0.0; 1024];
    for f in 512 {
        stream[f * 2] = 0.25;
        stream[f * 2 + 1] = -0.25;
    }
    assert(bus.slot_write_f32(s_live, stream) == 512);
    assert(bus.slot_set_playback_rate(s_live, 1.005));
    for _ in 6 {
        assert(bus.render_mix(out) == 128);
        for k in 256 {
            assert(out[k] >= -1.0 && out[k] <= 1.0);
        }
    }
    assert(bus.slot_played_frames(s_live) > 32);
    assert(bus.slot_mark_eos(s_live));
    assert(bus.render_mix(out) >= 0);
    assert(bus.slot_finished(s_live));
    bus.close();
}

fn main() {
    test_device_entry_abi_and_enum();
    test_output_device_selection_and_fallback();
    test_capture_validation_feedback_guard_and_loopback();
    test_mixer_live_input_silence_and_drift();
    print("audio capture tests ok\n");
}
