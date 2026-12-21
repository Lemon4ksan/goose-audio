# goose-audio

<p>
  <a href="https://github.com/Lemon4ksan/goose-audio/actions/workflows/ci.yml"><img src="https://img.shields.io/github/actions/workflow/status/Lemon4ksan/goose-audio/ci.yml?branch=main&style=flat-square" alt="CI"></a>
  <a href="https://github.com/Lemon4ksan/goose-audio/releases"><img src="https://img.shields.io/github/v/release/Lemon4ksan/goose-audio?style=flat-square" alt="Release"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache%202.0-lightgrey.svg?style=flat-square" alt="License"></a>
  <a href="https://github.com/aardappel/goose"><img src="https://img.shields.io/badge/goose-v2026.5+-1f2328.svg?style=flat-square" alt="Goose"></a>
</p>

Zero-allocation OS audio output, endpoint/process capture, lock-free SPSC ring buffers, and multi-source software mixer bus (`namespace audio;`) for [Goose](https://github.com/aardappel/goose), with zero link-time audio SDK dependencies.

<p>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset=".github/assets/pipeline-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset=".github/assets/pipeline-light.svg">
    <img alt="goose-audio signal pipeline" src=".github/assets/pipeline-light.svg" width="720">
  </picture>
</p>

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

## Backends and features

| Platform | Runtime libraries | Capabilities |
| :--- | :--- | :--- |
| Windows | `ole32.dll`, `mmdevapi.dll`, `avrt.dll`, `winmm.dll` | WASAPI shared output (WinMM fallback), endpoint & process loopback capture (Win10 20348+/11). |
| Linux | `libpulse-simple.so.0`, `libasound.so.2` | PulseAudio and ALSA output, device enumeration. |
| macOS | `AudioToolbox.framework` | `AudioQueueNewOutput` output. |
| Headless | pure Goose (`ring_buffer.goose`) | `AudioBackend.Null` backed by lock-free SPSC ring. |

`MixerBus` (`mixer_bus.goose`) combines multi-slot SPSC rings with click-free gain ramping, `playbackRate` control, 4-point Catmull-Rom stereo resampling, and EOS tracking. `AudioCapture` (`shim/capture_bridge.c`) provides `48000 Hz` stereo `f32` capture with feedback blocking.

## Verification

```bash
just license-check
just fmt-check
just check
just test
just lint
```

See [`docs/architecture.md`](docs/architecture.md).

## License

Apache License 2.0. See [LICENSE](LICENSE).

Copyright (c) 2026 Lemon4ksan (Komolov Arsenii).
