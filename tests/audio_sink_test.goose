// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// RUN: goose build -O2 -o %t.exe %s
// RUN: %t.exe
// CHECK: audio sink tests ok
import std;
import audio from "..";

inline fn abs_f32(x: f32) -> f32 {
    return if x < 0.0 { -x } else { x };
}

fn test_ring_buffer_init_and_pow2() {
    var rb = audio::AudioRingBuffer { .. };
    assert(!rb.is_initialized());
    assert(rb.available_read() == 0);
    assert(rb.available_write() == 0);

    // Invalid configs fail closed without initializing.
    assert(!rb.init(0, 2));
    assert(!rb.init(1 << 21, 2));
    assert(!rb.init(64, 0));
    assert(!rb.init(64, 9));
    assert(!rb.is_initialized());

    // Power-of-two rounding.
    assert(rb.init(1, 2));
    assert(rb.is_initialized());
    assert(rb.capacity() == 2);
    assert(rb.channels() == 2);
    assert(rb.available_read() == 0);
    assert(rb.available_write() == 2);

    assert(rb.init(5, 2));
    assert(rb.capacity() == 8);
    assert(rb.available_write() == 8);
}

fn test_ring_buffer_wraparound_overflow_underrun() {
    var rb = audio::AudioRingBuffer { .. };
    assert(rb.init(4, 2));
    assert(rb.capacity() == 4);

    // Push 3 stereo frames (6 samples) + 1 trailing orphan sample (ignored).
    var src1: f32[7] = [1.0, -1.0, 2.0, -2.0, 3.0, -3.0, 99.0];
    let w1 = rb.push_frames(src1);
    assert(w1 == 3);
    assert(rb.available_read() == 3);
    assert(rb.available_write() == 1);
    assert(rb.write_cursor() == 3);
    assert(rb.read_cursor() == 0);
    assert(rb.overflow_count() == 0);

    // Pop 2 stereo frames.
    var out2: f32[4] = [0.0; 4];
    let r1 = rb.pop_frames(out2);
    assert(r1 == 2);
    assert(out2[0] == 1.0 && out2[1] == -1.0);
    assert(out2[2] == 2.0 && out2[3] == -2.0);
    assert(rb.available_read() == 1);
    assert(rb.available_write() == 3);
    assert(rb.read_cursor() == 2);

    // Push 5 stereo frames when only 3 fit -> writes 3 (wraps across index 3 -> 0..1), drops 2.
    var src2: f32[10] = [4.0, -4.0, 5.0, -5.0, 6.0, -6.0, 7.0, -7.0, 8.0, -8.0];
    let w2 = rb.push_frames(src2);
    assert(w2 == 3);
    assert(rb.overflow_count() == 2);
    assert(rb.available_read() == 4);
    assert(rb.available_write() == 0);
    assert(rb.write_cursor() == 6);

    // Pop 6 stereo frames when only 4 are queued -> reads 4, tracks 2 underrun frames,
    // and leaves trailing sentinel samples untouched.
    var out6: f32[12] = [77.0; 12];
    let r2 = rb.pop_frames(out6);
    assert(r2 == 4);
    assert(rb.underrun_count() == 2);
    assert(rb.available_read() == 0);
    assert(rb.available_write() == 4);
    assert(rb.read_cursor() == 6);
    assert(out6[0] == 3.0 && out6[1] == -3.0);
    assert(out6[2] == 4.0 && out6[3] == -4.0);
    assert(out6[4] == 5.0 && out6[5] == -5.0);
    assert(out6[6] == 6.0 && out6[7] == -6.0);
    assert(out6[8] == 77.0 && out6[11] == 77.0);

    // Discard and reset.
    var src3: f32[6] = [0.25, -0.25, 0.5, -0.5, 0.75, -0.75];
    assert(rb.push_frames(src3) == 3);
    assert(rb.discard_frames(2) == 2);
    assert(rb.available_read() == 1);
    var one: f32[2] = [0.0; 2];
    assert(rb.pop_frames(one) == 1);
    assert(abs_f32(one[0] - 0.75) < 1e-6 && abs_f32(one[1] + 0.75) < 1e-6);

    rb.reset();
    assert(rb.available_read() == 0);
    assert(rb.available_write() == 4);
    assert(rb.overflow_count() == 0);
    assert(rb.underrun_count() == 0);
    assert(rb.read_cursor() == 0);
    assert(rb.write_cursor() == 0);
}

