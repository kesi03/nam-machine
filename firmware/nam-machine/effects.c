/* SPDX-License-Identifier: Apache-2.0 */
/*
 * nam-machine guitar-rig effects.
 *
 * Gate and Compressor use peak followers with fast attack / slow release.
 * Auto-Wah is an envelope-followed resonant band-pass. Delay is a damped
 * circular buffer; Echo adds feedback repeats with Tape filtering or Analogue
 * wow. Reverb is four damped combs into two all-passes. Nothing here is
 * convolution, and every buffer is static.
 */
#include "effects.h"
#include "vibe_dsp.h"

/* 600 ms at 192 kHz; longer settings are clamped to the buffer. */
#define NAM_FX_DELAY_SIZE 131072
#define NAM_FX_ECHO_SIZE  131072
#define NAM_FX_COMB_SIZE  6144
#define NAM_FX_AP_SIZE    2048
#define NAM_ECHO_LFO_HZ   0.37f

static float fx_sr = 48000.0f;
static int fx_gen;                       /* seqlock: even = stable */
static nam_fx_params fx_cur;

static int fx_reset_pre, fx_reset_post;  /* control writes, audio exchanges */

/* Audio-only state. */
static float fx_gate_env, fx_gate_gain;
static float fx_comp_env, fx_comp_gain;
static float fx_wah_env, fx_wah_ready;
/* Block activity envelopes. With no input and no audible tail there is no
 * reason to walk the long delay/echo/comb buffers: the host can call audio
 * before the first key, so that idle path has to be as cheap as possible. */
static float fx_pre_env, fx_post_env;
#define FX_SILENT 1.0e-7f
static vd_svf fx_wah_state;
static vd_svf_c fx_wah_coef;

static float fx_delay[NAM_FX_DELAY_SIZE];
static int fx_delay_pos, fx_delay_len;
static float fx_delay_lp;

/* Echo is a second, independent delay line so it can run beside the slapback
 * Delay. The read pointer is fractional for smooth analogue wow. */
static float fx_echo[NAM_FX_ECHO_SIZE];
static int fx_echo_pos, fx_echo_len;
static float fx_echo_lp, fx_echo_lfo, fx_echo_lfo_inc, fx_echo_tape_retain;

static float fx_comb[4][NAM_FX_COMB_SIZE];
static float fx_comb_lp[4];
static int fx_comb_pos[4], fx_comb_len[4];
static float fx_ap[2][NAM_FX_AP_SIZE];
static int fx_ap_pos[2], fx_ap_len[2];

static inline float fx_limit(float v)
{
  if (v != v || v > 1.0e12f || v < -1.0e12f) return 0.0f;
  if (v > 4.0f) v = 4.0f;
  else if (v < -4.0f) v = -4.0f;
  return v;
}

static inline float fx_smooth(float cur, float target, float retain)
{
  return target + (cur - target) * retain;
}

/* dB is in tenths. amplitude = 10^(dB/20) = 2^(dB/6.0206). */
static inline float fx_amp_db(int tenths)
{
  return vd_exp2((float)tenths * 0.1f * 0.1660964f);
}

