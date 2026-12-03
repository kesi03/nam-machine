/* SPDX-License-Identifier: Apache-2.0 */
/*
 * A deliberately small Karplus-Strong source for guitar, bass, 12-string,
 * mandolin and a deep rockabilly upright bass. Normal bass is transposed an
 * octave below the played keys; both basses use darker, thicker loops with a
 * long pitch-scaled release so low notes ring instead of sounding clipped short.
 * Electric bass layers three slightly detuned unisons into one static delay-line
 * bank for a fuller, more-string-like low end without adding subharmonics.
 * Slap adds a percussive snap to both basses. Upright notes can also trigger a
 * short filtered-noise body knock through three low resonators (90 / 180 / 350 Hz)
 * before the pickup taps. Upright is voiced as a body / fingerboard microphone;
 * electric bass keeps a magnetic pickup voice.
 * The mixing output is read from three pickup taps along the same delay line
 * (bridge / middle / neck), coloured by a tiny four-mode body resonator and a
 * resonant pickup voice (single coil / P90 / humbucker / hot humbucker), so
 * pickup position, body and pickup colour the harmonics before the NAM/IR chain.
 * There is no amp or cab modelling here.
 *
 * Control flow publishes a thirteen-value snapshot behind a seqlock. Audio owns
 * the delay lines, copies the snapshot once per block and never logs, waits
 * or touches media. Two slightly detuned strings are mixed for every note;
 * Electric Bass adds a third unison for a fuller low end. 12-string and
 * mandolin modes make the second string an octave higher.
 */
#include "guitar.h"
#include "vibe_dsp.h"

#define NG_VOICES  8
#define NG_STRINGS 3
#define NG_MAX_DELAY 4096
#define NG_MIN_NOTE 21
#define NG_MAX_NOTE 96

/* Fractions along the string, measured from the bridge end of the loop. */
#define NG_TAP_BRIDGE 0.10f
#define NG_TAP_MIDDLE 0.40f
#define NG_TAP_NECK   0.70f

/* Four resonant body modes. The weights are deliberately modest: the body
 * colours the string, it does not replace it. */
#define NG_BODY_MODES 4
#define NG_BODY_Q     3.0f

/* Reference low note for the pitch-scaled bass release. A held A1 keeps about
 * half its envelope after 0.30 s (electric) or 0.58 s (upright); higher notes
 * scale down so the tail never eats the next phrase or fills every voice. */
#define NG_BASS_REF_HZ  55.0f
#define NG_REL_MIN_S    0.08f
#define NG_REL_MAX_S    0.70f

/* A gentle post-pickup low shelf gives both basses more weight without a new
 * DAW parameter or a subharmonic. Electric bass gets a little extra body to
 * match its third string. One static one-pole per instance. */
#define NG_LOW_SHELF_HZ 110.0f
#define NG_LOW_SHELF_GAIN 0.34f
#define NG_LOW_SHELF_GAIN_BASS 0.42f

/* An Upright Bass is heard through a body / fingerboard microphone in these
 * presets, not a magnetic pickup: no metal peak, warmer cable roll-off and
 * more of the wooden shell. Electric Bass keeps its magnetic pickup voice. */
enum {
  NG_PICKUP_MODE_MAGNETIC = 0,
  NG_PICKUP_MODE_BASS,
  NG_PICKUP_MODE_MIC
};

/* Upright body knock. The velocity gate is 100/127 in the queue's thousandths.
 * Everything below is static and audio-owned; no host or libc calls. */
#define NG_SLAP_RESONATORS 3
#define NG_SLAP_VEL_GATE   787

typedef struct {
  float line[NG_MAX_DELAY];
  float frac, pos, lp, damp, mix;
  int len;
} ng_string;

typedef struct {
  ng_string str[NG_STRINGS];
  float env, level, rel;
  int note, gate;
} ng_voice;

/* One audio-owned transient generator for upright notes. The noise band-pass
 * and the three knock resonators keep their state only while the burst lasts. */
typedef struct {
  vd_noise rng;
  vd_svf noise;
  vd_svf_c noise_c;
  vd_svf res[NG_SLAP_RESONATORS];
  vd_svf_c res_c[NG_SLAP_RESONATORS];
  float env, decay, amp;
  int active, tone;
} ng_slap;

static float ng_sr = 48000.0f;
static float ng_attack, ng_release, ng_release_slap, ng_release_upright;
static int ng_gen;                       /* even = stable published snapshot */
static nam_guitar_params ng_params = {
  NAM_GUITAR_TYPE_GUITAR, 1, 700, 650, 1000, NAM_BASS_STYLE_THUMB,
  NAM_PICKUP_BRIDGE_MIDDLE, NAM_PICKUP_VOICE_SINGLE, 1000, 0,
  1, NAM_BODY_ELECTRIC, 200,
  1, 200, 250, NAM_SLAP_TONE_WARM
};
static int ng_reset_req;
static ng_voice ng_voices[NG_VOICES];     /* audio flow only */
static float ng_dc, ng_dc_prev;           /* audio flow only */
static float ng_low_lp, ng_low_a;         /* audio-only bass low shelf */
static int ng_low_ready;
static ng_slap ng_slap_state;             /* audio flow only */

