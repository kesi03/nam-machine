/* SPDX-License-Identifier: Apache-2.0 */
/*
 * nam-chain post-chain effects: gate, compressor, 3-band EQ, modulation,
 * delay and reverb. No heap, no libc, no host calls.
 *
 * Control flow builds a coefficient snapshot with nam_fx_prepare(). A seqlock
 * lets the audio thread copy that snapshot without tearing, while all filter
 * state stays audio-only. The snapshot contains every derived value, so
 * VIBE_PARALLEL_AUDIO never recomputes coefficients or reads shared params.
 */
#ifndef NAM_FX_H
#define NAM_FX_H

#include "vibe.h"

/* Values are fixed-point integers: EQ/gate in tenths of a dB, mod_type as an
 * enum, everything else in thousandths (except delay_ms, in milliseconds). */
typedef struct {
  int bass, mid, treble;
  int gate;
  int comp;
  int delay_mix, delay_ms, delay_fb;
  int mod_type, mod_rate, mod_depth, mod_mix;
  int reverb_mix, reverb_room;
  int on;
} nam_fx_params;

typedef struct { float b0, b1, b2, a1, a2; } fx_bq;

typedef struct {
  int on;
  int gate_on, comp_on, eq_on, mod_on, delay_on, reverb_on;
  float gate_thr, gate_close, gate_att, gate_rel, gate_hold, gate_gain_att, gate_gain_rel;
  float comp_thr, comp_ratio, comp_knee, comp_att, comp_rel, comp_makeup;
  fx_bq eq[3];
  int mod_type;
  float mod_inc, mod_base, mod_depth, mod_mix, mod_fb;
  int delay_len;
  float delay_fb, delay_mix;
  float rev_fb[4], rev_damp, rev_mix;
} nam_fx_coeff;

/* Control flow, once at startup. */
void nam_fx_init(float sample_rate);
/* Control flow: publish a new coefficient snapshot. */
void nam_fx_prepare(const nam_fx_params *p);
/* Either flow: take a consistent copy of the published snapshot. */
void nam_fx_copy(nam_fx_coeff *dst);
/* Audio flow only: in-place mono processing of n samples. */
void nam_fx_process(float *buf, int n, const nam_fx_coeff *c);
/* Control flow: combined EQ response in dB at hz, for the display curve. */
float nam_fx_response(float hz);
/* Control flow: clear delay/reverb/filter memory (e.g. after a preset load). */
void nam_fx_reset(void);

#endif
