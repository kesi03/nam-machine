/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Auto-wah and rotary speaker adapted from the clean-room DSP in wah-wah.
 * See wah_leslie.h for the real-time contract and THIRD-PARTY-NOTICES.md
 * for the bar-fly rotary attribution.
 */
#include "wah_leslie.h"
#include "vibe_dsp.h"

#define NMWL_ROTOR_SIZE 4096

/* Clean-room rotary geometry, in metres and metres/second. */
#define NMWL_HORN_R 0.19f
#define NMWL_DRUM_R 0.22f
#define NMWL_MIC_X  0.24f
#define NMWL_MIC_Y  0.42f
#define NMWL_SOUND_C 343.0f
#define NMWL_TAPS   3

typedef struct {
  int low_cpu, wah_on, wah_mode, wah_voicing, wah_shape;
  float wah_inc, wah_depth, wah_q, wah_low, wah_ratio;
  float wah_att, wah_rel, wah_sens, wah_hold, wah_drive, wah_mix, wah_smooth;
  int les_on, les_speed;
  float les_hz_h, les_hz_d;
  float les_horn_up, les_horn_down, les_horn_stop;
  float les_drum_up, les_drum_down, les_drum_stop;
  float les_wet_blend, les_balance, les_depth, les_drive;
} nmwl_coeff;

typedef struct { float phase, hz, target_hz, coef; } nmwl_rotor;

static float nmwl_sr = 48000.0f;
static int nmwl_gen;                 /* seqlock: even = stable */
static nmwl_coeff nmwl_cur;
static int nmwl_reset_wah, nmwl_reset_les, nmwl_pedal;

/* Audio-only wah state. */
static vd_svf wah_svf, wah_formant, wah_lite_svf;
static vd_svf_c wah_lite_coef;
static float wah_phase, wah_env, wah_follow, wah_touch, wah_hold_cnt;
static float wah_cut, wah_q_sm, wah_lite_ready;

/* Audio-only rotary state. */
static vd_svf les_svf;
static vd_svf_c les_c;
static float les_hbuf[NMWL_ROTOR_SIZE], les_dbuf[NMWL_ROTOR_SIZE];
static int les_w, les_clear_pos, les_clear_left;
static nmwl_rotor les_horn, les_drum;
static float les_horn_lp, les_drum_tone;
static float les_horn_hp_coef, les_drum_tone_coef;
static float les_base_delay, les_dist_scale, les_center_d, les_wet;

static const float tap_sin[NMWL_TAPS]  = { -0.482f, 0.0f, 0.482f };
static const float tap_cos[NMWL_TAPS]  = {  0.876f, 1.0f, 0.876f };
static const float tap_gain[NMWL_TAPS] = {  0.22f, 0.56f, 0.22f };

static float clampf(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }
/* Choice parameters arrive as plain integers, not thousandths. */
static int qint(int v, int max) { return v < 0 ? 0 : (v > max ? max : v); }
static float blend(float seconds, float sr) { return 1.0f - vd_coef(seconds, sr); }

static float motor_blend(float base, float scale)
{
  float t = clampf(base * scale, 0.01f, 12.0f);
  return blend(t, nmwl_sr);
}

static void wah_clear(void)
{
  wah_svf.ic1 = wah_svf.ic2 = 0.0f;
  wah_formant.ic1 = wah_formant.ic2 = 0.0f;
  wah_lite_svf.ic1 = wah_lite_svf.ic2 = 0.0f;
  wah_phase = wah_env = wah_follow = wah_touch = wah_hold_cnt = 0.0f;
  wah_cut = 1000.0f;
  wah_q_sm = 5.0f;
  wah_lite_ready = 0.0f;
}

static void les_clear_now(void)
{
  int i;
  les_w = 0;
  les_horn_lp = les_drum_tone = 0.0f;
  les_horn.phase = les_drum.phase = 0.0f;
  les_horn.hz = les_drum.hz = 0.0f;
  les_horn.target_hz = les_drum.target_hz = 0.0f;
  les_horn.coef = les_drum.coef = 0.0f;
  les_wet = 0.0f;
  les_clear_pos = 0;
  les_clear_left = 0;
  for (i = 0; i < NMWL_ROTOR_SIZE; i++) les_hbuf[i] = les_dbuf[i] = 0.0f;
}

