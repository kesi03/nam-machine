/* SPDX-License-Identifier: Apache-2.0 */
/*
 * nam-machine guitar-rig effects.
 *
 * Gate and Compressor use peak followers with fast attack / slow release.
 * The full Auto-Wah and stereo Leslie engines live in wah_leslie.c. Delay is a
 * damped circular buffer; Echo adds feedback repeats with Tape filtering or
 * Analogue wow. Reverb is four damped combs into two all-passes. Nothing here
 * is convolution, and every buffer is static.
 */
#include "effects.h"
#include "vibe_dsp.h"

/* 600 ms at 192 kHz; longer settings are clamped to the buffer. */
#define NAM_FX_DELAY_SIZE 131072
#define NAM_FX_ECHO_SIZE  131072
#define NAM_FX_COMB_SIZE  6144
#define NAM_FX_AP_SIZE    2048
#define NAM_FX_CHORUS_SIZE 4096
#define NAM_FX_FLANGER_SIZE 1024
#define NAM_ECHO_LFO_HZ   0.37f

static float fx_sr = 48000.0f;
static int fx_gen;                       /* seqlock: even = stable */
static nam_fx_params fx_cur;

static int fx_reset_pre, fx_reset_post;  /* control writes, audio exchanges */

/* Audio-only state. */
static float fx_gate_env, fx_gate_gain;
static float fx_comp_env, fx_comp_gain;
/* Block activity envelopes. With no input and no audible tail there is no
 * reason to walk the long delay/echo/comb buffers: the host can call audio
 * before the first key, so that idle path has to be as cheap as possible. */
static float fx_pre_env, fx_post_env;
#define FX_SILENT 1.0e-7f

static float fx_delay[NAM_FX_DELAY_SIZE];
static int fx_delay_pos, fx_delay_len;
static float fx_delay_lp;

/* Echo is a second, independent delay line so it can run beside the slapback
 * Delay. The read pointer is fractional for smooth analogue wow. */
static float fx_echo[NAM_FX_ECHO_SIZE];
static int fx_echo_pos, fx_echo_len;
static float fx_echo_lp, fx_echo_lfo, fx_echo_lfo_inc, fx_echo_tape_retain;

/* Mono modulation block, before Delay. The chorus line always records the dry
 * signal; the flanger feedback line is always ticked. Wet/depth values are
 * smoothed so a footswitch change fades instead of clicking. The octaver is
 * first so its zero-crossing detector sees the unmodulated note. */
static float fx_chorus[NAM_FX_CHORUS_SIZE];
static int fx_chorus_pos;
static float fx_chorus_phase, fx_chorus_wet, fx_chorus_depth;
static float fx_flanger[NAM_FX_FLANGER_SIZE];
static int fx_flanger_pos;
static float fx_flanger_phase, fx_flanger_wet, fx_flanger_depth;
static float fx_tremolo_phase, fx_tremolo_depth;
static float fx_octave_sub_state, fx_octave_env;
static float fx_octave_sub_lp, fx_octave_dc_x, fx_octave_dc_y, fx_octave_up_lp;
static float fx_octave_sub_gain, fx_octave_up_gain;
static int fx_octave_high;
static int fx_reset_mod;                 /* control writes, audio exchanges */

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

/* Fractional read from a circular line. `back` is in samples behind the write
 * pointer and is always positive for the chorus and flanger taps. */
static inline float fx_line_read(const float *buf, int size, int w, float back)
{
  int base = (int)back, r;
  float frac = back - (float)base, a, b;
  r = w - base;
  while (r < 0) r += size;
  while (r >= size) r -= size;
  b = buf[r];
  r--;
  if (r < 0) r += size;
  a = buf[r];
  return a * frac + b * (1.0f - frac);
}