/* Audio-only filter state for the resonant pickup voice, tone and humbucker
 * blend. Coefficient recalculation happens when a voice/tone index changes. */
static float ng_tone_lp, ng_hb_lp, ng_pickup_lp;
static int ng_tone_ready, ng_hb_ready, ng_tone_idx, ng_hb_last;
static int ng_pickup_mode_last;
static float ng_tone_a, ng_hb_a, ng_pickup_lp_a, ng_pickup_trim;
static vd_svf ng_pickup_svf;
static vd_svf_c ng_pickup_res;
static int ng_pickup_voice_last;

/* Audio-only band-pass bank for body resonance. Coefficients change only when
 * the mode changes; z1/z2 are per-filter state, never touched by control flow. */
static float ng_body_b0[NG_BODY_MODES], ng_body_b1[NG_BODY_MODES], ng_body_b2[NG_BODY_MODES];
static float ng_body_a1[NG_BODY_MODES], ng_body_a2[NG_BODY_MODES];
static float ng_body_z1[NG_BODY_MODES], ng_body_z2[NG_BODY_MODES];
static int ng_body_mode, ng_body_ready, ng_body_low;

static const float PICK_POS[3] = { 0.18f, 0.45f, 0.72f }; /* bridge / middle / neck */

/* Resonance peak, cable low-pass and output trim for each pickup voice. The
 * hot humbucker keeps the darkest peak and adds +3 dB to compensate. */
static const float PICKUP_RES_HZ[NAM_PICKUP_VOICE_COUNT] = { 3500.0f, 2800.0f, 2200.0f, 2000.0f };
static const float PICKUP_LP_HZ[NAM_PICKUP_VOICE_COUNT]  = { 7000.0f, 6000.0f, 5000.0f, 4500.0f };
static const float PICKUP_TRIM[NAM_PICKUP_VOICE_COUNT]   = { 1.0f, 1.0f, 1.0f, 1.4142f };

/* Body knock: a 150-600 Hz wooden band with three low shell modes. Tight moves
 * the noise up and shortens the burst; Warm keeps it broad and woody. */
static const float SLAP_RES_HZ[2][NG_SLAP_RESONATORS] = {
  { 90.0f, 180.0f, 350.0f },    /* Upright fingerboard / shell */
  { 140.0f, 300.0f, 620.0f }   /* Electric bass roundwound pop */
};
static const float SLAP_NOISE_HZ[2][NAM_SLAP_TONE_COUNT] = {
  { 220.0f, 340.0f, 520.0f },
  { 320.0f, 520.0f, 760.0f }
};
static const float SLAP_NOISE_Q[NAM_SLAP_TONE_COUNT]  = { 1.2f, 1.7f, 2.3f };
static const float SLAP_DECAY_S[NAM_SLAP_TONE_COUNT]  = { 0.014f, 0.010f, 0.006f };
static const float SLAP_RES_W[NG_SLAP_RESONATORS][NAM_SLAP_TONE_COUNT] = {
  { 0.55f, 0.35f, 0.15f },
  { 0.35f, 0.40f, 0.35f },
  { 0.10f, 0.25f, 0.50f }
};

static void ng_slap_clear(void)
{
  int k;
  ng_slap_state.active = 0;
  ng_slap_state.env = 0.0f;
  ng_slap_state.amp = 0.0f;
  ng_slap_state.noise.ic1 = ng_slap_state.noise.ic2 = 0.0f;
  for (k = 0; k < NG_SLAP_RESONATORS; k++)
    ng_slap_state.res[k].ic1 = ng_slap_state.res[k].ic2 = 0.0f;
}