void nmwl_init(float sample_rate)
{
  nmwl_sr = sample_rate > 1000.0f ? sample_rate : 48000.0f;
  __atomic_store_n(&nmwl_gen, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&nmwl_reset_wah, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&nmwl_reset_les, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&nmwl_pedal, 500, __ATOMIC_RELEASE);
  vd_svf_set(&les_c, 800.0f, 0.7071f, nmwl_sr);
  les_horn_hp_coef = vd_coef(1.0f / (VD_TAU * 140.0f), nmwl_sr);
  les_drum_tone_coef = vd_coef(1.0f / (VD_TAU * 2600.0f), nmwl_sr);
  les_base_delay = 0.004f * nmwl_sr;
  les_dist_scale = nmwl_sr / NMWL_SOUND_C;
  les_center_d = vd_sqrt(NMWL_MIC_X * NMWL_MIC_X + NMWL_MIC_Y * NMWL_MIC_Y);
  wah_clear();
  les_clear_now();
}

void nmwl_set_pedal(int pos1000)
{
  int v = pos1000 < 0 ? 0 : (pos1000 > 1000 ? 1000 : pos1000);
  __atomic_store_n(&nmwl_pedal, v, __ATOMIC_RELEASE);
}

void nmwl_reset_request(void)
{
  __atomic_store_n(&nmwl_reset_wah, 1, __ATOMIC_RELEASE);
  __atomic_store_n(&nmwl_reset_les, 1, __ATOMIC_RELEASE);
}

void nmwl_prepare(const nmwl_params *p)
{
  nmwl_coeff *c = &nmwl_cur;
  float low_hz, high_hz, ramp;
  if (!p) return;

  __atomic_fetch_add(&nmwl_gen, 1, __ATOMIC_RELEASE);
  c->low_cpu = p->low_cpu ? 1 : 0;
  /* wah_on is the legacy footswitch; mode 0 is a real OFF choice. */
  c->wah_mode = p->wah_mode < 0 ? 0 : (p->wah_mode > 5 ? 5 : p->wah_mode);
  c->wah_on = (p->wah_on && c->wah_mode != 0) ? 1 : 0;
  c->wah_voicing = qint(p->wah_voicing, 2);
  c->wah_shape = qint(p->wah_shape, 3);
  c->wah_inc = clampf((float)p->wah_speed * 0.001f, 0.1f, 10.0f) / nmwl_sr;
  c->wah_depth = clampf((float)p->wah_depth * 0.001f, 0.0f, 1.0f);
  c->wah_q = clampf((float)p->wah_res * 0.001f, 0.5f, 16.0f);
  c->wah_low = clampf((float)p->wah_low * 0.001f, 80.0f, 4000.0f);
  high_hz = clampf((float)p->wah_high * 0.001f, c->wah_low + 50.0f, 12000.0f);
  c->wah_ratio = vd_log2(high_hz / c->wah_low);
  c->wah_att = blend(clampf((float)p->wah_attack * 0.000001f, 0.0005f, 0.5f), nmwl_sr);
  c->wah_rel = blend(clampf((float)p->wah_release * 0.000001f, 0.005f, 2.0f), nmwl_sr);
  c->wah_sens = clampf((float)p->wah_sensitivity * 0.001f, 0.0f, 1.0f);
  c->wah_hold = (float)(int)(clampf((float)p->wah_hold * 0.001f, 0.0f, 500.0f) * 0.001f * nmwl_sr);
  c->wah_drive = clampf((float)p->wah_drive * 0.001f, 0.0f, 1.0f);
  c->wah_mix = clampf((float)p->wah_mix * 0.001f, 0.0f, 1.0f);
  c->wah_smooth = blend(0.0025f, nmwl_sr);

  ramp = clampf((float)p->les_ramp * 0.001f, 0.05f, 10.0f) / 1.5f;
  c->les_on = (!c->low_cpu && p->les_on) ? 1 : 0;
  c->les_speed = qint(p->les_speed, 3);
  low_hz = c->les_speed == 3 ? 7.0f : (c->les_speed == 2 ? 3.2f : (c->les_speed == 1 ? 0.90f : 0.0f));
  c->les_hz_h = c->les_on ? low_hz : 0.0f;
  c->les_hz_d = c->les_on ? (c->les_speed == 3 ? 6.0f : (c->les_speed == 2 ? 2.8f : (c->les_speed == 1 ? 0.80f : 0.0f))) : 0.0f;
  c->les_horn_up = motor_blend(0.22f, ramp);
  c->les_horn_down = motor_blend(0.38f, ramp);
  c->les_horn_stop = motor_blend(0.55f, ramp);
  c->les_drum_up = motor_blend(1.10f, ramp);
  c->les_drum_down = motor_blend(0.65f, ramp);
  c->les_drum_stop = motor_blend(1.40f, ramp);
  c->les_wet_blend = blend(0.025f, nmwl_sr);
  c->les_balance = clampf((float)p->les_balance * 0.001f, 0.0f, 1.0f);
  c->les_depth = 0.12f + 0.88f * clampf((float)p->les_depth * 0.001f, 0.0f, 1.0f);
  c->les_drive = clampf((float)p->les_drive * 0.001f, 0.0f, 1.0f);
  __atomic_fetch_add(&nmwl_gen, 1, __ATOMIC_RELEASE);
}

