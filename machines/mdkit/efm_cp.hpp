#pragma once
// EFM-CP: the sound, a module any engine can hold (docs/VOICES.md).
#include <opxy/hardware/AudioFormat.hpp>
#include "md_dsp.hpp"
#include "md_efm.hpp"

// An FM clap in the manner of the Machinedrum's EFM-CP, written from scratch in
// fixed point and fitted to it (reference/fit_efm_cp.py). The controls:
//   PTCH  DEC   CLPS  CDEC
//   MOD   MFRQ  MDEC  HPF
// EFM-SD's fed-back FM tone (md_efm.hpp), 122 Hz to 5.4 kHz, under a train of
// claps and then a tail. CLPS sets how many claps, CLPS / 8 rounded (none at
// 0: the first is silent); CDEC their spacing, 1 ms at 0 to 41 ms at 127, each one
// struck at full level and falling 18 dB before the next. The tail then starts
// at full level and falls at DEC's rate, as EFM-BD's body does. HPF is
// EFM-SD's high-pass. The tone starts at a zero crossing, falling: the first
// sample is 0.09 of the peak, as the Machinedrum's.
namespace md_mdkit {} namespace md = md_mdkit; namespace md_mdkit {
namespace efm_cp {
namespace {
using md::multiply;

enum { PTCH, DEC, CLPS, CDEC, MOD, MFRQ, MDEC, HPF };

// Pitch: 121.9 Hz * 2^(5.46 PTCH), in Q16 octaves from middle C.
const i32 base_low = -72208, base_span = 357574;
// CDEC: the claps' spacing, 1 ms .. 41 ms, as Q16 log2 samples.
const i32 spacings[9] = {358004, 402442, 448346, 491411, 536423, 579418, 624197, 668564, 709116};
// A clap's -60 dB time: 3.3 spacings (18 dB per clap), in Q16 octaves over the spacing.
const i32 clap_time = 113834;
// The level: the Machinedrum's, 2 dB up as the TRX machines are.
const i32 body_level = 0x183126e9;

// 2^(log2 / 65536) samples, for spacings under 2^14.
inline u32 samples(i32 log2) {
    const u32 l = static_cast<u32>(md::positive(log2));
    return static_cast<u32>(exp2_table[(l >> 8) & 255u]) >> (30 - (l >> 16));
}

}
struct Block {
    i32 decay_step, clap_step, deviation, hpf, fb;
    efm::Flat flat;
    u32 spacing;
    void plan(const i32* p, u32 middle) {
        decay_step = md::decay(md::table9(efm::dec_times, p[DEC]));
        const i32 space = md::table9(spacings, p[CDEC]);
        spacing = samples(space);
        clap_step = md::decay(space + clap_time);
        deviation = efm::sixteenths(p[MOD]);
        flat.prepare(md::transpose(middle, md::span(p[PTCH], base_low, base_low + base_span)), efm::ratio(p[MFRQ]),
                     md::decay(md::table9(efm::mdec_times, p[MDEC])));
        hpf = md::table9(efm::hpf_coefficients, p[HPF]);
        fb = efm::feedback(md::one);
    }
};

struct State {
    efm::Pair fm;
    i32 clap;       // the current clap's envelope, Q31
    i32 level;      // the tail's envelope, Q31
    i32 depth;      // MDEC's envelope, Q31
    i32 low;        // HPF's state
    u32 count;      // samples into the current clap
    u32 claps;      // claps still to come, the current one included
    u32 fresh;      // a note has started and render has not yet run
    u32 stale;        // the block's figures want working out, whatever the controls read
    u32 seen_pitch;
    i32 seen[8];      // the controls they were worked out from
    Block block;
};

// Whether a sound is still to come however quiet it is now: a clap.
inline bool waiting(const State& voice) { return voice.claps != 0; }
// The tail, once the claps are done: the level and HPF over the tone, out of line and on
// locals. Its peak and the filter's lag are together under the output's ceiling.
__attribute__((noinline)) inline void run_tail(State& voice, i32 fall, i32 hpf, opxy::Output y) {
    i32 level = voice.level, low = voice.low;
    for (unsigned i = 0; i != opxy::block_frames; ++i) {
        const i32 x = -multiply(y[i], multiply(level, body_level));
        level = multiply(level, fall);
        low += multiply(x - low, hpf);
        y[i] = x - low;
    }
    voice.level = level;
    voice.low = low;
}

inline void trigger(State& voice, Common&) {
    voice.fresh = 1;
}
inline void reset(State& voice, Common& shared, u32) {
    voice.fm.reset();
    voice.clap = voice.level = voice.depth = voice.low = 0;
    voice.count = voice.claps = 0;
    voice.stale = 1;
    trigger(voice, shared);
    voice.fresh = 0;
}

inline void render(State& voice, Common&, opxy::Output output, const i32* parameters, opxy::Pitch pitch) {
    // Only when a control or the key has moved.
    u32 moved = voice.stale | (pitch[0] ^ voice.seen_pitch);
    for (unsigned c = 0; c < 8; ++c) moved |= static_cast<u32>(parameters[c] ^ voice.seen[c]);
    if (moved) {
        voice.stale = 0;
        voice.seen_pitch = pitch[0];
        for (unsigned c = 0; c < 8; ++c) voice.seen[c] = parameters[c];
        voice.block.plan(parameters, pitch[0]);
    }
    const Block& b = voice.block;
    if (voice.fresh) {
        const u32 claps = (static_cast<u32>(md::positive(parameters[CLPS])) + 0x4000000u) >> 27;   // CLPS / 8, rounded
        voice.fm.reset(efm::from_zero);
        voice.fm.modulator = efm::fed_start;
        voice.claps = claps ? claps : 1;
        voice.clap = claps ? md::one : 0;
        voice.level = md::one;
        voice.depth = md::one;
        voice.count = 0;
        voice.low = 0;
        voice.fresh = 0;
    }
    efm::Ramp swing = b.flat.deviation(b.deviation, voice.depth);
    if (!voice.claps) {
        efm::run_modulator(voice.fm, b.flat.modulator, b.fb, output);
        efm::run_carrier(voice.fm, b.flat.carrier, swing, output);
        run_tail(voice, b.decay_step, b.hpf, output);
        return;
    }
    for (unsigned i = 0; i != opxy::block_frames; ++i) {
        const i32 s = voice.fm.run(b.flat.carrier, static_cast<i32>(swing.step()), b.flat.modulator, b.fb);
        i32 envelope;
        if (voice.claps) {
            envelope = voice.clap;
            voice.clap = multiply(voice.clap, b.clap_step);
            if (++voice.count >= b.spacing) {
                voice.count = 0;
                // CLPS 0's silent first clap over, the tone starts from its zero crossing here.
                if (!voice.clap) voice.fm.carrier = efm::from_zero;
                voice.clap = md::one;
                --voice.claps;
            }
        } else {
            envelope = voice.level;
            voice.level = multiply(voice.level, b.decay_step);
        }
        const i32 x = -multiply(s, multiply(envelope, body_level));
        voice.low += multiply(x - voice.low, b.hpf);
        output[i] = md::finish(x - voice.low);
    }
}
}
}