void nam_fx_init(float sample_rate)
{
  static const int COMB_BASE[4] = { 1116, 1188, 1277, 1356 };
  static const int AP_BASE[2] = { 556, 441 };
  float scale;
  int k, i;

  fx_sr = sample_rate > 1000.0f ? sample_rate : 48000.0f;
  scale = fx_sr / 48000.0f;
  for (k = 0; k < 4; k++) {
    int len = (int)(COMB_BASE[k] * scale + 0.5f);
    if (len < 16) len = 16;
    if (len >= NAM_FX_COMB_SIZE) len = NAM_FX_COMB_SIZE - 1;
    fx_comb_len[k] = len;
    fx_comb_pos[k] = 0;
    fx_comb_lp[k] = 0.0f;
    for (i = 0; i < NAM_FX_COMB_SIZE; i++) fx_comb[k][i] = 0.0f;
  }
  for (k = 0; k < 2; k++) {
    int len = (int)(AP_BASE[k] * scale + 0.5f);
    if (len < 8) len = 8;
    if (len >= NAM_FX_AP_SIZE) len = NAM_FX_AP_SIZE - 1;
    fx_ap_len[k] = len;
    fx_ap_pos[k] = 0;
    for (i = 0; i < NAM_FX_AP_SIZE; i++) fx_ap[k][i] = 0.0f;
  }
  fx_delay_len = (int)(600.0f * fx_sr / 1000.0f);
  if (fx_delay_len < 1) fx_delay_len = 1;
  if (fx_delay_len >= NAM_FX_DELAY_SIZE) fx_delay_len = NAM_FX_DELAY_SIZE - 1;
  fx_delay_pos = 0;
  fx_delay_lp = 0.0f;
  for (i = 0; i < NAM_FX_DELAY_SIZE; i++) fx_delay[i] = 0.0f;

  fx_echo_len = fx_delay_len;
  fx_echo_pos = 0;
  fx_echo_lp = 0.0f;
  fx_echo_lfo = 0.0f;
  fx_echo_lfo_inc = NAM_ECHO_LFO_HZ / fx_sr;
  /* One-pole at 4 kHz: each tape repeat loses a little top end. */
  fx_echo_tape_retain = vd_coef(0.15915494f / 4000.0f, fx_sr);
  for (i = 0; i < NAM_FX_ECHO_SIZE; i++) fx_echo[i] = 0.0f;

  fx_gate_env = fx_gate_gain = 0.0f;
  fx_comp_env = 0.0f;
  fx_comp_gain = 1.0f;
  fx_wah_env = fx_wah_ready = 0.0f;
  fx_wah_state.ic1 = fx_wah_state.ic2 = 0.0f;
  fx_pre_env = 0.0f;
  fx_post_env = 0.0f;
  fx_gen = 0;
  __atomic_store_n(&fx_reset_pre, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&fx_reset_post, 0, __ATOMIC_RELEASE);
}

void nam_fx_defaults(int *v)
{
  if (!v) return;
  v[NAM_FX_GATE_ON] = 1;
  v[NAM_FX_GATE_THRESHOLD] = -540;
  v[NAM_FX_COMP_ON] = 1;
  v[NAM_FX_COMP_THRESHOLD] = -240;
  v[NAM_FX_COMP_RATIO] = 30;
  v[NAM_FX_WAH_ON] = 1;
  v[NAM_FX_WAH_SENSITIVITY] = 450;
  v[NAM_FX_WAH_DEPTH] = 350;
  v[NAM_FX_DELAY_ON] = 1;
  v[NAM_FX_DELAY_MIX] = 200;
  v[NAM_FX_DELAY_FEEDBACK] = 250;
  v[NAM_FX_DELAY_TIME] = 280;
  v[NAM_FX_DELAY_PRESET] = 1;
  v[NAM_FX_REVERB_ON] = 1;
  v[NAM_FX_REVERB_ROOM] = 450;
  v[NAM_FX_REVERB_DAMP] = 450;
  v[NAM_FX_REVERB_MIX] = 180;
}

void nam_rig_defaults(int *v)
{
  if (!v) return;
  nam_fx_defaults(v);
  v[NAM_RIG_ECHO_ON] = 1;
  v[NAM_RIG_ECHO_MODE] = 1;       /* Tape: natural, darkening repeats */
  v[NAM_RIG_ECHO_TIME] = 350;
  v[NAM_RIG_ECHO_FEEDBACK] = 350;
  v[NAM_RIG_ECHO_MIX] = 250;
  v[NAM_RIG_BODY_ON] = 1;
  v[NAM_RIG_BODY_TYPE] = 0;       /* Electric */
  v[NAM_RIG_BODY_MIX] = 200;
}

void nam_fx_prepare(const nam_fx_params *p)
{
  nam_fx_params tmp;
  if (!p) return;
  tmp = *p;
  __atomic_fetch_add(&fx_gen, 1, __ATOMIC_RELEASE);   /* odd: writing */
  fx_cur = tmp;
  __atomic_fetch_add(&fx_gen, 1, __ATOMIC_RELEASE);   /* even: stable */
}

void nam_fx_copy(nam_fx_params *dst)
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

void nam_fx_reset_request(void)
{
  __atomic_store_n(&fx_reset_pre, 1, __ATOMIC_RELEASE);
  __atomic_store_n(&fx_reset_post, 1, __ATOMIC_RELEASE);
}