void nam_guitar_init(float sample_rate)
{
  int i, s, k;
  ng_sr = sample_rate > 1000.0f ? sample_rate : 48000.0f;
  ng_attack = 1.0f - vd_coef(0.001f, ng_sr);
  ng_release = vd_coef(0.12f, ng_sr);
  ng_release_slap = vd_coef(0.055f, ng_sr);
  ng_release_upright = vd_coef(0.16f, ng_sr);
  ng_hb_a = 1.0f - vd_coef(0.15915494f / 2200.0f, ng_sr);
  ng_low_a = 1.0f - vd_coef(0.15915494f / NG_LOW_SHELF_HZ, ng_sr);
  ng_low_lp = 0.0f;
  ng_low_ready = 0;
  ng_gen = 0;
  ng_reset_req = 0;
  ng_dc = ng_dc_prev = 0.0f;
  ng_tone_lp = ng_hb_lp = ng_pickup_lp = 0.0f;
  ng_tone_ready = ng_hb_ready = 0;
  ng_tone_idx = ng_hb_last = ng_pickup_voice_last = ng_pickup_mode_last = -1;
  ng_pickup_svf.ic1 = ng_pickup_svf.ic2 = 0.0f;
  vd_svf_set(&ng_pickup_res, PICKUP_RES_HZ[NAM_PICKUP_VOICE_SINGLE], 2.0f, ng_sr);
  ng_pickup_lp_a = 1.0f - vd_coef(0.15915494f /
                                  PICKUP_LP_HZ[NAM_PICKUP_VOICE_SINGLE], ng_sr);
  ng_pickup_trim = PICKUP_TRIM[NAM_PICKUP_VOICE_SINGLE];
  ng_body_mode = -1;
  ng_body_ready = 0;
  ng_body_low = -1;
  for (k = 0; k < NG_BODY_MODES; k++) ng_body_z1[k] = ng_body_z2[k] = 0.0f;
  ng_slap_state.rng.s = 0x9E3779B9u;
  vd_svf_set(&ng_slap_state.noise_c, SLAP_NOISE_HZ[0][NAM_SLAP_TONE_WARM],
             SLAP_NOISE_Q[NAM_SLAP_TONE_WARM], ng_sr);
  for (k = 0; k < NG_SLAP_RESONATORS; k++)
    vd_svf_set(&ng_slap_state.res_c[k], SLAP_RES_HZ[0][k], 3.5f, ng_sr);
  ng_slap_clear();
  for (i = 0; i < NG_VOICES; i++) {
    ng_voices[i].note = -1;
    ng_voices[i].gate = 0;
    ng_voices[i].env = 0.0f;
    ng_voices[i].level = 0.0f;
    ng_voices[i].rel = ng_release;
    for (s = 0; s < NG_STRINGS; s++) {
      ng_voices[i].str[s].len = 1;
      ng_voices[i].str[s].frac = 0.0f;
      ng_voices[i].str[s].pos = 0.0f;
      ng_voices[i].str[s].lp = 0.0f;
      ng_voices[i].str[s].mix = 0.0f;
    }
  }
}

void nam_guitar_prepare(const nam_guitar_params *p)
{
  if (!p) return;
  __atomic_fetch_add(&ng_gen, 1, __ATOMIC_RELEASE);
  ng_params.type = vd_clamp(p->type, 0, NAM_GUITAR_TYPE_COUNT - 1);
  ng_params.pick = vd_clamp(p->pick, 0, 2);
  ng_params.damping = vd_clamp(p->damping, 0, 1000);
  ng_params.brightness = vd_clamp(p->brightness, 0, 1000);
  ng_params.level = vd_clamp(p->level, 0, 2000);
  ng_params.style = vd_clamp(p->style, 0, NAM_BASS_STYLE_COUNT - 1);
  ng_params.pickup = vd_clamp(p->pickup, 0, NAM_PICKUP_MODE_COUNT - 1);
  ng_params.voice = vd_clamp(p->voice, 0, NAM_PICKUP_VOICE_COUNT - 1);
  ng_params.tone = vd_clamp(p->tone, 0, 1000);
  ng_params.humbucker = p->humbucker ? 1 : 0;
  ng_params.body_on = p->body_on ? 1 : 0;
  ng_params.body_type = vd_clamp(p->body_type, 0, NAM_BODY_TYPE_COUNT - 1);
  ng_params.body_mix = vd_clamp(p->body_mix, 0, 1000);
  ng_params.slap_on = p->slap_on ? 1 : 0;
  ng_params.slap_probability = vd_clamp(p->slap_probability, 0, 1000);
  ng_params.slap_level = vd_clamp(p->slap_level, 0, 1000);
  ng_params.slap_tone = vd_clamp(p->slap_tone, 0, NAM_SLAP_TONE_COUNT - 1);
  __atomic_fetch_add(&ng_gen, 1, __ATOMIC_RELEASE);
}

void nam_guitar_copy(nam_guitar_params *dst)
{
  int g1, g2;
  if (!dst) return;
  for (;;) {
    g1 = __atomic_load_n(&ng_gen, __ATOMIC_ACQUIRE);
    if (g1 & 1) continue;
    *dst = ng_params;
    g2 = __atomic_load_n(&ng_gen, __ATOMIC_ACQUIRE);
    if (g1 == g2) return;
  }
}

void nam_guitar_reset(void)
{
  __atomic_store_n(&ng_reset_req, 1, __ATOMIC_RELEASE);
}

/* A short, shaped noise burst: the exciter is noise * envelope, not bare
 * white noise. vd_noise_next() is xorshift and costs no host calls. */
static float pick_noise(vd_noise *rng, float env)
{
  return vd_noise_next(rng) * env;
}

/* A hard note sometimes strikes the fingerboard and wakes the wooden shell;
 * on electric bass the same controls give a roundwound pop. Probability is in
 * thousandths; the velocity gate is 100/127. */
