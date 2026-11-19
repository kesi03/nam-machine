/* SPDX-License-Identifier: Apache-2.0 */
/*
 * nam-chain effects. The maths follows the RBJ biquads and static-memory
 * approach used by VOX and VIBE DJ; the reverb is a small freeverb-style
 * comb/allpass network like VOX's hall. Everything is allocation-free.
 *
 * The published coefficient snapshot is protected by a seqlock. Control flow
 * bumps an even counter to odd, writes, then bumps it to even again. The audio
 * thread retries until it copies a snapshot between two equal even values.
 */
#include "fx.h"
#include "vibe_dsp.h"

#define FX_MOD_BUFSZ  4096
#define FX_DELAY_BUFSZ 131072
#define FX_COMB_SZ    4096
#define FX_AP_SZ      512

static float fx_sr = 48000.0f;
static int fx_gen;                       /* seqlock: even = stable */
static nam_fx_coeff fx_cur;

/* Audio-only state. Control flow never touches these. */
static float eq_z[3][2];
static float gate_env, gate_gain, gate_hold_cnt;
static int gate_open;
static float comp_env;
static float mod_buf[FX_MOD_BUFSZ], lfo_phase, ph_z[4];
static int mod_w;
static float delay_buf[FX_DELAY_BUFSZ];
static int delay_w;
static float comb_buf[4][FX_COMB_SZ], comb_lp[4];
static int comb_i[4];
static float ap_buf[2][FX_AP_SZ];
static int ap_i[2];

static float clampf(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }
static float db2lin(float db) { return vd_exp2(db * 0.1660964f); }
static float tc(float ms, float sr) { return 1.0f - vd_exp2(-1.442695f / (ms * 0.001f * sr)); }

/* RBJ cookbook, using vibe_dsp's phase-in-turns sine: sin(w + .25) = cos(w).
 * A = 10^(dB/40) as in VOX / VIBE DJ, so the shelf/peak gain is right. */
static void bq_set(fx_bq *c, int type, float hz, float q, float db, float sr)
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
    b2 = A * ((A + 1) + (A - 1) * cw - sq);
    a0 = (A + 1) - (A - 1) * cw + sq;
    a1 = 2 * ((A - 1) - (A + 1) * cw);
    a2 = (A + 1) - (A - 1) * cw - sq;
  }
  c->b0 = b0 / a0; c->b1 = b1 / a0; c->b2 = b2 / a0;
  c->a1 = a1 / a0; c->a2 = a2 / a0;
}

void nam_fx_init(float sample_rate)
{
  fx_sr = sample_rate > 1000.0f ? sample_rate : 48000.0f;
  nam_fx_reset();
  fx_gen = 0;
}

void nam_fx_reset(void)
{
  int k, i;
  for (k = 0; k < 3; k++) { eq_z[k][0] = eq_z[k][1] = 0.0f; }
  gate_env = gate_gain = comp_env = 0.0f;
  gate_gain = 1.0f;
  gate_open = 0;
  gate_hold_cnt = 0;
  lfo_phase = 0.0f;
  mod_w = 0;
  delay_w = 0;
  for (i = 0; i < FX_MOD_BUFSZ; i++) mod_buf[i] = 0.0f;
  for (i = 0; i < FX_DELAY_BUFSZ; i++) delay_buf[i] = 0.0f;
  for (k = 0; k < 4; k++) {
    comb_lp[k] = 0.0f;
    comb_i[k] = 0;
    for (i = 0; i < FX_COMB_SZ; i++) comb_buf[k][i] = 0.0f;
  }
  for (k = 0; k < 2; k++) {
    ap_i[k] = 0;
    for (i = 0; i < FX_AP_SZ; i++) ap_buf[k][i] = 0.0f;
  }
  for (k = 0; k < 4; k++) ph_z[k] = 0.0f;
}

