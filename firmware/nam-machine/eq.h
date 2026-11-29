/* SPDX-License-Identifier: Apache-2.0 */
/*
 * nam-machine post-chain 3-band EQ. No heap, no libc, no host calls.
 *
 * Control flow builds a coefficient snapshot with nam_eq_prepare(). A seqlock
 * lets the audio thread copy that snapshot without tearing, while all filter
 * state stays audio-only. The snapshot contains every derived value, so
 * VIBE_PARALLEL_AUDIO never recomputes coefficients or reads shared params.
 */
#ifndef NAM_EQ_H
#define NAM_EQ_H

#include "vibe.h"

/* Fixed-point integers: band gains are in tenths of a dB, on is 0 or 1. */
typedef struct {
  int bass, mid, treble;
  int on;
} nam_eq_params;

typedef struct { float b0, b1, b2, a1, a2; } eq_bq;

typedef struct {
  int on;
  int eq_on;
  eq_bq eq[3];
} nam_eq_coeff;

/* Control flow, once at startup. */
void nam_eq_init(float sample_rate);
/* Control flow: publish a new coefficient snapshot. */
void nam_eq_prepare(const nam_eq_params *p);
/* Either flow: take a consistent copy of the published snapshot. */
void nam_eq_copy(nam_eq_coeff *dst);
/* Audio flow only: in-place mono processing of n samples. */
void nam_eq_process(float *buf, int n, const nam_eq_coeff *c);
/* Control flow: combined EQ response in dB at hz, for the display curve. */
float nam_eq_response(float hz);
/* Control flow: clear filter memory (e.g. after a preset load). */
void nam_eq_reset(void);

#endif
