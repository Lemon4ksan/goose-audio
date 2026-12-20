# goose-audio

[![Goose Language](https://img.shields.io/badge/lang-goose-blue.svg?style=flat-square)](https://github.com/aardappel/goose)
[![License](https://img.shields.io/badge/license-Apache%202.0-lightgrey.svg?style=flat-square)](LICENSE)
[![CI](https://img.shields.io/github/actions/workflow/status/Lemon4ksan/goose-audio/ci.yml?branch=main&style=flat-square)](https://github.com/Lemon4ksan/goose-audio/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/Lemon4ksan/goose-audio?style=flat-square)](https://github.com/Lemon4ksan/goose-audio/releases)

Zero-allocation OS audio output, endpoint/process capture, lock-free SPSC ring
buffers, and multi-source software mixer bus (`namespace audio;`) for the
[Goose programming language](https://github.com/aardappel/goose) (`v2026.5+`;
Linux x64, macOS arm64, Windows x64), backed by thin C11 dynamic OS bridges
with zero link-time audio SDK dependencies.

## Features

- **`AudioSink` (`AudioBackend.OsNative` / `Null` / `Auto`)**:
  - **Windows**: dynamically loads `ole32.dll`, `mmdevapi.dll`, `avrt.dll`, and
    `winmm.dll` for WASAPI shared-mode output (with WinMM fallback).
  - **Linux**: dynamically loads `libpulse-simple.so.0` and `libasound.so.2` for
    PulseAudio / ALSA output.
  - **macOS**: dynamically loads `AudioToolbox.framework` (`AudioQueueNewOutput`).
  - **Headless / Test**: `AudioBackend.Null` backed by a pure-Goose SPSC ring
    buffer in [`ring_buffer.goose`](ring_buffer.goose).
- **`AudioCapture` ([`shim/capture_bridge.c`](shim/capture_bridge.c))**:
  - `audio_enum_devices` endpoint enumeration (`Render`, `Capture`, `All`).
  - `CaptureMode.Endpoint` capture (`48000 Hz`, stereo, interleaved `f32`) with
    render-endpoint feedback guard (`CaptureStatus.FeedbackBlocked`).
  - `CaptureMode.ProcessLoopback` on Windows 10 build 20348+ / Windows 11.
- **`MixerBus` ([`mixer_bus.goose`](mixer_bus.goose))**:
  - Concurrent multi-slot SPSC rings with click-free linear gain ramping,
    `playbackRate` control, 4-point Catmull-Rom cubic Hermite stereo resampling,
    and per-slot played-frame / EOS tracking.

## Quick start

```goose
import std;
import audio from "github.com/Lemon4ksan/goose-audio@v0.1.0";

fn main() {
    var sink, ok = audio::audio_open(audio::AudioOutputConfig {
        backend: audio::AudioBackend.Auto,
        ..
    });
    guard ok else { return; }
    defer sink.close();

    let silence: f32[256] = [0.0; 256];
    let _ = sink.write_f32(silence[..]);
}
```

## Architecture

See [`docs/architecture.md`](docs/architecture.md) for the additive
`audio_engine` vertical slice (`engine/`), internal glossary, and invariants.

## Verification

```bash
just license-check
just fmt-check
just check
just test
just lint
```

## License

`goose-audio` uses the Apache License, Version 2.0. See [LICENSE](LICENSE) for
details.

Copyright (c) 2026 Lemon4ksan (Komolov Arsenii).