static void slap_trigger(const nam_guitar_params *p, int vel)
{
  int tone, k, electric;
  if (!p->slap_on) return;
  electric = p->type == NAM_GUITAR_TYPE_BASS;
  if (!electric && p->type != NAM_GUITAR_TYPE_UPRIGHT) return;
  if (p->slap_probability <= 0 || p->slap_level <= 0) return;
  if (vel <= NG_SLAP_VEL_GATE) return;
  if ((int)(vd_rand() % 1000u) >= p->slap_probability) return;

  tone = vd_clamp(p->slap_tone, 0, NAM_SLAP_TONE_COUNT - 1);
  vd_svf_set(&ng_slap_state.noise_c, SLAP_NOISE_HZ[electric][tone],
             SLAP_NOISE_Q[tone], ng_sr);
  for (k = 0; k < NG_SLAP_RESONATORS; k++)
    vd_svf_set(&ng_slap_state.res_c[k], SLAP_RES_HZ[electric][k], 3.5f, ng_sr);
  for (k = 0; k < NG_SLAP_RESONATORS; k++)
    ng_slap_state.res[k].ic1 = ng_slap_state.res[k].ic2 = 0.0f;
  ng_slap_state.noise.ic1 = ng_slap_state.noise.ic2 = 0.0f;
  ng_slap_state.tone = tone;
  ng_slap_state.env = 1.0f;
  ng_slap_state.decay = vd_coef(SLAP_DECAY_S[tone], ng_sr);
  ng_slap_state.amp = (float)p->slap_level * 0.001f * (float)vel * 0.001f *
                      (electric ? 0.65f : 1.0f);
  ng_slap_state.rng.s = vd_rand() ^ ((uint32_t)vel * 2654435769u) ^ 0xA5A5A5A5u;
  if (!ng_slap_state.rng.s) ng_slap_state.rng.s = 0x9E3779B9u;
  ng_slap_state.active = 1;
}

/* The burst is added before pickup simulation, so the virtual pickups and the
 * rest of the rig colour it with the played string. */
static float slap_tick(void)
{
  ng_slap *s = &ng_slap_state;
  float in, body = 0.0f, out;
  int k;

  if (!s->active) return 0.0f;
  in = vd_noise_next(&s->rng) * s->env * s->amp;
  out = vd_svf_tick(&s->noise, &s->noise_c, in).bp;
  for (k = 0; k < NG_SLAP_RESONATORS; k++) {
    out += SLAP_RES_W[k][s->tone] * vd_svf_tick(&s->res[k], &s->res_c[k], in).bp;
    body += SLAP_RES_W[k][s->tone];
  }
  out = out * 0.55f / (0.45f + body);
  s->env *= s->decay;
  if (s->env < 1.0e-4f) ng_slap_clear();
  return out;
}

/* Bass loops hold their energy longer. Slap keeps a shorter snap; the upright
 * finger loop is the longest so a double bass note rings well past the gate. */
static float damping_coef(int damping, int type, int style)
{
  float x = (float)damping * 0.001f, d, hi;
  int low = type == NAM_GUITAR_TYPE_BASS || type == NAM_GUITAR_TYPE_UPRIGHT;
  if (x < 0.45f) d = 0.98f + (0.992f - 0.98f) * (x / 0.45f);
  else if (x < 0.75f) d = 0.992f + (0.994f - 0.992f) * ((x - 0.45f) / 0.30f);
  else d = 0.994f + (0.996f - 0.994f) * ((x - 0.75f) / 0.25f);
  hi = 0.997f;
  if (low) {
    if (style == NAM_BASS_STYLE_SLAP)
      d -= type == NAM_GUITAR_TYPE_UPRIGHT ? 0.006f : 0.004f;
    else if (style == NAM_BASS_STYLE_UPRIGHT) d += 0.0006f;
    else if (style == NAM_BASS_STYLE_THUMB) d += 0.0004f;
    else d += 0.0008f;
    d += 0.0020f;
    hi = 0.9982f;
  } else if (type == NAM_GUITAR_TYPE_MANDOLIN) d -= 0.002f;
  return vd_clamp(d, 0.970f, hi);
}

static float note_hz(int note, int type)
{
  int n = note;
  /* Bass and upright are heard an octave below the keys that play them. */
  if (type == NAM_GUITAR_TYPE_BASS || type == NAM_GUITAR_TYPE_UPRIGHT) n -= 12;
  n = vd_clamp(n, NG_MIN_NOTE, NG_MAX_NOTE);
  return vd_mtof((float)n);
}