static void fx_clear_pre(void)
{
  int i;
  fx_gate_env = fx_gate_gain = 0.0f;
  fx_comp_env = 0.0f;
  fx_comp_gain = 1.0f;
  fx_wah_env = fx_wah_ready = 0.0f;
  fx_wah_state.ic1 = fx_wah_state.ic2 = 0.0f;
  /* A toggle while the rig is silent must not put a 131k-sample memset in the
   * audio flow. Any remaining tail is already below the silence threshold. */
  if (fx_pre_env > FX_SILENT) {
    for (i = 0; i < NAM_FX_DELAY_SIZE; i++) fx_delay[i] = 0.0f;
    fx_pre_env = 0.0f;
  }
  fx_delay_pos = 0;
  fx_delay_lp = 0.0f;
}

static void fx_clear_post(void)
{
  int k, i;
  if (fx_post_env > FX_SILENT) {
    for (i = 0; i < NAM_FX_DELAY_SIZE; i++) fx_delay[i] = 0.0f;
    for (i = 0; i < NAM_FX_ECHO_SIZE; i++) fx_echo[i] = 0.0f;
    for (k = 0; k < 4; k++)
      for (i = 0; i < NAM_FX_COMB_SIZE; i++) fx_comb[k][i] = 0.0f;
    for (k = 0; k < 2; k++)
      for (i = 0; i < NAM_FX_AP_SIZE; i++) fx_ap[k][i] = 0.0f;
    fx_post_env = 0.0f;
  }
  fx_delay_pos = 0;
  fx_delay_lp = 0.0f;
  fx_echo_pos = 0;
  fx_echo_lp = 0.0f;
  fx_echo_lfo = 0.0f;
  for (k = 0; k < 4; k++) { fx_comb_pos[k] = 0; fx_comb_lp[k] = 0.0f; }
  for (k = 0; k < 2; k++) fx_ap_pos[k] = 0;
}

void nam_fx_process_pre(float *buf, int frames)
{
  nam_fx_params p;
  float thr, ratio, gate_lo, gate_hi, gate_open, gate_shut;
  float env_a, env_r, gain_a, gain_r, sens, depth, peak = 0.0f;
  int i, gate_open_state = 0;

  if (!buf || frames <= 0) return;
  if (__atomic_exchange_n(&fx_reset_pre, 0, __ATOMIC_ACQ_REL)) fx_clear_pre();
  nam_fx_copy(&p);
  for (i = 0; i < frames; i++) {
    float a = vd_absf(buf[i]);
    if (a > peak) peak = a;
  }
  if (!(p.gate_on || p.comp_on || p.wah_on)) {
    fx_pre_env = peak > fx_pre_env ? peak : fx_pre_env * 0.90f;
    return;
  }
  /* No input and no recent signal: envelopes and gain state are inaudible, so
   * leave them alone instead of walking the per-sample pre chain at startup. */
  if (peak < FX_SILENT && fx_pre_env < FX_SILENT) {
    fx_pre_env = 0.0f;
    return;
  }
  fx_pre_env = peak > fx_pre_env ? peak : fx_pre_env * 0.90f;

  thr = fx_amp_db(p.gate_threshold);
  gate_lo = thr * 0.70f;
  gate_hi = thr * 1.35f;
  env_a = vd_coef(0.003f, fx_sr);
  env_r = vd_coef(0.090f, fx_sr);
  gate_open = vd_coef(0.005f, fx_sr);
  gate_shut = vd_coef(0.070f, fx_sr);

  thr = fx_amp_db(p.comp_threshold);
  ratio = (float)p.comp_ratio * 0.1f;
  if (ratio < 1.0f) ratio = 1.0f;
  if (ratio > 20.0f) ratio = 20.0f;
  gain_a = vd_coef(0.004f, fx_sr);
  gain_r = vd_coef(0.130f, fx_sr);

  sens = (float)p.wah_sensitivity * 0.001f;
  depth = (float)p.wah_depth * 0.001f;
  if (sens < 0.0f) sens = 0.0f;
  if (sens > 1.0f) sens = 1.0f;
  if (depth < 0.0f) depth = 0.0f;
  if (depth > 1.0f) depth = 1.0f;
  if (!fx_wah_ready) {
    vd_svf_set(&fx_wah_coef, 180.0f, 3.0f + 6.0f * sens, fx_sr);
    fx_wah_ready = 1;
  }

  for (i = 0; i < frames; i++) {
    float x = fx_limit(buf[i]);
    float ax = vd_absf(x);

    if (p.gate_on) {
      float c = ax > fx_gate_env ? env_a : env_r;
      fx_gate_env = fx_smooth(fx_gate_env, ax, c);
      if (fx_gate_env > gate_hi) gate_open_state = 1;
      else if (fx_gate_env < gate_lo) gate_open_state = 0;
      fx_gate_gain = fx_smooth(fx_gate_gain, gate_open_state ? 1.0f : 0.0f,
                               gate_open_state ? gate_open : gate_shut);
      x *= fx_gate_gain;
    }

    if (p.comp_on) {
      float over, want;
      float c = ax > fx_comp_env ? env_a : env_r;
      fx_comp_env = fx_smooth(fx_comp_env, ax, c);
      over = fx_comp_env / thr;
      want = 1.0f;
      if (over > 1.0f) {
        if (over > 64.0f) over = 64.0f;
        want = vd_exp2(-vd_log2(over) * (1.0f - 1.0f / ratio));
      }
      fx_comp_gain = fx_smooth(fx_comp_gain, want,
                               want < fx_comp_gain ? gain_a : gain_r);
      x *= fx_comp_gain;
    }

    if (p.wah_on && depth > 0.0f) {
      vd_svf_out o;
      float ax2 = vd_absf(x);
      float c = ax2 > fx_wah_env ? env_a : env_r;
      float drive, hz;
      fx_wah_env = fx_smooth(fx_wah_env, ax2, c);
      drive = vd_clamp(fx_wah_env * (0.40f + 2.0f * sens), 0.0f, 1.0f);
      hz = 160.0f + 3200.0f * drive;
      if ((i & 7) == 0) vd_svf_set(&fx_wah_coef, hz, 3.0f + 6.0f * sens, fx_sr);
      o = vd_svf_tick(&fx_wah_state, &fx_wah_coef, x);
      x = x * (1.0f - 0.40f * depth) + o.bp * (1.1f + 1.5f * depth) * depth;
    }

    buf[i] = fx_limit(x);
  }
}