static void nmwl_copy(nmwl_coeff *dst)
{
  int g1, g2;
  if (!dst) return;
  for (;;) {
    g1 = __atomic_load_n(&nmwl_gen, __ATOMIC_ACQUIRE);
    if (g1 & 1) continue;
    *dst = nmwl_cur;
    g2 = __atomic_load_n(&nmwl_gen, __ATOMIC_ACQUIRE);
    if (g1 == g2) return;
  }
}

/* Low-CPU wah: one block-rate SVF, no formant, pedal or LFO shapes. */
static void wah_lite(const nmwl_coeff *c, float *buf, int frames)
{
  float peak = 0.0f, db, u, hz, q;
  int i;
  for (i = 0; i < frames; i++) {
    float a = vd_absf(buf[i]);
    if (a > peak) peak = a;
  }
  db = 3.0103f * vd_log2(peak + 1.0e-7f);
  u = clampf((db - (-54.0f + 24.0f * c->wah_sens)) / 42.0f, 0.0f, 1.0f);
  hz = 160.0f + 3200.0f * u;
  q = 3.0f + 6.0f * c->wah_sens;
  vd_svf_set(&wah_lite_coef, hz, q, nmwl_sr);
  for (i = 0; i < frames; i++) {
    vd_svf_out o = vd_svf_tick(&wah_lite_svf, &wah_lite_coef, buf[i]);
    float wet = o.bp * (1.1f + 1.5f * c->wah_depth);
    buf[i] = buf[i] * (1.0f - 0.40f * c->wah_depth) + wet * c->wah_depth;
  }
}

