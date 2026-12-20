# Agent guide: goose-audio

Operational reference for editing `goose-audio`. Keep public APIs stable unless
the user explicitly approves a breaking change.

## Layout

- `audio.goose`, `ring_buffer.goose`, `mixer_bus.goose`: existing public API
  (`namespace audio;`). `audio.build` compiles only `shim/audio_bridge.c` and
  `shim/capture_bridge.c` with zero link-time OS audio SDK deps. Do not rename
  `AudioSink`, `AudioCapture`, `MixerBus`, `AudioRingBuffer`, or remove
  `g_null_slots` without user approval.
- `engine/` (`namespace audio_engine;`): additive pure vertical slice (`ir.goose`,
  `step.goose`, `adapter_null.goose`, `adapter_native.goose`,
  `adapter_mixer.goose`, `sim.goose`). 0 mutable globals, 0 heap allocs, 0 OS
  calls in `step`. See `docs/architecture.md` and `docs/internals.md`.
- `tests/`: 4 LIT suites (`audio_capture_test.goose`,
  `audio_engine_sim_test.goose`, `audio_mixer_test.goose`,
  `audio_sink_test.goose`). `.litconfig` excludes `vendor/, tools/, scratch/,
  examples/, .gemini/, shim/`.
- `tools/`: `licensing.py` (SPDX Apache-2.0 check on tracked files; line 2 must
  be `Copyright (c) 2026 Lemon4ksan`), `logbook.py` (generates/checks
  `docs/internals.md`), `gcc_noavx.cmd`.

## Verification commands

```sh
goose format --check .
python tools/licensing.py --check
ruff check tools/
python tools/logbook.py --check
goose-lit check .
goose-lit sloc . --smells --bce --check-smells
```

Regenerate `docs/internals.md` after changing tags or header diagrams:

```sh
python tools/logbook.py
```

Compile checks and test runs:
- Windows C11 shims: `gcc -std=c11 -Wall -Wextra -Werror -mstackrealign -c shim/<file>.c`
- Remote offload via `laptop-run`: check `laptop-run --status` first. Pass
  `--env CLUTCH_OPT=O0` and `-j 2` (or `-j 4` max when laptop RAM is clear and
  no stray `goose.exe` is running); do not leave untracked `--bg` jobs running.
- Run `python tools/licensing.py --check` after `git add` because it reads
  `git ls-files`.
- Run `ruff check tools/` locally after editing `tools/*.py` (CI enforces ruff).

## Logbook contract (`tools/logbook.py`)

- Diagrams: only lines 1-80 of `.goose`/`.c`/`.h` files; use
  `// === <title> ===` with a comment body or `// ===` with at least 2 box/flow
  lines (`+--`, `|`, `->`, etc.). Bare divider bars are ignored.
- Tags (single-line `//` plus contiguous `//` continuations):
  - `// Defense(<class>): <reason>. Cost: <cost if removed>.`
  - `// Invariant(<ref>): <reason>. Cost: <cost if removed>.`
  - `// Quirk(<peer/OS>): <reason>. Cost: <cost if removed>.`
- Reason text and `Cost:` clause must each be at least 15 chars. Zero AI
  buzzwords, zero `TODO`/`FIXME`/`HACK`/`XXX`, zero "does not panic", zero
  line-by-line `if/else` narration.

## Known traps and latent bugs (do not fix silently)

- `audio` is a blessed Goose package (`goose/src/blessed.txt` maps `audio`
  to `aardappel/goose_gfx`). Standalone `goose check` on a file in `engine/`
  that writes `import audio;` resolves to the wrong package unless it also
  imports a local sibling (e.g. `engine/adapter_native.goose` imports
  `ring_buffer` so `goose-lit check .` resolves via `audio.goose`).
- Misleading `_rel` atomic load suffix: `shim/capture_bridge.c:128`
  (`k_cap_load_u64_rel`) and `shim/audio_bridge.c:121` (`k_load_u64_rel`) use
  `ReadNoFence64` on MSVC x64/ARM64 and `__ATOMIC_RELAXED` on GCC/Clang, not
  release ordering. Current call sites read only their own cursor
  (`capture_bridge.c:344,382,2102`; `audio_bridge.c:725,2665`) and pair peer
  reads with `*_load_u64_acq`.
- Mutable globals: `audio.goose:119-121` (`g_null_slots`, `g_null_samples`,
  `g_null_active_cnt`) plus 10 C `static` globals in `shim/*.c`. Do not share
  mutable global state across combined in-process tests.
- ProcessLoopback coverage: `tests/audio_capture_test.goose` prints
  `process_loopback=exercised` or `process_loopback=unavailable status=<status>`
  and asserts `// CHECK: process_loopback=` so headless CI stays green without
  silently hiding unavailable loopback.
- CI toolchain pin drift: `.github/actions/setup-goose` pins `v2026.5`;
  local/laptop may run newer `v2026.6` builds. `goose-lit sloc` reports 2
  `u64_loop` smells in `engine/sim.goose` (SplitMix64/FNV-1a loops; exit 0).
- `tools/gcc_noavx.cmd`: uses `enabledelayedexpansion` over `%*` and omits
  `-mno-avx` on the `clutch.exe` / `clang.exe` branches.

## Rules

- Do not delete existing tests until consolidated replacements pass in CI.
- Do not silence `SKIP` / unsupported branches; emit an explicit status line.
- Do not modify unrelated files or silently fix out-of-scope latent bugs;
  document observed hazards in comments or report them instead.
- Do not push directly to `main`; use feature branches and check PR reviews.