static inline float fx_trem_wave(float ph, int shape)
{
  float s = vd_sin(ph);
  if (shape == 1) return 1.0f - 4.0f * (ph < 0.5f ? ph : 1.0f - ph);
  if (shape == 2) return s >= 0.0f ? 1.0f : -1.0f;
  return s;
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

  for (i = 0; i < NAM_FX_CHORUS_SIZE; i++) fx_chorus[i] = 0.0f;
  fx_chorus_pos = 0;
  fx_chorus_phase = 0.0f;
  fx_chorus_wet = 0.0f;
  fx_chorus_depth = 0.0f;
  for (i = 0; i < NAM_FX_FLANGER_SIZE; i++) fx_flanger[i] = 0.0f;
  fx_flanger_pos = 0;
  fx_flanger_phase = 0.0f;
  fx_flanger_wet = 0.0f;
  fx_flanger_depth = 0.0f;
  fx_tremolo_phase = 0.0f;
  fx_tremolo_depth = 0.0f;
  fx_octave_sub_state = 1.0f;
  fx_octave_env = 0.0f;
  fx_octave_sub_lp = 0.0f;
  fx_octave_dc_x = fx_octave_dc_y = 0.0f;
  fx_octave_up_lp = 0.0f;
  fx_octave_sub_gain = fx_octave_up_gain = 0.0f;
  fx_octave_high = 0;

  fx_gate_env = fx_gate_gain = 0.0f;
  fx_comp_env = 0.0f;
  fx_comp_gain = 1.0f;
  nmwl_init(fx_sr);
  fx_pre_env = 0.0f;
  fx_post_env = 0.0f;
  fx_gen = 0;
  __atomic_store_n(&fx_reset_pre, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&fx_reset_post, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&fx_reset_mod, 0, __ATOMIC_RELEASE);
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
  v[NAM_RIG_WAH_MODE] = 2;        /* Envelope: the classic auto-wah */
  v[NAM_RIG_WAH_VOICING] = 0;     /* Crybaby */
  v[NAM_RIG_WAH_SHAPE] = 0;       /* Sine */
  v[NAM_RIG_WAH_SPEED] = 2400;    /* 2.4 Hz in thousandths */
  v[NAM_RIG_WAH_RES] = 5500;
  v[NAM_RIG_WAH_LOW] = 330000;    /* Hz x 1000 */
  v[NAM_RIG_WAH_HIGH] = 3400000;
  v[NAM_RIG_WAH_ATTACK] = 12000;  /* ms x 1000 */
  v[NAM_RIG_WAH_RELEASE] = 180000;
  v[NAM_RIG_WAH_HOLD] = 120000;
  v[NAM_RIG_WAH_DRIVE] = 200;
  v[NAM_RIG_WAH_MIX] = 900;
  v[NAM_RIG_LESLIE_ON] = 0;       /* CPU-heavy: explicitly off by default */
  v[NAM_RIG_LESLIE_SPEED] = 1;    /* Slow; 2 is the new Medium */
  v[NAM_RIG_LESLIE_RAMP] = 1500;
  v[NAM_RIG_LESLIE_BALANCE] = 550;
  v[NAM_RIG_LESLIE_DEPTH] = 750;
  v[NAM_RIG_LESLIE_DRIVE] = 250;
  v[NAM_RIG_LOW_CPU] = 0;
  v[NAM_RIG_TREMOLO_ON] = 0;
  v[NAM_RIG_TREMOLO_DEPTH] = 550;
  v[NAM_RIG_TREMOLO_RATE] = 5200;   /* 5.2 Hz in thousandths */
  v[NAM_RIG_TREMOLO_SHAPE] = 0;     /* Sine */
  v[NAM_RIG_CHORUS_ON] = 0;
  v[NAM_RIG_CHORUS_MIX] = 450;
  v[NAM_RIG_CHORUS_RATE] = 450;     /* 0.45 Hz in thousandths */
  v[NAM_RIG_CHORUS_DEPTH] = 550;
  v[NAM_RIG_FLANGER_ON] = 0;
  v[NAM_RIG_FLANGER_MIX] = 500;
  v[NAM_RIG_FLANGER_RATE] = 350;    /* 0.35 Hz in thousandths */
  v[NAM_RIG_FLANGER_DEPTH] = 550;
  v[NAM_RIG_OCTAVE_ON] = 0;
  v[NAM_RIG_OCTAVE_SUB] = 600;
  v[NAM_RIG_OCTAVE_UP] = 450;
  v[NAM_RIG_OCTAVE_MIX] = 700;
}

void nam_fx_prepare(const nam_fx_params *p)
{
  nam_fx_params tmp;
  nmwl_params w;
  if (!p) return;
  tmp = *p;
  __atomic_fetch_add(&fx_gen, 1, __ATOMIC_RELEASE);   /* odd: writing */
  fx_cur = tmp;
  __atomic_fetch_add(&fx_gen, 1, __ATOMIC_RELEASE);   /* even: stable */
  /* The three old wah parameters remain the aliases of the new engine. */
  w = p->full;
  w.wah_on = p->wah_on;
  w.wah_sensitivity = p->wah_sensitivity;
  w.wah_depth = p->wah_depth;
  nmwl_prepare(&w);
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
  nmwl_reset_request();
}

void nam_fx_mod_reset_request(void)
{
  __atomic_store_n(&fx_reset_mod, 1, __ATOMIC_RELEASE);
}

void nam_fx_set_pedal(int pos1000)
{
  nmwl_set_pedal(pos1000);
}

static void fx_clear_pre(void)
{
  int i;
  fx_gate_env = fx_gate_gain = 0.0f;
  fx_comp_env = 0.0f;
  fx_comp_gain = 1.0f;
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
  float env_a, env_r, gain_a, gain_r, peak = 0.0f;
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

    buf[i] = fx_limit(x);
  }
  /* Full engine: sweep, envelope, touch, talk, pedal and low-CPU aliases. */
  nmwl_process_wah(buf, frames);
}

