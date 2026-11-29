/* SPDX-License-Identifier: Apache-2.0 */
/*
 * nam-machine post-chain 3-band EQ. The maths follows the RBJ biquads and
 * static-memory approach used by VOX and VIBE DJ. Everything is allocation-free.
 *
 * The published coefficient snapshot is protected by a seqlock. Control flow
 * bumps an even counter to odd, writes, then bumps it to even again. The audio
 * thread retries until it copies a snapshot between two equal even values.
 */
#include "eq.h"
#include "vibe_dsp.h"

static float eq_sr = 48000.0f;
static int eq_gen;                       /* seqlock: even = stable */
static nam_eq_coeff eq_cur;

/* Audio-only state. Control flow never touches these. */
static float eq_z[3][2];

/* RBJ cookbook, using vibe_dsp's phase-in-turns sine: sin(w + .25) = cos(w).
 * A = 10^(dB/40) as in VOX / VIBE DJ, so the shelf/peak gain is right. */
static void bq_set(eq_bq *c, int type, float hz, float q, float db, float sr)
{
  float w = hz / sr, cw = vd_sin(w + 0.25f), sw = vd_sin(w);
  float A = vd_exp2(db * 0.0830482f), al = sw / (2.0f * q);
  float sq = 2.0f * vd_sqrt(A) * al;
  float b0, b1, b2, a0, a1, a2;
  if (type == 1) { /* low shelf */
    b0 = A * ((A + 1) - (A - 1) * cw + sq);
    b1 = 2 * A * ((A - 1) - (A + 1) * cw);
    b2 = A * ((A + 1) - (A - 1) * cw - sq);
    a0 = (A + 1) + (A - 1) * cw + sq;
    a1 = -2 * ((A - 1) + (A + 1) * cw);
    a2 = (A + 1) + (A - 1) * cw - sq;
  } else if (type == 2) { /* bell */
    b0 = 1 + al * A; b1 = -2 * cw; b2 = 1 - al * A;
    a0 = 1 + al / A; a1 = -2 * cw; a2 = 1 - al / A;
  } else { /* high shelf */
    b0 = A * ((A + 1) + (A - 1) * cw + sq);
    b1 = -2 * A * ((A - 1) + (A + 1) * cw);
    b2 = A * ((A + 1) - (A - 1) * cw - sq);
    a0 = (A + 1) - (A - 1) * cw + sq;
    a1 = 2 * ((A - 1) - (A + 1) * cw);
    a2 = (A + 1) - (A - 1) * cw - sq;
  }
  c->b0 = b0 / a0; c->b1 = b1 / a0; c->b2 = b2 / a0;
  c->a1 = a1 / a0; c->a2 = a2 / a0;
}

void nam_eq_init(float sample_rate)
{
  eq_sr = sample_rate > 1000.0f ? sample_rate : 48000.0f;
  nam_eq_reset();
  eq_gen = 0;
}

void nam_eq_reset(void)
{
  int k;
  for (k = 0; k < 3; k++) eq_z[k][0] = eq_z[k][1] = 0.0f;
}

void nam_eq_prepare(const nam_eq_params *p)
{
  nam_eq_coeff *c = &eq_cur;
  static const float EQ_HZ[3] = { 150.0f, 1000.0f, 6000.0f };
  static const float EQ_Q[3]  = { 0.7071f, 0.7f, 0.7071f };
  int k;

  if (!p) return;
  __atomic_fetch_add(&eq_gen, 1, __ATOMIC_RELEASE);   /* odd: writing */

  c->on = p->on ? 1 : 0;
  c->eq_on = c->on && (p->bass != 0 || p->mid != 0 || p->treble != 0);
  if (c->eq_on) {
    float db[3] = { (float)p->bass * 0.1f, (float)p->mid * 0.1f, (float)p->treble * 0.1f };
    for (k = 0; k < 3; k++) bq_set(&c->eq[k], k == 1 ? 2 : (k == 0 ? 1 : 3),
                                   EQ_HZ[k], EQ_Q[k], db[k], eq_sr);
  }

  __atomic_fetch_add(&eq_gen, 1, __ATOMIC_RELEASE);   /* even: stable */
}

void nam_eq_copy(nam_eq_coeff *dst)
{
  int g1, g2;
  if (!dst) return;
  for (;;) {
    g1 = __atomic_load_n(&eq_gen, __ATOMIC_ACQUIRE);
    if (g1 & 1) continue;
    *dst = eq_cur;
    g2 = __atomic_load_n(&eq_gen, __ATOMIC_ACQUIRE);
    if (g1 == g2) return;
  }
}

static inline float bq_tick(const eq_bq *c, float *z, float x)
{
  float y = c->b0 * x + z[0];
  z[0] = c->b1 * x - c->a1 * y + z[1];
  z[1] = c->b2 * x - c->a2 * y;
  return y;
}

void nam_eq_process(float *buf, int n, const nam_eq_coeff *c)
{
  int i, k;
  if (!buf || !c || n <= 0) return;

  for (i = 0; i < n; i++) {
    float x = buf[i];
    if (c->eq_on) {
      for (k = 0; k < 3; k++) x = bq_tick(&c->eq[k], eq_z[k], x);
    } else {
      for (k = 0; k < 3; k++) eq_z[k][0] = eq_z[k][1] = 0.0f;
    }
    buf[i] = x;
  }
}

float nam_eq_response(float hz)
{
  nam_eq_coeff c;
  float db = 0.0f, w, c1, s1, c2, s2;
  int k;
  nam_eq_copy(&c);
  if (!c.eq_on || hz <= 0.0f) return 0.0f;
  w = hz / eq_sr;
  c1 = vd_sin(w + 0.25f); s1 = vd_sin(w);
  c2 = vd_sin(2.0f * w + 0.25f); s2 = vd_sin(2.0f * w);
  for (k = 0; k < 3; k++) {
    const eq_bq *b = &c.eq[k];
    float nr = b->b0 + b->b1 * c1 + b->b2 * c2;
    float ni = -(b->b1 * s1 + b->b2 * s2);
    float dr = 1.0f + b->a1 * c1 + b->a2 * c2;
    float di = -(b->a1 * s1 + b->a2 * s2);
    db += 3.0103f * vd_log2((nr * nr + ni * ni + 1e-20f) /
                             (dr * dr + di * di + 1e-20f));
  }
  return db;
}