fn test_audio_sink_null_backend_and_ufcs() {
    // Reject invalid output configs cleanly.
    var bad_sink = audio::AudioDevice { .. };
    assert(!bad_sink.open(audio::AudioOutputConfig { sample_rate: 7999, .. }));
    assert(!bad_sink.open(audio::AudioOutputConfig { sample_rate: 192001, .. }));
    assert(!bad_sink.open(audio::AudioOutputConfig { channels: 0, .. }));
    assert(!bad_sink.open(audio::AudioOutputConfig { channels: 9, .. }));
    assert(!bad_sink.open(audio::AudioOutputConfig { buffer_frames: 0, .. }));
    assert(!bad_sink.is_open);

    // Deterministic Null backend via UFCS open.
    var sink = audio::AudioSink { .. };
    let cfg = audio::AudioOutputConfig {
        sample_rate:   48000,
        channels:      2,
        buffer_frames: 8,
        backend:       audio::AudioBackend.Null,
    };
    assert(sink.open(cfg));
    assert(sink.is_open);
    assert(sink.backend() == audio::AudioBackend.Null);
    assert(sink.capacity_frames == 8);
    assert(sink.queued_frames() == 0);
    assert(sink.available_write() == 8);
    assert(sink.played_frames() == 0);
    assert(sink.native_driver_name() == "null");
    assert(!sink.is_paused());

    var pcm_a: f32[8] = [0.1, -0.1, 0.2, -0.2, 0.3, -0.3, 0.4, -0.4];
    assert(sink.write_f32(pcm_a) == 4);
    assert(sink.queued_frames() == 4);
    assert(sink.available_write() == 4);

    // Pause / resume preserves queued frames and accepts writes while paused.
    assert(sink.pause());
    assert(sink.is_paused());
    assert(sink.pause());
    var pcm_b: f32[12] = [0.5, -0.5, 0.6, -0.6, 0.7, -0.7, 0.8, -0.8, 0.9, -0.9, 1.0, -1.0];
    // Only 4 frames fit in the 8-frame ring -> 2 frames overflow.
    assert(sink.write_f32(pcm_b) == 4);
    assert(sink.queued_frames() == 8);
    assert(sink.available_write() == 0);
    assert(sink.overflow_frames() == 2);
    // Drain fails cleanly while paused with pending audio.
    assert(!sink.drain_pending());

    assert(sink.resume());
    assert(!sink.is_paused());
    assert(sink.resume());
    assert(sink.queued_frames() == 8);

    // Drain via read_f32 and verify exact round-trip + underrun + played_frames tracking.
    var out_all: f32[20] = [0.0; 20];
    let drained = sink.read_f32(out_all);
    assert(drained == 8);
    assert(sink.queued_frames() == 0);
    assert(sink.available_write() == 8);
    assert(sink.played_frames() == 8);
    assert(sink.underrun_frames() == 2);
    assert(abs_f32(out_all[0] - 0.1) < 1e-6);
    assert(abs_f32(out_all[15] + 0.8) < 1e-6);

    // flush discards pending frames without advancing played_frames.
    assert(sink.write_f32(pcm_a) == 4);
    assert(sink.queued_frames() == 4);
    sink.flush();
    assert(sink.queued_frames() == 0);
    assert(sink.available_write() == 8);
    assert(sink.played_frames() == 8);

    // drain_pending consumes queued frames and advances played_frames on Null.
    assert(sink.write_f32(pcm_a) == 4);
    assert(sink.drain_pending());
    assert(sink.queued_frames() == 0);
    assert(sink.played_frames() == 12);

    // Multi-sink pooling & close cleanup.
    var sink2, ok2 = audio::audio_open(audio::AudioOutputConfig {
        sample_rate:   44100,
        channels:      1,
        buffer_frames: 16,
        backend:       audio::AudioBackend.Null,
    });
    assert(ok2);
    var mono: f32[3] = [0.25, -0.5, 0.75];
    assert(sink2.write_f32(mono) == 3);
    assert(sink2.queued_frames() == 3);

    // Re-opening an open sink replaces it cleanly without leaking.
    assert(sink2.open(cfg));
    assert(sink2.queued_frames() == 0);
    assert(sink2.played_frames() == 0);

    sink.close();
    sink2.close();
    assert(!sink.is_open);
    assert(sink.native_driver_name() == "closed");
    assert(sink.queued_frames() == 0);
    assert(sink.played_frames() == 0);
    assert(sink.available_write() == 0);
    assert(sink.write_f32(pcm_a) == 0);
    assert(!sink.drain_pending());
    assert(!sink.pause());
    assert(!sink.resume());
    sink.flush();
    sink.close();
}