void nam_fx_process_leslie(float *left, float *right, int frames)
{
  nmwl_process_leslie(left, right, frames);
}

static void fx_clear_mod(void)
{
  int i;
  for (i = 0; i < NAM_FX_CHORUS_SIZE; i++) fx_chorus[i] = 0.0f;
  for (i = 0; i < NAM_FX_FLANGER_SIZE; i++) fx_flanger[i] = 0.0f;
  fx_chorus_pos = fx_flanger_pos = 0;
  fx_chorus_phase = fx_flanger_phase = fx_tremolo_phase = 0.0f;
  fx_chorus_wet = fx_chorus_depth = 0.0f;
  fx_flanger_wet = fx_flanger_depth = 0.0f;
  fx_tremolo_depth = 0.0f;
  fx_octave_sub_state = 1.0f;
  fx_octave_env = 0.0f;
  fx_octave_sub_lp = 0.0f;
  fx_octave_dc_x = fx_octave_dc_y = 0.0f;
  fx_octave_up_lp = 0.0f;
  fx_octave_sub_gain = fx_octave_up_gain = 0.0f;
  fx_octave_high = 0;
}

void nam_fx_process_post(float *buf, int frames)
{
  nam_fx_params p;
  float delay_fb, delay_mix, delay_damp;
  float echo_fb, echo_mix, echo_retain, echo_wow;
  float rev_fb, rev_damp, rev_mix, peak = 0.0f, tail_peak;
  float mod_retain, chorus_wet_t, chorus_depth_t, chorus_rate, chorus_base;
  float flanger_wet_t, flanger_depth_t, flanger_rate, flanger_fb;
  float trem_depth_t, trem_rate, oct_sub_t, oct_up_t;
  float oct_sub_ret, oct_up_ret, oct_dc_r, oct_env_ret, ratio;
  int delay_len, echo_len, preset, i, k, mod_active;

  if (!buf || frames <= 0) return;
  if (__atomic_exchange_n(&fx_reset_post, 0, __ATOMIC_ACQ_REL)) fx_clear_post();
  if (__atomic_exchange_n(&fx_reset_mod, 0, __ATOMIC_ACQ_REL)) fx_clear_mod();
  nam_fx_copy(&p);
  for (i = 0; i < frames; i++) {
    float a = vd_absf(buf[i]);
    if (a > peak) peak = a;
  }
  mod_active = p.tremolo_on || p.chorus_on || p.flanger_on || p.octave_on ||
               fx_chorus_wet > 1.0e-4f || fx_flanger_wet > 1.0e-4f ||
               fx_tremolo_depth > 1.0e-4f ||
               fx_octave_sub_gain > 1.0e-4f || fx_octave_up_gain > 1.0e-4f;
  if (!(p.delay_on || p.echo_on || p.reverb_on || mod_active)) {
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

  /* Modulation values are smoothed per block. The taps scale with the host
   * sample rate just like the bar-fly chorus / flanger reference. */
  ratio = fx_sr / 48000.0f;
  mod_retain = vd_coef(0.020f, fx_sr);
  chorus_wet_t = p.chorus_on ? (float)p.chorus_mix * 0.001f * 0.85f : 0.0f;
  chorus_depth_t = (float)vd_clamp((float)p.chorus_depth * 0.001f, 0.0f, 1.0f);
  chorus_rate = (float)vd_clamp((float)p.chorus_rate * 0.001f, 0.1f, 5.0f) / fx_sr;
  chorus_base = 610.0f * ratio;
  flanger_wet_t = p.flanger_on ? (float)p.flanger_mix * 0.001f : 0.0f;
  flanger_depth_t = (float)vd_clamp((float)p.flanger_depth * 0.001f, 0.0f, 1.0f);
  flanger_rate = (float)vd_clamp((float)p.flanger_rate * 0.001f, 0.05f, 8.0f) / fx_sr;
  flanger_fb = 0.22f + 0.30f * flanger_depth_t;
  trem_depth_t = p.tremolo_on ? (float)p.tremolo_depth * 0.001f : 0.0f;
  trem_rate = (float)vd_clamp((float)p.tremolo_rate * 0.001f, 0.1f, 12.0f) / fx_sr;
  oct_sub_t = p.octave_on ? (float)p.octave_sub * 0.001f * (float)p.octave_mix * 0.001f : 0.0f;
  oct_up_t = p.octave_on ? (float)p.octave_up * 0.001f * (float)p.octave_mix * 0.001f : 0.0f;
  oct_sub_ret = vd_coef(0.15915494f / 700.0f, fx_sr);
  oct_up_ret = vd_coef(0.15915494f / 3200.0f, fx_sr);
  oct_dc_r = vd_coef(0.15915494f / 70.0f, fx_sr);
  oct_env_ret = vd_coef(0.080f, fx_sr);

  for (i = 0; i < frames; i++) {
    float x = fx_limit(buf[i]), y = x;

    /* Mono octaver first: a hysteresis comparator toggles a divide-by-two
     * square for the sub voice; full-wave rectification plus DC blocking gives
     * the upper octave. Both fade in/out with smoothed gains. */
    if (mod_active) {
      float ax = vd_absf(x), sub, up, rect;
      fx_chorus_wet = fx_smooth(fx_chorus_wet, chorus_wet_t, mod_retain);
      fx_chorus_depth = fx_smooth(fx_chorus_depth, chorus_depth_t, mod_retain);
      fx_flanger_wet = fx_smooth(fx_flanger_wet, flanger_wet_t, mod_retain);
      fx_flanger_depth = fx_smooth(fx_flanger_depth, flanger_depth_t, mod_retain);
      fx_tremolo_depth = fx_smooth(fx_tremolo_depth, trem_depth_t, mod_retain);
      fx_octave_sub_gain = fx_smooth(fx_octave_sub_gain, oct_sub_t, mod_retain);
      fx_octave_up_gain = fx_smooth(fx_octave_up_gain, oct_up_t, mod_retain);

      fx_octave_env = ax > fx_octave_env ? ax : fx_octave_env * oct_env_ret;
      if (fx_octave_high) {
        if (x < -0.020f) fx_octave_high = 0;
      } else if (x > 0.020f) {
        fx_octave_high = 1;
        fx_octave_sub_state = -fx_octave_sub_state;
      }
      fx_octave_sub_lp = fx_octave_sub_state +
                         (fx_octave_sub_lp - fx_octave_sub_state) * oct_sub_ret;
      sub = fx_octave_sub_lp * (float)vd_clamp(fx_octave_env * 2.5f, 0.0f, 1.0f);

      rect = ax;
      fx_octave_dc_y = rect - fx_octave_dc_x + oct_dc_r * fx_octave_dc_y;
      fx_octave_dc_x = rect;
      fx_octave_up_lp = fx_octave_dc_y +
                        (fx_octave_up_lp - fx_octave_dc_y) * oct_up_ret;
      up = fx_octave_up_lp * 1.8f;

      x += sub * fx_octave_sub_gain + up * fx_octave_up_gain;

      /* Chorus: two phase-offset taps of the same mono line. */
      {
        float d1 = chorus_base + 110.0f * ratio * fx_chorus_depth * vd_sin(fx_chorus_phase);
        float d2 = 480.0f * ratio + 90.0f * ratio * fx_chorus_depth *
                   vd_sin(fx_chorus_phase + 0.5f);
        float t1 = fx_line_read(fx_chorus, NAM_FX_CHORUS_SIZE, fx_chorus_pos, d1);
        float t2 = fx_line_read(fx_chorus, NAM_FX_CHORUS_SIZE, fx_chorus_pos, d2);
        float wet = (t1 + t2) * 0.5f;
        fx_chorus[fx_chorus_pos] = fx_limit(x);
        fx_chorus_pos++;
        if (fx_chorus_pos >= NAM_FX_CHORUS_SIZE) fx_chorus_pos = 0;
        fx_chorus_phase += chorus_rate;
        if (fx_chorus_phase >= 1.0f) fx_chorus_phase -= 1.0f;
        x = x * (1.0f - 0.35f * fx_chorus_wet) + wet * fx_chorus_wet;
      }

      /* Flanger: short feedback comb with a geometric sweep. */
      {
        float sweep = 0.5f + 0.5f * vd_sin(fx_flanger_phase);
        float back = 2.0f * ratio +
                     (1.0f + 8.0f * fx_flanger_depth * ratio) * sweep;
        float wet = fx_line_read(fx_flanger, NAM_FX_FLANGER_SIZE, fx_flanger_pos, back);
        fx_flanger[fx_flanger_pos] = fx_limit(x + wet * flanger_fb);
        fx_flanger_pos++;
        if (fx_flanger_pos >= NAM_FX_FLANGER_SIZE) fx_flanger_pos = 0;
        fx_flanger_phase += flanger_rate;
        if (fx_flanger_phase >= 1.0f) fx_flanger_phase -= 1.0f;
        x += (wet - x) * fx_flanger_wet;
      }

      /* Tremolo: depth-scaled sine / triangle / square. */
      {
        float s = 0.5f + 0.5f * fx_trem_wave(fx_tremolo_phase, p.tremolo_shape);
        x *= 1.0f - fx_tremolo_depth * (1.0f - s);
        fx_tremolo_phase += trem_rate;
        if (fx_tremolo_phase >= 1.0f) fx_tremolo_phase -= 1.0f;
      }
    }

    y = x;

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