void nam_fx_process_post(float *buf, int frames)
{
  nam_fx_params p;
  float delay_fb, delay_mix, delay_damp;
  float echo_fb, echo_mix, echo_retain, echo_wow;
  float rev_fb, rev_damp, rev_mix, peak = 0.0f, tail_peak;
  int delay_len, echo_len, preset, i, k;

  if (!buf || frames <= 0) return;
  if (__atomic_exchange_n(&fx_reset_post, 0, __ATOMIC_ACQ_REL)) fx_clear_post();
  nam_fx_copy(&p);
  for (i = 0; i < frames; i++) {
    float a = vd_absf(buf[i]);
    if (a > peak) peak = a;
  }
  if (!(p.delay_on || p.echo_on || p.reverb_on)) {
    fx_post_env = peak > fx_post_env ? peak : fx_post_env * 0.90f;
    return;
  }
  /* Delay, Echo and Reverb use long static buffers. With no new input and no
   * audible tail, skip them; the first played note wakes them immediately. */
  if (peak < FX_SILENT && fx_post_env < FX_SILENT) {
    fx_post_env = 0.0f;
    return;
  }
  fx_post_env = peak > fx_post_env ? peak : fx_post_env * 0.90f;
  tail_peak = fx_post_env;

  preset = p.delay_preset;
  if (preset < 0) preset = 0;
  if (preset > 2) preset = 2;
  delay_damp = preset == 2 ? 0.55f : (preset == 1 ? 0.20f : 0.04f);
  delay_fb = (float)p.delay_feedback * 0.001f;
  if (delay_fb < 0.0f) delay_fb = 0.0f;
  if (delay_fb > 0.90f) delay_fb = 0.90f;
  delay_mix = (float)p.delay_mix * 0.001f;
  if (delay_mix < 0.0f) delay_mix = 0.0f;
  if (delay_mix > 1.0f) delay_mix = 1.0f;
  delay_len = (int)((float)p.delay_time * fx_sr / 1000.0f + 0.5f);
  if (delay_len < 1) delay_len = 1;
  if (delay_len >= NAM_FX_DELAY_SIZE) delay_len = NAM_FX_DELAY_SIZE - 1;
  fx_delay_len = delay_len;
  if (fx_delay_pos >= fx_delay_len) fx_delay_pos = 0;

  /* Echo: feedback makes repeats; Tape low-passes the feedback, Analogue adds
   * +/-2 ms of slow wow. Both are read from a fractional circular pointer. */
  echo_fb = (float)p.echo_feedback * 0.001f;
  if (echo_fb < 0.0f) echo_fb = 0.0f;
  if (echo_fb > 0.90f) echo_fb = 0.90f;
  echo_mix = (float)p.echo_mix * 0.001f;
  if (echo_mix < 0.0f) echo_mix = 0.0f;
  if (echo_mix > 1.0f) echo_mix = 1.0f;
  echo_len = (int)((float)p.echo_time * fx_sr / 1000.0f + 0.5f);
  if (echo_len < 1) echo_len = 1;
  if (echo_len >= NAM_FX_ECHO_SIZE) echo_len = NAM_FX_ECHO_SIZE - 1;
  fx_echo_len = echo_len;
  if (fx_echo_pos >= fx_echo_len) fx_echo_pos = 0;
  echo_retain = p.echo_mode ? fx_echo_tape_retain : 0.0f;
  echo_wow = p.echo_mode ? 0.0f : 2.0f;

  rev_fb = 0.72f + 0.22f * (float)vd_clamp((float)p.reverb_room * 0.001f, 0.0f, 1.0f);
  rev_damp = 0.15f + 0.70f * (float)vd_clamp((float)p.reverb_damp * 0.001f, 0.0f, 1.0f);
  rev_mix = (float)vd_clamp((float)p.reverb_mix * 0.001f, 0.0f, 1.0f);

  for (i = 0; i < frames; i++) {
    float x = fx_limit(buf[i]), y = x;

    if (p.delay_on) {
      float echo = fx_delay[fx_delay_pos];
      fx_delay_lp = echo + (fx_delay_lp - echo) * delay_damp;
      fx_delay[fx_delay_pos] = fx_limit(x + fx_delay_lp * delay_fb);
      fx_delay_pos++;
      if (fx_delay_pos >= fx_delay_len) fx_delay_pos = 0;
      y = x * (1.0f - 0.25f * delay_mix) + echo * delay_mix;
    }

    if (p.echo_on) {
      float q = (float)fx_echo_pos, delayed, fed;
      int i0, i1;
      if (echo_wow != 0.0f) {
        q += vd_sin(fx_echo_lfo) * echo_wow * fx_sr * 0.001f;
        fx_echo_lfo += fx_echo_lfo_inc;
        if (fx_echo_lfo >= 1.0f) fx_echo_lfo -= 1.0f;
      }
      while (q < 0.0f) q += (float)fx_echo_len;
      while (q >= (float)fx_echo_len) q -= (float)fx_echo_len;
      i0 = (int)q;
      i1 = i0 + 1;
      if (i1 >= fx_echo_len) i1 = 0;
      delayed = fx_echo[i0] + (fx_echo[i1] - fx_echo[i0]) * (q - (float)i0);
      if (echo_retain > 0.0f) {
        fx_echo_lp = delayed + (fx_echo_lp - delayed) * echo_retain;
        fed = fx_echo_lp;
      } else {
        fx_echo_lp = delayed;
        fed = delayed;
      }
      fx_echo[fx_echo_pos] = fx_limit(x + fed * echo_fb);
      fx_echo_pos++;
      if (fx_echo_pos >= fx_echo_len) fx_echo_pos = 0;
      y = x * (1.0f - 0.25f * echo_mix) + delayed * echo_mix;
    }

    if (p.reverb_on) {
      float wet = y, sum = 0.0f;
      for (k = 0; k < 4; k++) {
        float v = fx_comb[k][fx_comb_pos[k]];
        fx_comb_lp[k] = v + (fx_comb_lp[k] - v) * rev_damp;
        sum += fx_comb_lp[k];
        fx_comb[k][fx_comb_pos[k]] = fx_limit(wet + fx_comb_lp[k] * rev_fb);
        fx_comb_pos[k]++;
        if (fx_comb_pos[k] >= fx_comb_len[k]) fx_comb_pos[k] = 0;
      }
      wet = sum * 0.25f;
      for (k = 0; k < 2; k++) {
        float v = fx_ap[k][fx_ap_pos[k]], next;
        next = -wet + v;
        fx_ap[k][fx_ap_pos[k]] = wet + v * 0.5f;
        fx_ap_pos[k]++;
        if (fx_ap_pos[k] >= fx_ap_len[k]) fx_ap_pos[k] = 0;
        wet = next;
      }
      y = y * (1.0f - 0.25f * rev_mix) + wet * rev_mix;
    }

    y = fx_limit(y);
    if (vd_absf(y) > tail_peak) tail_peak = vd_absf(y);
    buf[i] = y;
  }
  fx_post_env = tail_peak;
}