static void pluck(ng_string *s, float freq, const nam_guitar_params *p, vd_noise *rng)
{
  float delay = ng_sr / (freq > 20.0f ? freq : 20.0f);
  float pick, bright, mean = 0.0f, lp = 0.0f;
  int low = p->type == NAM_GUITAR_TYPE_BASS || p->type == NAM_GUITAR_TYPE_UPRIGHT;
  int upright = p->type == NAM_GUITAR_TYPE_UPRIGHT;
  int slap = low && p->style == NAM_BASS_STYLE_SLAP;
  int thumb = p->type == NAM_GUITAR_TYPE_BASS && p->style == NAM_BASS_STYLE_THUMB;
  int idx, i, k, burst;

  if (delay > NG_MAX_DELAY - 2.0f) delay = NG_MAX_DELAY - 2.0f;
  if (delay < 4.0f) delay = 4.0f;
  s->len = (int)delay;
  s->frac = delay - (float)s->len;
  s->pos = 0.0f;
  s->lp = 0.0f;
  s->damp = damping_coef(p->damping, p->type, p->style);

  bright = (float)p->brightness * 0.001f;
  /* Pluck contact: slap hits close to the bridge for a hard snap; the upright
   * finger style is broad and neck-side; thumb bass is round and controlled. */
  if (slap) pick = 0.32f + 0.06f * (float)p->pick;
  else if (upright) pick = 0.55f + 0.08f * (float)p->pick;
  else if (thumb) pick = 0.55f + 0.08f * (float)p->pick;
  else if (low) pick = 0.45f + 0.10f * (float)p->pick;
  else pick = PICK_POS[p->pick];

  /* A shaped burst centred on the contact point. Slap keeps the bright
   * triangular snap; the other bass styles use a broader, darker body so the
   * fundamental and low mids carry a thicker string. */
  idx = (int)(pick * (float)s->len);
  if (idx < 0) idx = 0;
  if (idx >= s->len) idx = s->len - 1;
  for (i = 0; i < s->len; i++) {
    float u = (float)(i + 1) / ((float)s->len + 1.0f);
    float tri = u < pick ? u / pick : (1.0f - u) / (1.0f - pick);
    tri = vd_clamp(tri, 0.0f, 1.0f);
    if (low) {
      float shape, a, gain;
      if (slap) {
        shape = 0.20f + 0.80f * tri * (0.75f + 0.25f * bright);
        a = 0.34f + 0.20f * bright;
        gain = 2.3f;
      } else if (upright) {
        shape = 0.63f + 0.37f * tri * (0.7f + 0.3f * bright);
        a = 0.07f + 0.06f * bright;
        gain = 3.4f;
      } else if (thumb) {
        shape = 0.55f + 0.45f * tri;
        a = 0.07f + 0.05f * bright;
        gain = 2.9f;
      } else {
        shape = 0.42f + 0.58f * tri * (0.8f + 0.2f * bright);
        a = 0.14f + 0.09f * bright;
        gain = 2.2f;
      }
      lp += a * (pick_noise(rng, shape) * 0.7f - lp);
      s->line[i] = lp * gain;
    } else {
      float shape = 0.18f + 0.82f * tri * (0.7f + 0.3f * bright);
      s->line[i] = pick_noise(rng, shape) * 0.7f;
    }
  }

  /* Plucked strings get a short pick transient; basses get one only in slap
   * mode, where it is the rockabilly "pop" rather than a pick click. */
  if (!low || slap) {
    burst = s->len / 8;
    if (burst > 24) burst = 24;
    if (burst < 2) burst = 2;
    for (k = 0; k < burst; k++) {
      float e = 1.0f - (float)k / (float)burst;
      int at = idx + k;
      float amp = slap ? (upright ? 1.15f : 0.85f) : 0.45f;
      if (at >= s->len) at -= s->len;
      s->line[at] += pick_noise(rng, e * e) * amp;
    }
  }

  /* Centre the burst so a pluck injects no DC step. */
  for (i = 0; i < s->len; i++) mean += s->line[i];
  mean /= (float)s->len;
  for (i = 0; i < s->len; i++) s->line[i] -= mean;
}

/* Pickup taps are read from the circulating string, not from a separate
 * filter. A small interpolation keeps the moving read pointer smooth. */
static inline float string_tap(const ng_string *s, float u)
{
  float q = s->pos + u * (float)s->len, f;
  int base = (int)q, i0, i1;
  f = q - (float)base;
  i0 = base % s->len;
  if (i0 < 0) i0 += s->len;
  i1 = i0 + 1;
  if (i1 >= s->len) i1 = 0;
  return s->line[i0] * (1.0f - f) + s->line[i1] * f;
}

static inline float string_tick(ng_string *s, float bright_a,
                                float gb, float gm, float gn)
{
  int p0 = (int)s->pos, p1 = p0 + 1;
  float y, f, d, out;
  if (p1 >= s->len) p1 = 0;
  y = s->line[p0] * (1.0f - s->frac) + s->line[p1] * s->frac;
  f = s->lp + bright_a * (y - s->lp);
  s->lp = f;
  if (vd_absf(f) < 1.0e-7f) f = 0.0f;   /* flush denormals in the feedback loop */

  /* Read the pickups before the loop writes this sample back. */
  out = string_tap(s, NG_TAP_BRIDGE) * gb +
        string_tap(s, NG_TAP_MIDDLE) * gm +
        string_tap(s, NG_TAP_NECK) * gn;

  d = s->damp;
  s->line[p0] = f * d;
  s->pos = (float)p1;
  return out;
}

static void pickup_gains(int mode, float *b, float *m, float *n)
{
  *b = *m = *n = 0.0f;
  switch (mode) {
    case NAM_PICKUP_BRIDGE:        *b = 1.0f; break;
    case NAM_PICKUP_BRIDGE_MIDDLE: *b = *m = 0.5f; break;
    case NAM_PICKUP_MIDDLE:        *m = 1.0f; break;
    case NAM_PICKUP_MIDDLE_NECK:   *m = *n = 0.5f; break;
    case NAM_PICKUP_NECK:          *n = 1.0f; break;
    default:                       *b = *m = *n = 1.0f / 3.0f; break;
  }
}

/* Four constant-skirt band-pass modes. vd_sin() takes turns, so f/sr is the
 * phase and +0.25 turns gives the cosine. Coefficients are rebuilt only when
 * the mode changes, never per sample. */
