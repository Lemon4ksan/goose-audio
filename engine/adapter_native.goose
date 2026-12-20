// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// Native sink/capture interpreter adapter for `audio_engine`.
// Applies `AudioEffect` records onto caller-owned `audio::AudioSink` and
// `audio::AudioCapture` handles without modifying `audio.goose`.
namespace audio_engine;

import std;
import ring_buffer;
import audio;
import .ir;

// Result returned after applying a batch of effects against native handles.
struct NativeApplyResult {
    applied:        i64       = 0,
    did_open:       bool      = false,
    open_ok:        bool      = false,
    fallback_used:  bool      = false,
    resolved:       DeviceKey = DeviceKey { .. },
    capture_opened: bool      = false,
    capture_ok:     bool      = false,
}

fn backend_to_audio(kind: BackendKind) -> audio::AudioBackend {
    return match kind {
        Auto => audio::AudioBackend.Auto,
        OsNative => audio::AudioBackend.OsNative,
        Null => audio::AudioBackend.Null,
    };
}

// Interprets `fx` against caller-owned `sink` and `cap`, using `backend_pref`
// when executing `OpenNative`. Callers feed `did_open` results back to `step`
// as `AudioInput.NativeOpenResult`.
fn native_apply_effects(
    sink:         audio::AudioSink&,
    cap:          audio::AudioCapture&,
    backend_pref: BackendKind,
    pcm_in:       const f32[:],
    fx:           const AudioEffect[:],
) -> NativeApplyResult {
    var res = NativeApplyResult { .. };
    for item in fx {
        match item {
            OpenNative req => {
                var cfg = audio::AudioOutputConfig {
                    sample_rate:   req.rate,
                    channels:      req.channels,
                    buffer_frames: req.cap_frames,
                    backend:       backend_to_audio(backend_pref),
                    ..
                };
                if req.dev.id_len > 0 {
                    let _ = cfg.set_device_id(req.dev.device_key_slice());
                }
                let ok = sink.open(cfg);
                res.did_open = true;
                res.open_ok = ok;
                if ok {
                    res.fallback_used = sink.used_fallback();
                    let rid, rid_ok = device_key_from_slice(
                        sink.resolved_device_id_str(),
                        DeviceFlow.Render,
                        req.dev.gen,
                    );
                    if rid_ok {
                        res.resolved = rid;
                    }
                }
                res.applied += 1;
            },
            CloseNative => {
                sink.close();
                res.applied += 1;
            },
            EmitPcm p => {
                let ch_i64:     i64 = p.channels;
                let base:       i64 = p.offset;
                let frames_i64: i64 = p.frames;
                let rem = pcm_in.len - base;
                if ch_i64 >= 1 && base >= 0 && frames_i64 > 0 && rem >= 0 && frames_i64 <= rem / ch_i64 {
                    let end = base + frames_i64 * ch_i64;
                    let _ = sink.write_f32(pcm_in[base..end]);
                }
                res.applied += 1;
            },
            CaptureApproved c => {
                res.capture_opened = true;
                res.capture_ok = match c.mode {
                    None => false,
                    Endpoint => cap.open_endpoint(c.dev.device_key_slice(), audio::AUDIO_DEFAULT_BUFFER_FRAMES),
                    ProcessLoopback => cap.open_process_loopback(c.target_pid, audio::AUDIO_DEFAULT_BUFFER_FRAMES),
                };
                res.applied += 1;
            },
            StreamEnded => {
                let _ = sink.drain_pending(100);
                res.applied += 1;
            },
            _ => {
                res.applied += 1;
            },
        }
    }
    return res;
}
