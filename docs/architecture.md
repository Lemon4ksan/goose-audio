# Architecture

`goose-audio` provides two side-by-side layers:

- Existing public API (`namespace audio;` in `audio.goose`, `ring_buffer.goose`,
  `mixer_bus.goose`, `shim/audio_bridge.c`, `shim/capture_bridge.c`). Public
  types and signatures (`AudioSink`, `AudioCapture`, `MixerBus`,
  `AudioRingBuffer`, and `g_null_slots`) are unchanged.
- Pure state-machine slice (`namespace audio_engine;` in `engine/`). All state
  lives in caller-owned structs passed by reference, with zero mutable globals,
  zero heap allocations, and zero OS calls inside `step`.

## Modules

- `engine/ir.goose`: flat tagged unions (`AudioInput`, `AudioEffect`),
  `DeviceKey`, and offset-based `FrameWindow`.
- `engine/step.goose`: pure transition kernel `step(st, input, pcm_in, out_fx)`
  over `AudioEngineState`, reusing `audio::AudioRingState` and
  `audio::ring_calc_pow2_frames`.
- `engine/adapter_null.goose`: caller-owned `NullArena` ring adapter backed by
  an external `f32[:]` slice; sanitizes `NaN` and `+/-Inf` to `0.0`.
- `engine/adapter_native.goose`: effect interpreter driving caller-owned
  `audio::AudioSink` and `audio::AudioCapture`.
- `engine/adapter_mixer.goose`: pump bridge from `audio::MixerBus` through
  `step` using a caller-owned scratch slice.
- `engine/sim.goose`: seeded SplitMix64 fault simulator driving virtual-clock
  jitter and backward jumps, pull/write bursts, valid and invalid sample-rate
  switches, device loss/restore flaps, stale-epoch replays, non-finite PCM,
  feedback-loop capture attempts, and `Auto` fallback checks.

## Glossary

Standard platform and signal terms stay unchanged: `WASAPI`, `WinMM`,
`CoreAudio`/`AudioQueue`, `PulseAudio`, `PipeWire`, `ALSA`, `PCM`, `SPSC`, and
`Catmull-Rom`. Internal terms used in `engine/`:

- **Ledger** (`AudioEngineState`): caller-owned playback, clock, ring-cursor
  mirror, and fault state.
- **Frame Window** (`FrameWindow`): offset-based view into caller-owned
  interleaved `f32[:]` PCM memory without copying samples.
- **Loss Epoch** (`loss_epoch`): monotonic counter invalidating stale device
  handles and delayed disconnect events.
- **Step Dispatch** (`step`): pure transition writing bounded `AudioEffect`
  records into caller storage.
- **Drift Harness** (`engine/sim.goose`): seeded virtual-clock, rate-switch, and
  device-loss fault driver checking per-step invariants and a rolling trace
  hash.
- **Null Backing** (`NullArena`): caller-owned ring adapter backed by an
  external `f32[:]` slice with zero global pools.

## Key invariants

- Ring cursor mirror satisfies `read_cursor <= write_cursor` and
  `write_cursor - read_cursor <= capacity_frames` after every step.
- `clock_ns` and `loss_epoch` are monotonic; backward clock jumps are clamped
  and `DeviceLost`/`DeviceRestored` events with `gen != 0 && gen < loss_epoch`
  are ignored.
- `Auto` native-open failure and recovery exhaustion always emit
  `AudioEffect.FallbackSelected` before entering `Active` on `Null`.
- `OsNative` open failure transitions to `Faulted` with `Unsupported` rather
  than falling back silently.
- `CaptureOpen` in `Endpoint` mode rejects any ID matching an active render
  `DeviceKey` with `FeedbackBlocked`.
- Existing `audio` public APIs are not renamed. Deprecating `g_null_slots` or
  replacing `AudioSink` requires separate approval.

## Observed hazards in existing C shims

- `shim/capture_bridge.c` (`k_cap_load_u64_rel`) and `shim/audio_bridge.c`
  (`k_load_u64_rel`) use `ReadNoFence64` on MSVC x64/ARM64 and
  `__ATOMIC_RELAXED` on GCC/Clang despite the `_rel` suffix. Current call sites
  read only the calling thread's own cursor and pair peer cursor reads with
  `*_load_u64_acq`. Changing those helper names or memory orderings is tracked
  separately from the additive `engine/` slice.