static void body_set_coeffs(int mode, int low)
{
  static const float FREQ[2][NAM_BODY_TYPE_COUNT][NG_BODY_MODES] = {
    {
      { 120.0f, 250.0f, 500.0f, 1000.0f },  /* Electric */
      { 150.0f, 300.0f, 650.0f, 1200.0f },  /* Semi-Hollow */
      { 100.0f, 220.0f, 450.0f, 900.0f }    /* Acoustic */
    },
    {
      { 65.0f, 120.0f, 240.0f, 480.0f },    /* Electric bass */
      { 70.0f, 130.0f, 270.0f, 540.0f },    /* Semi-Hollow bass */
      { 55.0f, 110.0f, 220.0f, 440.0f }     /* Upright / Acoustic bass */
    }
  };
  int k;
  if (mode < 0 || mode >= NAM_BODY_TYPE_COUNT) mode = NAM_BODY_ELECTRIC;
  if (low) low = 1;
  ng_body_mode = mode;
  ng_body_low = low;
  for (k = 0; k < NG_BODY_MODES; k++) {
    float f = FREQ[low][mode][k], phase, sn, cs, alpha, a0;
    if (f > ng_sr * 0.45f) f = ng_sr * 0.45f;
    phase = f / ng_sr;
    sn = vd_sin(phase);
    cs = vd_sin(phase + 0.25f);
    alpha = sn / (2.0f * (low ? 4.0f : NG_BODY_Q));
    if (alpha < 0.001f) alpha = 0.001f;
    a0 = 1.0f + alpha;
    ng_body_b0[k] = alpha / a0;
    ng_body_b1[k] = 0.0f;
    ng_body_b2[k] = -alpha / a0;
    ng_body_a1[k] = -2.0f * cs / a0;
    ng_body_a2[k] = (1.0f - alpha) / a0;
    ng_body_z1[k] = 0.0f;
    ng_body_z2[k] = 0.0f;
  }
  ng_body_ready = 1;
}

void nam_guitar_note_on(int note, int vel)
{
  nam_guitar_params p;
  ng_voice *v = 0;
  float vf = vel > 0 ? (float)vel * 0.001f : 0.35f;
  float f1, f2, f3, rel_s, drift = 1.0f;
  vd_noise rng;
  uint32_t r;
  int i, s, low, bass, upright, slap;

  nam_guitar_copy(&p);
  slap_trigger(&p, vel);
  for (i = 0; i < NG_VOICES; i++) {
    ng_voice *c = &ng_voices[i];
    if (c->note < 0 || (!c->gate && c->env < 0.02f)) { v = c; break; }
  }
  if (!v) {                               /* all held: steal the quietest voice */
    v = &ng_voices[0];
    for (i = 1; i < NG_VOICES; i++) if (ng_voices[i].env < v->env) v = &ng_voices[i];
  }

  low = p.type == NAM_GUITAR_TYPE_BASS || p.type == NAM_GUITAR_TYPE_UPRIGHT;
  bass = p.type == NAM_GUITAR_TYPE_BASS;
  upright = p.type == NAM_GUITAR_TYPE_UPRIGHT;
  slap = low && p.style == NAM_BASS_STYLE_SLAP;
  note = vd_clamp(note, 0, 127);
  f1 = note_hz(note, p.type);
  /* Occasionally a finger lands a few cents off, so repeated bass notes do
   * not line up like a machine. It is a tiny pitch drift, not a subharmonic. */
  if (low) {
    r = vd_rand();
    if ((r & 15u) < 3u) drift = ((r >> 4) & 1u) ? 1.0045f : 0.9955f;
    f1 *= drift;
  }
  f2 = p.type == NAM_GUITAR_TYPE_12_STRING || p.type == NAM_GUITAR_TYPE_MANDOLIN ? f1 * 2.0f : f1;
  if (low) f2 += slap ? 0.60f : 0.25f;
  else f2 += p.type == NAM_GUITAR_TYPE_MANDOLIN ? 1.0f : 0.5f;   /* slow beat */
  if (f2 > ng_sr * 0.45f) f2 = ng_sr * 0.45f;
  /* Electric bass gets a third, slightly flat unison. It beats against the
   * other two strings and fills out the note without a subharmonic. */
  f3 = f1;
  if (bass) {
    f3 -= slap ? 0.38f : 0.18f;
    if (f3 < 20.0f) f3 = 20.0f;
  }

  rng.s = vd_rand() ^ ((uint32_t)note * 2654435769u) ^ (uint32_t)(ng_sr * 100.0f);
  if (!rng.s) rng.s = 0x9E3779B9u;
  for (s = 0; s < (bass ? NG_STRINGS : 2); s++)
    pluck(&v->str[s], s == 0 ? f1 : s == 1 ? f2 : f3, &p, &rng);
  /* The extra unison fills the note but gives way to the two main strings in
   * the tail, keeping the electric bass shorter than a double bass note. */
  if (bass) v->str[2].damp *= 0.9998f;

  v->str[0].mix = low ? 0.88f : 0.70f;
  v->str[1].mix = upright ? 0.32f :
                  low ? (slap ? 0.22f : 0.42f) :
                  (p.type == NAM_GUITAR_TYPE_12_STRING || p.type == NAM_GUITAR_TYPE_MANDOLIN ? 0.55f : 0.60f);
  v->str[2].mix = bass ? (slap ? 0.20f : 0.24f) : 0.0f;
  /* Longer half-life for lower notes, the inverse of the Karplus feedback
   * time idea: a bass phrase keeps its tail instead of ending at note-off. */
  if (low) {
    rel_s = upright ? (slap ? 0.20f : 0.58f) : (slap ? 0.16f : 0.30f);
    rel_s *= NG_BASS_REF_HZ / (f1 > 20.0f ? f1 : 20.0f);
    if (rel_s < NG_REL_MIN_S) rel_s = NG_REL_MIN_S;
    if (rel_s > NG_REL_MAX_S) rel_s = NG_REL_MAX_S;
    v->rel = vd_coef(rel_s, ng_sr);
  } else v->rel = ng_release;
  v->note = note;
  v->gate = 1;
  v->env = 0.0f;
  v->level = 0.25f + 0.75f * vd_clamp(vf, 0.0f, 1.0f);
}