void nam_fx_prepare(const nam_fx_params *p)
{
  nam_fx_coeff *c = &fx_cur;
  static const float EQ_HZ[3] = { 150.0f, 1000.0f, 6000.0f };
  static const float EQ_Q[3]  = { 0.7071f, 0.7f, 0.7071f };
  int k, mt;
  float amt, mix;

  if (!p) return;
  __atomic_fetch_add(&fx_gen, 1, __ATOMIC_RELEASE);   /* odd: writing */

  c->on = p->on ? 1 : 0;
  if (!c->on) {
    c->gate_on = c->comp_on = c->eq_on = 0;
    c->mod_on = c->delay_on = c->reverb_on = 0;
    __atomic_fetch_add(&fx_gen, 1, __ATOMIC_RELEASE);
    return;
  }

  /* Gate: threshold in tenths of a dB; -80 dB means off. */
  {
    float db = (float)p->gate * 0.1f;
    c->gate_on = db > -79.9f;
    if (c->gate_on) {
      c->gate_thr = db2lin(db);
      c->gate_close = c->gate_thr * 0.6f;
      c->gate_att = tc(2.0f, fx_sr);
      c->gate_rel = tc(120.0f, fx_sr);
      c->gate_hold = (float)(int)(fx_sr * 0.08f);
      c->gate_gain_att = tc(1.0f, fx_sr);
      c->gate_gain_rel = tc(60.0f, fx_sr);
    }
  }

  /* Compressor: one knob sets both threshold and ratio, with fixed makeup. */
  amt = clampf((float)p->comp * 0.001f, 0.0f, 1.0f);
  c->comp_on = amt > 0.001f;
  if (c->comp_on) {
    c->comp_thr = -6.0f - 30.0f * amt;
    c->comp_ratio = 2.0f + 8.0f * amt;
    c->comp_knee = 6.0f;
    c->comp_att = tc(5.0f, fx_sr);
    c->comp_rel = tc(150.0f, fx_sr);
    c->comp_makeup = db2lin(0.5f * (1.0f - 1.0f / c->comp_ratio) * (-c->comp_thr));
  }

  /* Three bands; zero dB bands are left out of the audio path entirely. */
  c->eq_on = (p->bass != 0 || p->mid != 0 || p->treble != 0);
  if (c->eq_on) {
    float db[3] = { (float)p->bass * 0.1f, (float)p->mid * 0.1f, (float)p->treble * 0.1f };
    for (k = 0; k < 3; k++) bq_set(&c->eq[k], k == 1 ? 2 : (k == 0 ? 1 : 3),
                                   EQ_HZ[k], EQ_Q[k], db[k], fx_sr);
  }

  /* Modulation: 1 chorus, 2 flanger, 3 phaser. */
  mt = p->mod_type;
  if (mt < 0 || mt > 3) mt = 0;
  c->mod_type = mt;
  c->mod_on = mt != 0;
  if (c->mod_on) {
    float rate = 0.05f + clampf((float)p->mod_rate * 0.001f, 0.0f, 1.0f) * 7.95f;
    float depth = clampf((float)p->mod_depth * 0.001f, 0.0f, 1.0f);
    c->mod_inc = rate / fx_sr;
    c->mod_mix = clampf((float)p->mod_mix * 0.001f, 0.0f, 1.0f);
    c->mod_depth = depth;
    if (mt == 1) {      /* chorus: 12..24 ms */
      c->mod_base = 0.018f * fx_sr;
      c->mod_depth = 0.006f * fx_sr * depth;
      c->mod_fb = 0.0f;
    } else if (mt == 2) { /* flanger: 0.5..3.5 ms with a little feedback */
      c->mod_base = 0.003f * fx_sr;
      c->mod_depth = 0.003f * fx_sr * depth;
      c->mod_fb = 0.6f * depth;
    } else {              /* phaser: a modulated 4-stage allpass */
      c->mod_base = 0.0f;
      c->mod_fb = 0.0f;
    }
    c->mod_base = clampf(c->mod_base, 0.0f, (float)FX_MOD_BUFSZ - 8.0f);
    c->mod_depth = clampf(c->mod_depth, 0.0f, (float)FX_MOD_BUFSZ - 8.0f - c->mod_base);
  }

  /* Delay: the buffer holds up to ~2.7 s at 48 kHz; longer requests clamp. */
  mix = clampf((float)p->delay_mix * 0.001f, 0.0f, 1.0f);
  c->delay_mix = mix;
  c->delay_len = (int)((float)p->delay_ms * 0.001f * fx_sr + 0.5f);
  if (c->delay_len < 1) c->delay_len = 1;
  if (c->delay_len > FX_DELAY_BUFSZ - 2) c->delay_len = FX_DELAY_BUFSZ - 2;
  c->delay_fb = clampf((float)p->delay_fb * 0.001f, 0.0f, 0.92f);
  c->delay_on = mix > 0.001f && p->delay_ms > 0;

  /* Reverb: four combs into two allpasses, like a compact plate/hall. */
  mix = clampf((float)p->reverb_mix * 0.001f, 0.0f, 1.0f);
  c->rev_mix = mix;
  c->reverb_on = mix > 0.001f;
  if (c->reverb_on) {
    float room = clampf((float)p->reverb_room * 0.001f, 0.0f, 1.0f);
    static const float DECAY[4] = { 0.98f, 0.96f, 0.94f, 0.92f };
    float fb = 0.70f + 0.25f * room;
    c->rev_damp = 0.15f + 0.55f * room;
    for (k = 0; k < 4; k++) c->rev_fb[k] = fb * DECAY[k];
  }

  __atomic_fetch_add(&fx_gen, 1, __ATOMIC_RELEASE);   /* even: stable */
}