void nmwl_process_wah(float *buf, int frames)
{
  nmwl_coeff c;
  int i;
  vd_svf_out wo, fo;

  if (!buf || frames <= 0) return;
  if (__atomic_exchange_n(&nmwl_reset_wah, 0, __ATOMIC_ACQ_REL)) wah_clear();
  nmwl_copy(&c);
  if (!c.wah_on || c.wah_depth <= 0.0f) return;
  if (c.low_cpu) {
    wah_lite(&c, buf, frames);
    return;
  }

  for (i = 0; i < frames; i++) {
    float x = buf[i], a = vd_absf(x);
    float pos, p, cut_t, q, bp, lp, wet;
    int mode = c.wah_mode;

    if (mode == 1 || mode == 4) {
      float s;
      wah_phase += c.wah_inc * (mode == 4 ? 1.7f : 1.0f);
      if (wah_phase >= 1.0f) wah_phase -= 1.0f;
      if (c.wah_shape == 1) s = 1.0f - vd_absf(2.0f * wah_phase - 1.0f);
      else if (c.wah_shape == 2) s = wah_phase;
      else if (c.wah_shape == 3) s = wah_phase < 0.5f ? 0.0f : 1.0f;
      else s = 0.5f + 0.5f * vd_sin(wah_phase);
      pos = 0.5f + (s - 0.5f) * c.wah_depth;
    } else if (mode == 2 || mode == 3) {
      float db, u;
      wah_env += (a - wah_env) * (a > wah_env ? c.wah_att : c.wah_rel);
      db = 3.0103f * vd_log2(wah_env + 1.0e-7f);
      u = clampf((db - (-54.0f + 24.0f * c.wah_sens)) / 42.0f, 0.0f, 1.0f);
      if (mode == 2) {
        if (u > wah_follow) {
          wah_follow += (u - wah_follow) * c.wah_att;
          wah_hold_cnt = c.wah_hold;
        } else if (wah_hold_cnt > 0.0f) wah_hold_cnt -= 1.0f;
        else wah_follow += (u - wah_follow) * c.wah_rel;
        pos = 0.06f + 0.94f * wah_follow;
      } else {
        if (!wah_env && u > 0.30f && u > wah_follow + 0.10f) {
          wah_touch = 1.0f;
          wah_env = 1.0f;
        }
        if (u < 0.12f) wah_env = 0.0f;
        wah_follow += (u - wah_follow) * c.wah_rel;
        wah_touch += (0.0f - wah_touch) * c.wah_rel;
        pos = 0.06f + 0.94f * wah_touch;
      }
    } else if (mode == 5) {
      float target = (float)__atomic_load_n(&nmwl_pedal, __ATOMIC_ACQUIRE) * 0.001f;
      wah_follow += (target - wah_follow) * c.wah_att;
      pos = wah_follow;
    } else {
      pos = 0.5f;
      wah_phase = wah_env = wah_follow = wah_touch = wah_hold_cnt = 0.0f;
    }
    pos = clampf(pos, 0.0f, 1.0f);

    if (c.wah_voicing == 0) p = pos * pos * (3.0f - 2.0f * pos);
    else if (c.wah_voicing == 2) p = pos * (0.6f + 0.4f * pos);
    else p = pos;
    cut_t = clampf(c.wah_low * vd_exp2(p * c.wah_ratio), 40.0f, nmwl_sr * 0.45f);
    q = clampf(c.wah_q * (c.wah_voicing == 1 ? (0.85f + 0.25f * pos)
                                             : (1.5f - 0.7f * pos)), 0.6f, 18.0f);
    wah_cut += (cut_t - wah_cut) * c.wah_smooth;
    wah_q_sm += (q - wah_q_sm) * c.wah_smooth;

    wo = vd_svf_run(&wah_svf, x, wah_cut, wah_q_sm, nmwl_sr);
    bp = wo.bp / wah_q_sm;
    lp = wo.lp / wah_q_sm;
    if (mode == 4) {
      float f2 = clampf(wah_cut * 1.8f + 120.0f, 40.0f, nmwl_sr * 0.45f);
      float q2 = vd_maxf(wah_q_sm * 0.7f, 0.6f);
      fo = vd_svf_run(&wah_formant, x, f2, q2, nmwl_sr);
      wet = bp * (1.35f + 0.55f * p) + (fo.bp / q2) * 0.75f;
    } else {
      wet = bp * (c.wah_voicing == 1 ? (1.15f + 0.65f * p) : (1.5f + 0.8f * p));
      wet += lp * (c.wah_voicing == 1 ? 0.30f : 0.12f);
    }
    x = x * (1.0f - c.wah_mix) + wet * c.wah_mix;
    x = vd_tanh(x * (1.0f + 5.0f * c.wah_drive));
    buf[i] = x;
  }
}

/* Fractional read from a rotor delay line. */
static float rotor_line(const float *buf, float back)
{
  int base, r;
  float frac, a, b;
  if (back < 0.0f) back = 0.0f;
  if (back > (float)NMWL_ROTOR_SIZE - 2.0f) back = (float)NMWL_ROTOR_SIZE - 2.0f;
  base = (int)back;
  frac = back - (float)base;
  r = les_w - base;
  while (r < 0) r += NMWL_ROTOR_SIZE;
  while (r >= NMWL_ROTOR_SIZE) r -= NMWL_ROTOR_SIZE;
  b = buf[r];
  r--; if (r < 0) r += NMWL_ROTOR_SIZE;
  a = buf[r];
  return a * frac + b * (1.0f - frac);
}

static void motor_set(nmwl_rotor *q, float target,
                      float up, float down, float stop)
{
  q->target_hz = target;
  if (target <= 0.0001f) q->coef = stop;
  else if (target > q->hz + 0.001f) q->coef = up;
  else if (target < q->hz - 0.001f) q->coef = down;
  else q->coef = up;
}

static void motor_tick(nmwl_rotor *q)
{
  q->hz += (q->target_hz - q->hz) * q->coef;
  if (q->target_hz <= 0.0001f && q->hz < 0.002f) q->hz = 0.0f;
  if (q->hz < 0.0f) q->hz = 0.0f;
  q->phase += q->hz / nmwl_sr;
  if (q->phase >= 1.0f) q->phase -= 1.0f;
}

static float rotor_read(const float *buf, float phase, float radius, float mic_x, float depth)
{
  float s = vd_sin(phase), c = vd_sin(phase + 0.25f), out = 0.0f;
  int k;
  for (k = 0; k < NMWL_TAPS; k++) {
    float ts = s * tap_cos[k] + c * tap_sin[k];
    float tc = c * tap_cos[k] - s * tap_sin[k];
    float dx = mic_x - radius * tc;
    float dy = NMWL_MIC_Y - radius * ts;
    float d = vd_sqrt(dx * dx + dy * dy), path, tap, dot, dir;
    if (d < 0.001f) d = 0.001f;
    path = (d - les_center_d) * les_dist_scale * depth;
    tap = rotor_line(buf, les_base_delay + path);
    dot = (c * dx + s * dy) / d;
    dir = 0.50f + 0.50f * dot;
    if (dir < 0.08f) dir = 0.08f;
    out += tap * tap_gain[k] * dir * (les_center_d / d);
  }
  return out;
}