void nam_guitar_note_off(int note)
{
  int i;
  for (i = 0; i < NG_VOICES; i++)
    if (ng_voices[i].note == note) ng_voices[i].gate = 0;
}

float nam_guitar_next(const nam_guitar_params *p)
{
  static const float BODY_W[2][NG_BODY_MODES] = {
    { 0.30f, 0.20f, 0.15f, 0.10f },
    { 0.46f, 0.30f, 0.14f, 0.06f }
  };
  float sum = 0.0f, out, bright_a, level, atk, rel, gb, gm, gn, tone_a;
  float tone_hz, body_mix, resonant, res_hz, lp_hz, peak_gain;
  int i, s, k, low, bass, upright, slap, tone, hum, body_on, pickup_voice;
  int pickup_mode, strings;

  if (__atomic_exchange_n(&ng_reset_req, 0, __ATOMIC_ACQUIRE)) {
    for (i = 0; i < NG_VOICES; i++) {
      ng_voices[i].note = -1;
      ng_voices[i].gate = 0;
      ng_voices[i].env = 0.0f;
      ng_voices[i].rel = ng_release;
    }
    ng_dc = ng_dc_prev = 0.0f;
    ng_low_lp = 0.0f;
    ng_low_ready = 0;
    ng_tone_ready = ng_hb_ready = ng_body_ready = 0;
    ng_body_low = -1;
    ng_pickup_svf.ic1 = ng_pickup_svf.ic2 = 0.0f;
    ng_pickup_lp = 0.0f;
    ng_pickup_voice_last = ng_pickup_mode_last = -1;
    for (i = 0; i < NG_BODY_MODES; i++) ng_body_z1[i] = ng_body_z2[i] = 0.0f;
    ng_slap_clear();
  }
  if (!p) p = &ng_params;
  low = p->type == NAM_GUITAR_TYPE_BASS || p->type == NAM_GUITAR_TYPE_UPRIGHT;
  bass = p->type == NAM_GUITAR_TYPE_BASS;
  upright = p->type == NAM_GUITAR_TYPE_UPRIGHT;
  slap = low && p->style == NAM_BASS_STYLE_SLAP;
  strings = bass ? NG_STRINGS : 2;   /* only electric bass ticks the third string */
  pickup_mode = upright ? NG_PICKUP_MODE_MIC :
                low ? NG_PICKUP_MODE_BASS : NG_PICKUP_MODE_MAGNETIC;
  peak_gain = pickup_mode == NG_PICKUP_MODE_MIC ? 0.12f :
              pickup_mode == NG_PICKUP_MODE_BASS ? 0.35f : 0.65f;
  if (!low || !p->slap_on || p->slap_probability <= 0 || p->slap_level <= 0)
    ng_slap_clear();
  bright_a = 0.18f + 0.78f * ((float)p->brightness * 0.001f);
  if (low) bright_a *= upright ? 0.30f : (slap ? 0.78f : 0.34f);
  level = (float)p->level * 0.001f;
  atk = low ? (upright && !slap ? ng_attack * 0.30f : ng_attack) : ng_attack;
  rel = ng_release;
  if (p->style == NAM_BASS_STYLE_SLAP) rel = ng_release_slap;
  else if (p->style == NAM_BASS_STYLE_UPRIGHT) rel = ng_release_upright;

  pickup_gains(p->pickup, &gb, &gm, &gn);
  tone = vd_clamp(p->tone, 0, 1000);
  if (tone != ng_tone_idx) {
    tone_hz = 500.0f + 11500.0f * (float)tone * 0.001f;
    tone_a = 1.0f - vd_coef(0.15915494f / tone_hz, ng_sr);
    if (tone_a < 0.01f) tone_a = 0.01f;
    if (tone_a > 1.0f) tone_a = 1.0f;
    ng_tone_a = tone_a;
    ng_tone_idx = tone;
    ng_tone_ready = 0;
  }
  hum = p->humbucker ? 1 : 0;
  if (hum != ng_hb_last) {
    ng_hb_last = hum;
    ng_hb_ready = 0;
  }

  for (i = 0; i < NG_VOICES; i++) {
    ng_voice *v = &ng_voices[i];
    float vsum = 0.0f;
    if (v->note < 0) continue;
    if (v->gate) v->env += (1.0f - v->env) * atk;
    else {
      v->env *= low ? v->rel : rel;
      if (v->env < 3.0e-4f) { v->note = -1; continue; }
    }
    for (s = 0; s < strings; s++)
      vsum += string_tick(&v->str[s], bright_a, gb, gm, gn) * v->str[s].mix;
    sum += vsum * v->env * v->level;
  }

  sum += slap_tick();
  out = sum * level;

  /* Body resonance is linear, so applying it to the summed taps is equivalent
   * to colouring each string before the pickup blend. Upright's microphone
   * hears more of the wooden shell than a magnetic pickup would. */
  body_on = p->body_on && p->body_mix > 0;
  if (!body_on) {
    if (ng_body_ready) {
      for (k = 0; k < NG_BODY_MODES; k++) ng_body_z1[k] = ng_body_z2[k] = 0.0f;
      ng_body_ready = 0;
      ng_body_low = -1;
    }
  } else {
    if (!ng_body_ready || ng_body_mode != p->body_type || ng_body_low != low)
      body_set_coeffs(p->body_type, low);
    resonant = 0.0f;
    for (k = 0; k < NG_BODY_MODES; k++) {
      float v = ng_body_b0[k] * out + ng_body_z1[k];
      ng_body_z1[k] = ng_body_b1[k] * out - ng_body_a1[k] * v + ng_body_z2[k];
      ng_body_z2[k] = ng_body_b2[k] * out - ng_body_a2[k] * v;
      resonant += BODY_W[low][k] * v;
    }
    body_mix = (float)p->body_mix * 0.001f;
    if (pickup_mode == NG_PICKUP_MODE_MIC)
      body_mix = vd_clamp(body_mix * 1.5f, 0.0f, 0.75f);
    out += resonant * body_mix;
  }

  /* Pickup voice: electric bass keeps the magnetic peak and cable roll-off;
   * upright uses a broad, magnetic-free microphone response. The mode is
   * derived from the instrument, so no new DAW parameter is needed. */
  pickup_voice = vd_clamp(p->voice, 0, NAM_PICKUP_VOICE_COUNT - 1);
  if (pickup_voice != ng_pickup_voice_last || pickup_mode != ng_pickup_mode_last) {
    ng_pickup_voice_last = pickup_voice;
    ng_pickup_mode_last = pickup_mode;
    res_hz = PICKUP_RES_HZ[pickup_voice];
    lp_hz = PICKUP_LP_HZ[pickup_voice];
    if (pickup_mode == NG_PICKUP_MODE_MIC) {
      res_hz *= 0.35f;
      lp_hz *= 0.45f;
    } else if (pickup_mode == NG_PICKUP_MODE_BASS) {
      res_hz *= 0.60f;
      lp_hz *= 0.62f;
    }
    vd_svf_set(&ng_pickup_res, res_hz, 2.0f, ng_sr);
    ng_pickup_lp_a = 1.0f - vd_coef(0.15915494f / lp_hz, ng_sr);
    ng_pickup_trim = PICKUP_TRIM[pickup_voice] *
                     (pickup_mode == NG_PICKUP_MODE_MIC ? 0.95f : 1.0f);
    ng_pickup_svf.ic1 = ng_pickup_svf.ic2 = 0.0f;
    ng_pickup_lp = out;
  }
  {
    vd_svf_out peak = vd_svf_tick(&ng_pickup_svf, &ng_pickup_res, out);
    out += peak_gain * peak.bp;
    ng_pickup_lp += ng_pickup_lp_a * (out - ng_pickup_lp);
    out = ng_pickup_lp * ng_pickup_trim;
  }

  if (hum && pickup_mode != NG_PICKUP_MODE_MIC) {
    if (!ng_hb_ready) { ng_hb_lp = out; ng_hb_ready = 1; }
    else ng_hb_lp += ng_hb_a * (out - ng_hb_lp);
    out = out * 0.65f + ng_hb_lp * 0.35f;
  }
  if (ng_tone_a < 0.995f) {
    if (!ng_tone_ready) { ng_tone_lp = out; ng_tone_ready = 1; }
    else ng_tone_lp += ng_tone_a * (out - ng_tone_lp);
    out = ng_tone_lp;
  }

  /* Bass-only weight: add a little of the post-pickup low pass back in. It is
   * a shelf, not a subharmonic, so the played pitch stays at 55 Hz. */
  if (low) {
    if (!ng_low_ready) { ng_low_lp = out; ng_low_ready = 1; }
    else ng_low_lp += ng_low_a * (out - ng_low_lp);
    out += (bass ? NG_LOW_SHELF_GAIN_BASS : NG_LOW_SHELF_GAIN) * ng_low_lp;
  } else if (ng_low_ready) {
    ng_low_lp = 0.0f;
    ng_low_ready = 0;
  }

  {
    float x = out;
    out = x - ng_dc_prev + 0.9995f * ng_dc;  /* remove only DC, not the bass */
    ng_dc_prev = x;
    ng_dc = out;
  }
  return vd_tanh(out * 0.5f);
}