fn test_os_native_and_auto_fallback() {
    let os_avail = audio::audio_os_available();

    // Invalid configs must fail closed even on OsNative.
    var bad_os, bad_os_ok = audio::audio_open(audio::AudioOutputConfig {
        sample_rate: 0,
        backend:     audio::AudioBackend.OsNative,
        ..
    });
    assert(!bad_os_ok && !bad_os.is_open);

    // Verify OsNative either opens cleanly (if device exists) or fails closed without crashing.
    var os_sink, os_ok = audio::audio_open(audio::AudioOutputConfig {
        sample_rate:   48000,
        channels:      2,
        buffer_frames: 2048,
        backend:       audio::AudioBackend.OsNative,
    });
    var silence: f32[512] = [0.0; 512];
    if os_ok {
        assert(os_sink.is_open);
        assert(os_sink.backend() == audio::AudioBackend.OsNative);
        assert(os_sink.native_driver_name() != "null" && os_sink.native_driver_name() != "closed");
        assert(os_sink.available_write() == 2048);
        assert(os_sink.played_frames() == 0);
        assert(os_sink.pause());
        assert(os_sink.is_paused());
        let wrote = os_sink.write_f32(silence);
        assert(wrote == 256);
        assert(os_sink.queued_frames() == 256);
        assert(os_sink.overflow_frames() == 0);
        assert(!os_sink.drain_pending(20));

        // Flush discards paused audio without crediting played_frames.
        os_sink.flush();
        assert(os_sink.queued_frames() == 0);
        assert(os_sink.played_frames() == 0);
        assert(os_sink.available_write() == 2048);

        assert(os_sink.resume());
        assert(!os_sink.is_paused());
        assert(os_sink.write_f32(silence) == 256);
        assert(os_sink.drain_pending(5000));
        assert(os_sink.queued_frames() == 0);
        assert(os_sink.played_frames() == 256);

        assert(os_sink.write_f32(silence) == 256);
        assert(os_sink.drain_pending(5000));
        assert(os_sink.queued_frames() == 0);
        assert(os_sink.played_frames() == 512);

        os_sink.close();
        assert(!os_sink.is_open);
        assert(os_sink.write_f32(silence) == 0);
        assert(os_sink.played_frames() == 0);
    } else {
        assert(!os_sink.is_open);
        assert(os_sink.write_f32(silence) == 0);
        assert(os_sink.queued_frames() == 0);
        assert(!os_sink.pause());
        assert(!os_sink.resume());
        os_sink.close();
    }

    // Verify Auto always opens cleanly (OsNative when available, Null fallback otherwise).
    var auto_sink, auto_ok = audio::audio_open(audio::AudioOutputConfig {
        sample_rate:   48000,
        channels:      2,
        buffer_frames: 1024,
        backend:       audio::AudioBackend.Auto,
    });
    assert(auto_ok);
    assert(auto_sink.is_open);
    if !os_avail {
        assert(auto_sink.backend() == audio::AudioBackend.Null);
    }
    auto_sink.pause();
    assert(auto_sink.is_paused());
    assert(auto_sink.write_f32(silence[0..128]) == 64);
    auto_sink.resume();
    assert(!auto_sink.is_paused());
    auto_sink.close();
    assert(!auto_sink.is_open);
}

fn main() {
    test_ring_buffer_init_and_pow2();
    test_ring_buffer_wraparound_overflow_underrun();
    test_audio_sink_null_backend_and_ufcs();
    test_os_native_and_auto_fallback();
    print("audio sink tests ok\n");
}