void nmwl_process_leslie(float *left, float *right, int frames)
{
  nmwl_coeff c;
  int i;

  if (!left || !right || frames <= 0) return;
  if (__atomic_exchange_n(&nmwl_reset_les, 0, __ATOMIC_ACQ_REL)) {
    les_wet = 0.0f;
    les_horn.hz = les_drum.hz = 0.0f;
    les_horn.phase = les_drum.phase = 0.0f;
    les_clear_pos = 0;
    les_clear_left = NMWL_ROTOR_SIZE;
  }
  nmwl_copy(&c);

  if (les_clear_left > 0) {
    int k = les_clear_left < 512 ? les_clear_left : 512;
    int j;
    for (j = 0; j < k; j++) {
      int p = les_clear_pos + j;
      if (p >= NMWL_ROTOR_SIZE) p -= NMWL_ROTOR_SIZE;
      les_hbuf[p] = 0.0f;
      les_dbuf[p] = 0.0f;
    }
    les_clear_pos += k;
    if (les_clear_pos >= NMWL_ROTOR_SIZE) les_clear_pos -= NMWL_ROTOR_SIZE;
    les_clear_left -= k;
    les_wet = 0.0f;
  }

  if (c.low_cpu || (!c.les_on && les_wet <= 0.0005f && les_clear_left <= 0)) {
    for (i = 0; i < frames; i++) right[i] = left[i];
    return;
  }

  motor_set(&les_horn, c.les_on ? c.les_hz_h : 0.0f,
            c.les_horn_up, c.les_horn_down, c.les_horn_stop);
  motor_set(&les_drum, c.les_on ? c.les_hz_d : 0.0f,
            c.les_drum_up, c.les_drum_down, c.les_drum_stop);
  for (i = 0; i < frames; i++) {
    float x = left[i], l, r;
    vd_svf_out co;
    float horn_gain = 0.55f + 0.90f * c.les_balance;
    float drum_gain = 0.55f + 0.90f * (1.0f - c.les_balance);
    float horn, drum, lpn, hl, hr, bl, br, wet_l, wet_r;
    float active = (c.les_on && les_clear_left <= 0) ? 1.0f : 0.0f;

    motor_tick(&les_horn);
    motor_tick(&les_drum);

    if (!active && les_wet <= 0.0005f) {
      left[i] = right[i] = x;
      continue;
    }

    co = vd_svf_tick(&les_svf, &les_c, x);
    lpn = les_horn_lp + (co.hp - les_horn_lp) * les_horn_hp_coef;
    horn = co.hp - lpn;
    les_horn_lp = lpn;
    les_drum_tone += (co.lp - les_drum_tone) * les_drum_tone_coef;
    drum = les_drum_tone;
    if (c.les_drive > 0.0f) horn = vd_tanh(horn * (1.0f + 5.0f * c.les_drive));

    les_hbuf[les_w] = horn;
    les_dbuf[les_w] = drum;
    les_w++;
    if (les_w >= NMWL_ROTOR_SIZE) les_w = 0;

    hl = rotor_read(les_hbuf, les_horn.phase, NMWL_HORN_R, -NMWL_MIC_X, c.les_depth) * horn_gain;
    hr = rotor_read(les_hbuf, les_horn.phase, NMWL_HORN_R,  NMWL_MIC_X, c.les_depth) * horn_gain;
    bl = rotor_read(les_dbuf, les_drum.phase, NMWL_DRUM_R, -NMWL_MIC_X, c.les_depth) * drum_gain;
    br = rotor_read(les_dbuf, les_drum.phase, NMWL_DRUM_R,  NMWL_MIC_X, c.les_depth) * drum_gain;

    wet_l = (hl + bl) * 0.90f + x * 0.045f;
    wet_r = (hr + br) * 0.90f + x * 0.045f;
    les_wet += (active - les_wet) * c.les_wet_blend;
    if (les_wet > 1.0f) les_wet = 1.0f;
    l = x + (wet_l - x) * les_wet;
    r = x + (wet_r - x) * les_wet;
    left[i] = l;
    right[i] = r;
  }
}