void nam_fx_copy(nam_fx_coeff *dst)
{
  int g1, g2;
  if (!dst) return;
  for (;;) {
    g1 = __atomic_load_n(&fx_gen, __ATOMIC_ACQUIRE);
    if (g1 & 1) continue;
    *dst = fx_cur;
    g2 = __atomic_load_n(&fx_gen, __ATOMIC_ACQUIRE);
    if (g1 == g2) return;
  }
}

static inline float bq_tick(const fx_bq *c, float *z, float x)
{
  float y = c->b0 * x + z[0];
  z[0] = c->b1 * x - c->a1 * y + z[1];
  z[1] = c->b2 * x - c->a2 * y;
  return y;
}

void nam_fx_process(float *buf, int n, const nam_fx_coeff *c)
{
  int i, k;
  if (!buf || !c || n <= 0) return;

  for (i = 0; i < n; i++) {
    float x = buf[i], a, target;

    if (c->gate_on) {
      a = vd_absf(x);
      gate_env += (a - gate_env) * (a > gate_env ? c->gate_att : c->gate_rel);
      if (!gate_open && gate_env > c->gate_thr) {
        gate_open = 1;
        gate_hold_cnt = c->gate_hold;
      }
      if (gate_open) {
        if (gate_env > c->gate_close) gate_hold_cnt = c->gate_hold;
        else if (gate_hold_cnt > 0.0f) gate_hold_cnt -= 1.0f;
        else gate_open = 0;
      }
      target = gate_open ? 1.0f : 0.0f;
      gate_gain += (target - gate_gain) * (target > gate_gain ? c->gate_gain_att : c->gate_gain_rel);
      x *= gate_gain;
    } else {
      gate_env = 0.0f; gate_gain = 1.0f; gate_open = 0; gate_hold_cnt = 0.0f;
    }

    if (c->comp_on) {
      float db, over, gr;
      a = vd_absf(x);
      comp_env += (a - comp_env) * (a > comp_env ? c->comp_att : c->comp_rel);
      db = 3.0103f * vd_log2(comp_env + 1e-9f);
      over = db - c->comp_thr;
      if (over <= -c->comp_knee * 0.5f) gr = 0.0f;
      else if (over < c->comp_knee * 0.5f) {
        float t = over + c->comp_knee * 0.5f;
        gr = (1.0f - 1.0f / c->comp_ratio) * t * t / (2.0f * c->comp_knee);
      } else gr = (1.0f - 1.0f / c->comp_ratio) * over;
      x *= db2lin(-gr) * c->comp_makeup;
    } else comp_env = 0.0f;

    if (c->eq_on) {
      for (k = 0; k < 3; k++) x = bq_tick(&c->eq[k], eq_z[k], x);
    } else {
      for (k = 0; k < 3; k++) eq_z[k][0] = eq_z[k][1] = 0.0f;
    }

    if (c->mod_on) {
      lfo_phase += c->mod_inc;
      if (lfo_phase >= 1.0f) lfo_phase -= 1.0f;
      if (c->mod_type == 3) {
        float y = x, cc = 0.55f * vd_sin(lfo_phase), t;
        for (k = 0; k < 4; k++) {
          t = cc * y + ph_z[k];
          ph_z[k] = y - cc * t;
          y = t;
        }
        x = x * (1.0f - c->mod_mix) + y * c->mod_mix;
      } else {
        int r = mod_w - (int)(c->mod_base + c->mod_depth * vd_sin(lfo_phase));
        float d;
        if (r < 0) r += FX_MOD_BUFSZ;
        d = mod_buf[r];
        mod_buf[mod_w] = x + d * c->mod_fb;
        mod_w++;
        if (mod_w >= FX_MOD_BUFSZ) mod_w = 0;
        x = x * (1.0f - c->mod_mix) + d * c->mod_mix;
      }
    } else {
      lfo_phase = 0.0f;
      for (k = 0; k < 4; k++) ph_z[k] = 0.0f;
    }

    if (c->delay_on) {
      int r = delay_w - c->delay_len;
      float d;
      if (r < 0) r += FX_DELAY_BUFSZ;
      d = delay_buf[r];
      delay_buf[delay_w] = x + d * c->delay_fb;
      delay_w++;
      if (delay_w >= FX_DELAY_BUFSZ) delay_w = 0;
      x = x * (1.0f - c->delay_mix) + d * c->delay_mix;
    }

    if (c->reverb_on) {
      float rv = 0.0f;
      for (k = 0; k < 4; k++) {
        float y = comb_buf[k][comb_i[k]];
        comb_lp[k] = y * (1.0f - c->rev_damp) + comb_lp[k] * c->rev_damp;
        comb_buf[k][comb_i[k]] = x + comb_lp[k] * c->rev_fb[k];
        comb_i[k]++;
        if (comb_i[k] >= FX_COMB_SZ) comb_i[k] = 0;
        rv += y;
      }
      rv *= 0.25f;
      for (k = 0; k < 2; k++) {
        float y = ap_buf[k][ap_i[k]];
        ap_buf[k][ap_i[k]] = rv + y * 0.5f;
        ap_i[k]++;
        if (ap_i[k] >= FX_AP_SZ) ap_i[k] = 0;
        rv = y - rv;
      }
      x = x * (1.0f - c->rev_mix) + rv * c->rev_mix;
    }

    buf[i] = x;
  }
}

float nam_fx_response(float hz)
{
  nam_fx_coeff c;
  float db = 0.0f, w, c1, s1, c2, s2;
  int k;
  nam_fx_copy(&c);
  if (!c.eq_on || hz <= 0.0f) return 0.0f;
  w = hz / fx_sr;
  c1 = vd_sin(w + 0.25f); s1 = vd_sin(w);
  c2 = vd_sin(2.0f * w + 0.25f); s2 = vd_sin(2.0f * w);
  for (k = 0; k < 3; k++) {
    const fx_bq *b = &c.eq[k];
    float nr = b->b0 + b->b1 * c1 + b->b2 * c2;
    float ni = -(b->b1 * s1 + b->b2 * s2);
    float dr = 1.0f + b->a1 * c1 + b->a2 * c2;
    float di = -(b->a1 * s1 + b->a2 * s2);
    db += 3.0103f * vd_log2((nr * nr + ni * ni + 1e-20f) /
                             (dr * dr + di * di + 1e-20f));
  }
  return db;
}
