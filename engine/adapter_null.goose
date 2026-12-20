// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Lemon4ksan

// Caller-owned Null ring adapter for `audio_engine`.
// Replaces `audio.goose`'s global `g_null_slots` / `g_null_samples` pool with a
// caller-supplied `f32[:]` backing slice and zero mutable globals.
namespace audio_engine;

import std;
import ring_buffer;
import .ir;

const NULL_SANITIZE_CHUNK: i64 = 256;

// Caller-owned ring metadata and counters backed by an external `f32[:]` slice.
struct NullArena {
    ring:               audio::AudioRingState = audio::AudioRingState { .. },
    played_frames:      u64                   = 0,
    zero_filled_frames: u64                   = 0,
    sanitized_samples:  u64                   = 0,
    overflow_frames:    u64                   = 0,
    underrun_frames:    u64                   = 0,
    ended:              bool                  = false,
    initialized:        bool                  = false,
}

// Initializes `arena` over caller-provided `backing` storage for `cap_frames * channels` samples.
fn null_arena_init(
    arena:      NullArena&,
    backing:    f32[:],
    cap_frames: u32,
    channels:   u8,
) -> bool {
    guard channels >= ENGINE_MIN_CHANNELS && channels <= ENGINE_MAX_CHANNELS else {
        return false;
    }
    let pow_cap, pow_ok = audio::ring_calc_pow2_frames(cap_frames);
    guard pow_ok else { return false; }
    let need = (pow_cap as! i64) * channels;
    guard need > 0 && backing.len >= need else { return false; }

    fill(backing[0..need], 0.0);
    arena = NullArena {
        ring: audio::AudioRingState {
            capacity_frames: pow_cap,
            mask:            pow_cap - 1,
            channels:        channels,
            read_cursor:     0,
            write_cursor:    0,
            overflow_frames: 0,
            underrun_frames: 0,
            initialized:     true,
        },
        initialized: true,
        ..
    };
    return true;
}

fn null_push_sanitized(
    arena:   NullArena&,
    backing: f32[:],
    pcm_in:  const f32[:],
    offset:  u32,
    frames:  u32,
    ch:      u8,
) -> i64 {
    let ch_i64: i64 = ch;
    let ring_len = arena.ring.capacity_frames * ch_i64;
    guard arena.initialized && ch_i64 >= 1 && ring_len <= backing.len else { return 0; }
    let base:         i64 = offset;
    let total_frames: i64 = frames;
    let rem = pcm_in.len - base;
    guard base >= 0 && total_frames >= 0 && rem >= 0 && total_frames <= rem / ch_i64 else {
        return 0;
    }

    var chunk: f32[256] = [0.0; 256];
    let max_chunk_frames = NULL_SANITIZE_CHUNK / ch_i64;
    guard max_chunk_frames >= 1 else { return 0; }

    var done:         i64 = 0;
    var pushed_total: i64 = 0;
    while done < total_frames {
        let take_frames = min(total_frames - done, max_chunk_frames);
        let take_samples = take_frames * ch_i64;
        let src_off = base + done * ch_i64;
        // Defense(ieee754): replace NaN and +/-Inf with 0.0 in caller PCM chunks before ring push. Cost: non-finite samples propagate into hardware or mixer filters and poison output.
        for i in take_samples {
            let x = pcm_in[src_off + i];
            if (x - x) == 0.0 {
                chunk[i] = x;
            } else {
                chunk[i] = 0.0;
                arena.sanitized_samples += 1;
            }
        }
        let wrote = audio::ring_state_push_frames(
            arena.ring,
            backing[0..ring_len],
            chunk[0..take_samples],
        );
        pushed_total += wrote;
        done += take_frames;
        if wrote < take_frames {
            break;
        }
    }
    return pushed_total;
}

// Interprets `AudioEffect` records emitted by `step` against `arena` and `backing`.
// Returns `(effects_applied, last_status)`.
fn null_apply_effects(
    arena:   NullArena&,
    backing: f32[:],
    pcm_in:  const f32[:],
    fx:      const AudioEffect[:],
) -> i64, EngineStatus {
    var applied: i64 = 0;
    var status = EngineStatus.Ok;
    for item in fx {
        match item {
            EmitPcm p => {
                let _ = null_push_sanitized(arena, backing, pcm_in, p.offset, p.frames, p.channels);
                applied += 1;
            },
            ZeroFill z => {
                arena.zero_filled_frames += z.frames;
                applied += 1;
            },
            RecordOverflow o => {
                arena.overflow_frames += o.frames;
                applied += 1;
            },
            RecordUnderrun u => {
                arena.underrun_frames += u.frames;
                applied += 1;
            },
            StreamEnded e => {
                arena.played_frames = e.played_frames;
                arena.ended = true;
                applied += 1;
            },
            Fault f => {
                status = f.status;
                applied += 1;
            },
            _ => {
                applied += 1;
            },
        }
    }
    return applied, status;
}

// Pops interleaved frames from `arena` into `out_pcm`, crediting `played_frames`.
fn null_pull_frames(arena: NullArena&, backing: const f32[:], out_pcm: f32[:]) -> i64 {
    guard arena.initialized else { return 0; }
    let ring_len = (arena.ring.capacity_frames as! i64) * arena.ring.channels;
    guard ring_len > 0 && ring_len <= backing.len else { return 0; }
    let popped = audio::ring_state_pop_frames(arena.ring, backing[0..ring_len], out_pcm);
    if popped > 0 {
        arena.played_frames += popped as! u64;
    }
    return popped;
}
