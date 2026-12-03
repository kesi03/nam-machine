/* SPDX-License-Identifier: Apache-2.0 */
#include "nam_config.h"
#include "nam_json.h"

static void cfg_init(nam_chain_cfg *cfg)
{
  int s;
  for (s = 0; s < NAM_SLOTS; s++) {
    cfg->file[s][0] = 0;
    cfg->level[s] = 1.0f;
    cfg->on[s] = 1;
  }
  cfg->name[0] = 0;
  cfg->chain = NAM_SLOTS;
  cfg->slots = 0;
  cfg->eq[0] = cfg->eq[1] = cfg->eq[2] = 0.0f;
  cfg->eq_on = 1;
  cfg->has_eq = 0;
  cfg->guitar_type = 0;
  cfg->guitar_pick = 1;
  cfg->guitar_style = 0;
  cfg->guitar_damping = 0.70f;
  cfg->guitar_brightness = 0.65f;
  cfg->guitar_level = 1.0f;
  cfg->guitar_pickup = NAM_PICKUP_BRIDGE_MIDDLE;
  cfg->guitar_voice = NAM_PICKUP_VOICE_SINGLE;
  cfg->guitar_pickup_tone = 1.0f;
  cfg->guitar_humbucker = 0;
  cfg->body_on = 1;
  cfg->body_type = NAM_BODY_ELECTRIC;
  cfg->body_mix = 0.20f;
  cfg->slap_on = 1;
  cfg->slap_probability = 200;
  cfg->slap_level = 250;
  cfg->slap_tone = NAM_SLAP_TONE_WARM;
  cfg->has_guitar = 0;
  cfg->has_fx = 0;
  cfg->has_slap = 0;
  cfg->style = NAM_STYLE_CUSTOM;
  nam_rig_defaults(cfg->fx);
  cfg->fx[NAM_RIG_BODY_ON] = cfg->body_on ? 1 : 0;
  cfg->fx[NAM_RIG_BODY_TYPE] = cfg->body_type;
  cfg->fx[NAM_RIG_BODY_MIX] = (int)(cfg->body_mix * 1000.0f + 0.5f);
}

static int path_ok(const char *p)
{
  int i;
  if (!p || !p[0]) return 0;
  for (i = 0; p[i]; i++) {
    if (p[i] == '\\' || (unsigned char)p[i] < 0x20) return 0;
    if (i >= 2 && p[i - 2] == '.' && p[i - 1] == '.' && p[i] == '/') return 0;
  }
  return i <= VIBE_MEDIA_PATH - 1;
}

static int streq(const char *a, const char *b)
{
  while (*a && *b) {
    if (*a != *b) return 0;
    a++; b++;
  }
  return *a == 0 && *b == 0;
}

static float get_level(const char *obj, const char *key, float def)
{
  int ok = 0;
  const char *v = nj_member(obj, key);
  float f;
  if (!v) return def;
  f = nj_num(v, &ok);
  if (!ok) return def;
  if (f < 0.0f) f = 0.0f;
  if (f > 2.0f) f = 2.0f;
  return f;
}

static float get_num(const char *obj, const char *key, float def, float lo, float hi)
{
  int ok = 0;
  const char *v = nj_member(obj, key);
  float f;
  if (!v) return def;
  f = nj_num(v, &ok);
  if (!ok) return def;
  if (f < lo) f = lo;
  if (f > hi) f = hi;
  return f;
}

static void read_eq(const char *obj, nam_chain_cfg *cfg)
{
  const char *t = nj_member(obj, "tone");
  int has_tone = t && nj_is_object(t);
  if (!has_tone) t = obj;
  if (nj_member(t, "bass")) cfg->has_eq |= NAM_CFG_EQ_BASS;
  if (nj_member(t, "mid")) cfg->has_eq |= NAM_CFG_EQ_MID;
  if (nj_member(t, "treble")) cfg->has_eq |= NAM_CFG_EQ_TREBLE;
  if (has_tone && nj_member(t, "on")) cfg->has_eq |= NAM_CFG_EQ_ON;
  cfg->eq[0] = get_num(t, "bass", cfg->eq[0], -18.0f, 18.0f);
  cfg->eq[1] = get_num(t, "mid", cfg->eq[1], -18.0f, 18.0f);
  cfg->eq[2] = get_num(t, "treble", cfg->eq[2], -18.0f, 18.0f);
  if (has_tone) {
    int ok = 0;
    cfg->eq_on = nj_bool(nj_member(t, "on"), cfg->eq_on, &ok);
    if (!ok) cfg->eq_on = 1;
  }
}

static char lower_char(char c)
{
  return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static int name_is(const char *a, const char *b)
{
  while (*a && *b) {
    if (lower_char(*a) != lower_char(*b)) return 0;
    a++; b++;
  }
  return *a == 0 && *b == 0;
}

static int choice_value_ok(const char *obj, const char *key,
                           const char *const *names, int n, int def, int *ok)
{
  const char *v = obj ? nj_member(obj, key) : 0;
  char s[32];
  int i, valid;
  *ok = 0;
  if (!v) return def;
  if (nj_is_string(v)) {
    if (nj_str(v, s, sizeof s) < 0) return def;
    for (i = 0; i < n; i++) {
      if (name_is(s, names[i])) { *ok = 1; return i; }
    }
    return def;
  }
  i = nj_int(v, &valid);
  if (!valid) return def;
  if (i < 0) i = 0;
  if (i >= n) i = n - 1;
  *ok = 1;
  return i;
}

static int choice_value(const char *obj, const char *key,
                        const char *const *names, int n, int def)
{
  int ok;
  return choice_value_ok(obj, key, names, n, def, &ok);
}

static float get_num_ok(const char *obj, const char *key, float def,
                        float lo, float hi, int *ok)
{
  const char *v = obj ? nj_member(obj, key) : 0;
  int valid;
  float f;
  *ok = 0;
  if (!v) return def;
  f = nj_num(v, &valid);
  if (!valid) return def;
  if (f < lo) f = lo;
  if (f > hi) f = hi;
  *ok = 1;
  return f;
}

static int get_bool_ok(const char *obj, const char *key, int def, int *ok)
{
  const char *v = obj ? nj_member(obj, key) : 0;
  int valid, b;
  *ok = 0;
  if (!v) return def;
  b = nj_bool(v, def, &valid);
  if (valid) *ok = 1;
  return b;
}

static void read_guitar(const char *obj, nam_chain_cfg *cfg)
{
  static const char *const TYPES[] = {
    "guitar", "bass", "12 string", "mandolin", "upright bass", "upright"
  };
  static const char *const PICKS[] = { "bridge", "middle", "neck" };
  static const char *const STYLES[] = {
    "thumb", "2 finger", "two finger", "fingers", "slap", "upright"
  };
  static const char *const PICKUPS[] = {
    "bridge", "bridge+middle", "bridge / middle", "middle", "middle+neck",
    "middle / neck", "neck", "all 3", "all"
  };
  static const char *const VOICES[] = {
    "single coil", "singlecoil", "single", "p90", "humbucker", "hot humbucker", "hot"
  };
  static const char *const BODIES[] = {
    "electric", "semi-hollow", "semihollow", "acoustic"
  };
  const char *g = nj_member(obj, "guitar");
  const char *pu, *v;
  int ok, k;

  if (!g || !nj_is_object(g)) return;
  if (nj_member(g, "type")) {
    cfg->guitar_type = choice_value_ok(g, "type", TYPES, 6, cfg->guitar_type, &ok);
    if (cfg->guitar_type > NAM_GUITAR_TYPE_UPRIGHT) cfg->guitar_type = NAM_GUITAR_TYPE_UPRIGHT;
    if (ok) cfg->has_guitar |= NAM_CFG_G_TYPE;
  }
  if (nj_member(g, "pick")) {
    cfg->guitar_pick = choice_value_ok(g, "pick", PICKS, 3, cfg->guitar_pick, &ok);
    if (ok) cfg->has_guitar |= NAM_CFG_G_PICK;
  }
  if (nj_member(g, "style")) {
    cfg->guitar_style = choice_value_ok(g, "style", STYLES, 6, cfg->guitar_style, &ok);
    if (cfg->guitar_style == 2 || cfg->guitar_style == 3) cfg->guitar_style = NAM_BASS_STYLE_FINGERS;
    else if (cfg->guitar_style == 4) cfg->guitar_style = NAM_BASS_STYLE_SLAP;
    else if (cfg->guitar_style == 5) cfg->guitar_style = NAM_BASS_STYLE_UPRIGHT;
    if (ok) cfg->has_guitar |= NAM_CFG_G_STYLE;
  }
  if (nj_member(g, "damping")) {
    cfg->guitar_damping = get_num_ok(g, "damping", cfg->guitar_damping, 0.0f, 1.0f, &ok);
    if (ok) cfg->has_guitar |= NAM_CFG_G_DAMPING;
  }
  if (nj_member(g, "brightness")) {
    cfg->guitar_brightness = get_num_ok(g, "brightness", cfg->guitar_brightness, 0.0f, 1.0f, &ok);
    if (ok) cfg->has_guitar |= NAM_CFG_G_BRIGHTNESS;
  }
  if (nj_member(g, "level")) {
    cfg->guitar_level = get_num_ok(g, "level", cfg->guitar_level, 0.0f, 2.0f, &ok);
    if (ok) cfg->has_guitar |= NAM_CFG_G_LEVEL;
  }

  pu = nj_member(g, "pickup");
  if (pu) {
    ok = 0;
    if (nj_is_string(pu)) {
      k = choice_value_ok(g, "pickup", PICKUPS, 9, -1, &ok);
      if (ok && k >= 0) {
        if (k == 2) k = NAM_PICKUP_BRIDGE_MIDDLE;
        else if (k == 5) k = NAM_PICKUP_MIDDLE_NECK;
        else if (k == 7 || k == 8) k = NAM_PICKUP_ALL;
        cfg->guitar_pickup = k;
      }
    } else {
      k = nj_int(pu, &ok);
      if (ok) {
        if (k < 0) k = 0;
        if (k >= NAM_PICKUP_MODE_COUNT) k = NAM_PICKUP_MODE_COUNT - 1;
        cfg->guitar_pickup = k;
      }
    }
    if (ok) cfg->has_guitar |= NAM_CFG_G_PICKUP;
  }
  v = nj_member(g, "pickup_voice");
  if (!v) v = nj_member(g, "voice");
  if (v) {
    ok = 0;
    if (nj_is_string(v)) {
      char s[24];
      if (nj_str(v, s, sizeof s) == 0) {
        if (name_is(s, VOICES[0]) || name_is(s, VOICES[1]) || name_is(s, VOICES[2])) {
          cfg->guitar_voice = NAM_PICKUP_VOICE_SINGLE; ok = 1;
        } else if (name_is(s, VOICES[3])) {
          cfg->guitar_voice = NAM_PICKUP_VOICE_P90; ok = 1;
        } else if (name_is(s, VOICES[4])) {
          cfg->guitar_voice = NAM_PICKUP_VOICE_HUMBUCKER; ok = 1;
        } else if (name_is(s, VOICES[5]) || name_is(s, VOICES[6])) {
          cfg->guitar_voice = NAM_PICKUP_VOICE_HOT; ok = 1;
        }
      }
    } else {
      k = nj_int(v, &ok);
      if (ok) {
        if (k < 0) k = 0;
        if (k >= NAM_PICKUP_VOICE_COUNT) k = NAM_PICKUP_VOICE_COUNT - 1;
        cfg->guitar_voice = k;
      }
    }
    if (ok) cfg->has_guitar |= NAM_CFG_G_VOICE;
  }
  if (nj_member(g, "pickup_tone")) {
    cfg->guitar_pickup_tone = get_num_ok(g, "pickup_tone", cfg->guitar_pickup_tone, 0.0f, 1.0f, &ok);
    if (ok) cfg->has_guitar |= NAM_CFG_G_TONE;
  }
  if (nj_member(g, "humbucker")) {
    cfg->guitar_humbucker = get_bool_ok(g, "humbucker", cfg->guitar_humbucker ? 1 : 0, &ok) ? 1 : 0;
    if (ok) cfg->has_guitar |= NAM_CFG_G_HUMBUCKER;
  }

  /* Body Resonator aliases: guitar.body_* mirrors the flat fx body keys so
   * presets can keep the whole instrument description together. */
  if (nj_member(g, "body_on") || nj_member(g, "body")) {
    cfg->body_on = get_bool_ok(g, "body_on", cfg->body_on ? 1 : 0, &ok) ? 1 : 0;
    if (!ok) cfg->body_on = get_bool_ok(g, "body", cfg->body_on ? 1 : 0, &ok) ? 1 : 0;
    if (ok) {
      cfg->has_guitar |= NAM_CFG_G_BODY_ON;
      cfg->has_fx |= NAM_CFG_FX_BIT(NAM_RIG_BODY_ON);
    }
  }
  if (nj_member(g, "body_type")) {
    k = choice_value_ok(g, "body_type", BODIES, 4, cfg->body_type, &ok);
    if (k == 2) k = NAM_BODY_SEMI_HOLLOW;
    else if (k == 3) k = NAM_BODY_ACOUSTIC;
    cfg->body_type = k;
    if (ok) {
      cfg->has_guitar |= NAM_CFG_G_BODY_TYPE;
      cfg->has_fx |= NAM_CFG_FX_BIT(NAM_RIG_BODY_TYPE);
    }
  }
  if (nj_member(g, "body_mix")) {
    cfg->body_mix = get_num_ok(g, "body_mix", cfg->body_mix, 0.0f, 1.0f, &ok);
    if (ok) {
      cfg->has_guitar |= NAM_CFG_G_BODY_MIX;
      cfg->has_fx |= NAM_CFG_FX_BIT(NAM_RIG_BODY_MIX);
    }
  }
  cfg->fx[NAM_RIG_BODY_ON] = cfg->body_on ? 1 : 0;
  cfg->fx[NAM_RIG_BODY_TYPE] = cfg->body_type;
  cfg->fx[NAM_RIG_BODY_MIX] = (int)(cfg->body_mix * 1000.0f + 0.5f);
}

static int fx_clamp(int i, int n)
{
  static const int MIN[NAM_RIG_COUNT] = {
    0, -600, 0, -360, 10, 0, 0, 0, 0, 0, 0, 20, 0, 0, 0, 0, 0,
    0, 0, 20, 0, 0, 0, 0, 0,
    0, 0, 0, 100, 700, 100000, 800000, 1000, 20000, 0, 0, 0,
    0, 0, 50, 0, 0, 0, 0,
    /* 1.10: tremolo, chorus, flanger, octaver. */
    0, 0, 100, 0, 0, 0, 100, 0, 0, 0, 50, 0, 0, 0, 0, 0
  };
  static const int MAX[NAM_RIG_COUNT] = {
    1, 0, 1, 0, 100, 1, 1000, 1000, 1, 1000, 900, 600, 2, 1, 1000, 1000, 1000,
    1, 1, 600, 900, 1000, 1, 2, 1000,
    5, 2, 3, 10000, 12000, 7000000, 12000000, 200000, 1000000, 500000, 1000, 1000,
    1, 3, 10000, 1000, 1000, 1000, 1,
    1, 1000, 12000, 2, 1, 1000, 5000, 1000, 1, 1000, 8000, 1000,
    1, 1000, 1000, 1000
  };
  if (i < 0 || i >= NAM_RIG_COUNT) return 0;
  if (n < MIN[i]) return MIN[i];
  if (n > MAX[i]) return MAX[i];
  return n;
}

/* New configs store one flat "fx" object. Older nested objects such as
 * {"fx":{"gate":{"threshold":...}}} are deliberately ignored: their keys do
 * not match these names, so the power-up defaults stay in force. */
static void read_fx(const char *obj, nam_chain_cfg *cfg)
{
  static const char *const KEYS[NAM_RIG_COUNT] = {
    "gate_on", "gate_threshold", "comp_on", "comp_threshold", "comp_ratio",
    "wah_on", "wah_sensitivity", "wah_depth", "delay_on", "delay_mix",
    "delay_feedback", "delay_time", "delay_preset", "reverb_on", "reverb_room",
    "reverb_damp", "reverb_mix",
    "echo_on", "echo_mode", "echo_time", "echo_feedback", "echo_mix",
    "body_on", "body_type", "body_mix",
    "wah_mode", "wah_voicing", "wah_shape", "wah_speed", "wah_res",
    "wah_low", "wah_high", "wah_attack", "wah_release", "wah_hold",
    "wah_drive", "wah_mix",
    "leslie_on", "leslie_speed", "leslie_ramp", "leslie_balance",
    "leslie_depth", "leslie_drive", "low_cpu",
    "tremolo_on", "tremolo_depth", "tremolo_rate", "tremolo_shape",
    "chorus_on", "chorus_mix", "chorus_rate", "chorus_depth",
    "flanger_on", "flanger_mix", "flanger_rate", "flanger_depth",
    "octave_on", "octave_sub", "octave_up", "octave_mix"
  };
  static const int SCALE[NAM_RIG_COUNT] = {
    1, 10, 1, 10, 10, 1, 1000, 1000, 1, 1000, 1000, 1, 1, 1, 1000, 1000, 1000,
    1, 1, 1, 1000, 1000, 1, 1, 1000,
    1, 1, 1, 1000, 1000, 1000, 1000, 1000, 1000, 1000, 1000, 1000,
    1, 1, 1000, 1000, 1000, 1000, 1,
    1, 1000, 1000, 1, 1, 1000, 1000, 1000, 1, 1000, 1000, 1000,
    1, 1000, 1000, 1000
  };
  static const char *const WAH_MODES[] = {
    "off", "sweep", "envelope", "touch", "talk", "pedal"
  };
  static const char *const WAH_VOICINGS[] = { "crybaby", "vox", "bass" };
  static const char *const WAH_SHAPES[] = {
    "sine", "triangle", "saw", "square"
  };
  static const char *const TREMOLO_SHAPES[] = { "sine", "triangle", "square" };
  static const char *const LESLIE_SPEEDS[] = { "stop", "slow", "medium", "fast" };
  static const char *const ON_OFF[] = { "off", "on" };
  const char *fx = nj_member(obj, "fx");
  int i;

  if (!fx || !nj_is_object(fx)) return;
  for (i = 0; i < NAM_RIG_COUNT; i++) {
    const char *v = nj_member(fx, KEYS[i]);
    int ok = 0, n;
    float f;
    if (!v) continue;
    if (nj_is_bool(v)) {
      cfg->fx[i] = nj_bool(v, cfg->fx[i] ? 1 : 0, &ok) ? 1 : 0;
      if (ok) cfg->has_fx |= NAM_CFG_FX_BIT(i);
      continue;
    }
    if (nj_is_string(v)) {
      const char *const *names = 0;
      int nn = 0;
      if (i == NAM_RIG_ECHO_MODE) { names = (const char *const[]){ "analogue", "tape" }; nn = 2; }
      else if (i == NAM_RIG_WAH_MODE) { names = WAH_MODES; nn = 6; }
      else if (i == NAM_RIG_WAH_VOICING) { names = WAH_VOICINGS; nn = 3; }
      else if (i == NAM_RIG_WAH_SHAPE) { names = WAH_SHAPES; nn = 4; }
      else if (i == NAM_RIG_TREMOLO_SHAPE) { names = TREMOLO_SHAPES; nn = 3; }
      else if (i == NAM_RIG_LESLIE_SPEED) { names = LESLIE_SPEEDS; nn = 4; }
      else if (i == NAM_FX_GATE_ON || i == NAM_FX_COMP_ON ||
               i == NAM_FX_WAH_ON || i == NAM_FX_DELAY_ON ||
               i == NAM_FX_REVERB_ON || i == NAM_RIG_ECHO_ON ||
               i == NAM_RIG_BODY_ON || i == NAM_RIG_LESLIE_ON ||
               i == NAM_RIG_LOW_CPU || i == NAM_RIG_TREMOLO_ON ||
               i == NAM_RIG_CHORUS_ON || i == NAM_RIG_FLANGER_ON ||
               i == NAM_RIG_OCTAVE_ON) { names = ON_OFF; nn = 2; }
      if (names) {
        cfg->fx[i] = choice_value_ok(fx, KEYS[i], names, nn, cfg->fx[i], &ok);
        if (ok) cfg->has_fx |= NAM_CFG_FX_BIT(i);
        continue;
      }
      if (i == NAM_RIG_BODY_TYPE) {
        static const char *const TYPES[] = {
          "electric", "semi-hollow", "semihollow", "acoustic"
        };
        int k = choice_value_ok(fx, KEYS[i], TYPES, 4, cfg->fx[i], &ok);
        if (k == 2) k = NAM_BODY_SEMI_HOLLOW;
        else if (k == 3) k = NAM_BODY_ACOUSTIC;
        cfg->fx[i] = k;
        if (ok) cfg->has_fx |= NAM_CFG_FX_BIT(i);
        continue;
      }
    }
    f = nj_num(v, &ok);
    if (!ok) continue;
    n = (int)(f * (float)SCALE[i] + (f >= 0.0f ? 0.5f : -0.5f));
    cfg->fx[i] = fx_clamp(i, n);
    cfg->has_fx |= NAM_CFG_FX_BIT(i);
  }
  cfg->body_on = cfg->fx[NAM_RIG_BODY_ON] ? 1 : 0;
  cfg->body_type = cfg->fx[NAM_RIG_BODY_TYPE];
  if (cfg->body_type < 0) cfg->body_type = 0;
  if (cfg->body_type > NAM_BODY_ACOUSTIC) cfg->body_type = NAM_BODY_ACOUSTIC;
  cfg->body_mix = (float)cfg->fx[NAM_RIG_BODY_MIX] * 0.001f;
}

static int read_style(const char *root, int def)
{
  static const char *const NAMES[] = {
    "custom", "clean", "blues", "rock", "jazz", "funk",
    "country", "metal", "acoustic",
    "jazz double bass", "rockabilly double bass",
    "memphis electric bass", "motown electric bass",
    "rock bass", "funk bass", "acoustic guitar", "electric guitar",
    "jazz solo octave", "double bass octave"
  };
  const char *v = nj_member(root, "style");
  if (!v) v = nj_member(root, "style_preset");
  if (!v) return def;
  if (nj_is_string(v)) {
    int k = choice_value(root, nj_member(root, "style") ? "style" : "style_preset",
                         NAMES, NAM_STYLE_COUNT, def);
    return k;
  }
  {
    int ok = 0, k = nj_int(v, &ok);
    if (!ok) return def;
    if (k < 0) k = 0;
    if (k >= NAM_STYLE_COUNT) k = NAM_STYLE_COUNT - 1;
    return k;
  }
}

/* Upright slap may be written as a top-level "slap" object, under
 * "guitar.slap", as guitar.slap_* aliases or as flat root slap_* keys. The
 * top-level object is canonical and wins when several forms are present. */
static int get_unit_1000(const char *obj, const char *key, int def, int *ok)
{
  float f = get_num_ok(obj, key, (float)def * 0.001f, 0.0f, 1.0f, ok);
  return *ok ? (int)(f * 1000.0f + 0.5f) : def;
}

static void read_slap_obj(const char *obj, nam_chain_cfg *cfg)
{
  static const char *const TONES[] = { "warm", "woody", "tight" };
  int ok, k;

  if (!obj || !nj_is_object(obj)) return;
  if (nj_member(obj, "on") || nj_member(obj, "enabled")) {
    cfg->slap_on = get_bool_ok(obj, "on", cfg->slap_on ? 1 : 0, &ok) ? 1 : 0;
    if (!ok) cfg->slap_on = get_bool_ok(obj, "enabled", cfg->slap_on ? 1 : 0, &ok) ? 1 : 0;
    if (ok) cfg->has_slap |= NAM_CFG_SLAP_ON;
  }
  if (nj_member(obj, "probability") || nj_member(obj, "prob")) {
    cfg->slap_probability = get_unit_1000(obj, "probability", cfg->slap_probability, &ok);
    if (!ok) cfg->slap_probability = get_unit_1000(obj, "prob", cfg->slap_probability, &ok);
    if (ok) cfg->has_slap |= NAM_CFG_SLAP_PROBABILITY;
  }
  if (nj_member(obj, "level")) {
    cfg->slap_level = get_unit_1000(obj, "level", cfg->slap_level, &ok);
    if (ok) cfg->has_slap |= NAM_CFG_SLAP_LEVEL;
  }
  if (nj_member(obj, "tone")) {
    k = choice_value_ok(obj, "tone", TONES, NAM_SLAP_TONE_COUNT, cfg->slap_tone, &ok);
    cfg->slap_tone = k;
    if (ok) cfg->has_slap |= NAM_CFG_SLAP_TONE;
  }
}

static void read_slap_flat(const char *obj, nam_chain_cfg *cfg)
{
  static const char *const TONES[] = { "warm", "woody", "tight" };
  int ok, k;

  if (!obj || !nj_is_object(obj)) return;
  if (nj_member(obj, "slap_on") || nj_member(obj, "slap_enabled")) {
    cfg->slap_on = get_bool_ok(obj, "slap_on", cfg->slap_on ? 1 : 0, &ok) ? 1 : 0;
    if (!ok) cfg->slap_on = get_bool_ok(obj, "slap_enabled", cfg->slap_on ? 1 : 0, &ok) ? 1 : 0;
    if (ok) cfg->has_slap |= NAM_CFG_SLAP_ON;
  }
  if (nj_member(obj, "slap_probability") || nj_member(obj, "slap_prob")) {
    cfg->slap_probability = get_unit_1000(obj, "slap_probability", cfg->slap_probability, &ok);
    if (!ok) cfg->slap_probability = get_unit_1000(obj, "slap_prob", cfg->slap_probability, &ok);
    if (ok) cfg->has_slap |= NAM_CFG_SLAP_PROBABILITY;
  }
  if (nj_member(obj, "slap_level")) {
    cfg->slap_level = get_unit_1000(obj, "slap_level", cfg->slap_level, &ok);
    if (ok) cfg->has_slap |= NAM_CFG_SLAP_LEVEL;
  }
  if (nj_member(obj, "slap_tone")) {
    k = choice_value_ok(obj, "slap_tone", TONES, NAM_SLAP_TONE_COUNT, cfg->slap_tone, &ok);
    cfg->slap_tone = k;
    if (ok) cfg->has_slap |= NAM_CFG_SLAP_TONE;
  }
}

static int get_on(const char *obj)
{
  int ok = 0, v;
  const char *b = nj_member(obj, "on");
  if (!b) b = nj_member(obj, "enabled");
  if (b) {
    v = nj_bool(b, 1, &ok);
    return ok ? v : 1;
  }
  b = nj_member(obj, "bypass");
  if (!b) return 1;
  v = nj_bool(b, 0, &ok);
  return ok ? !v : 1;
}

int nam_cfg_parse(const char *buf, int len, nam_chain_cfg *cfg)
{
  nam_json j;
  const char *root, *v, *slots;
  int n, i, ok;

  if (!buf || len <= 0 || !cfg) return -1;
  cfg_init(cfg);
  nj_init(&j, buf, len);
  if (!nj_valid(&j)) return -1;
  root = nj_root(&j);
  if (!root || !nj_is_object(root)) return -1;

  v = nj_member(root, "format");
  if (v) {
    char fmt[32];
    if (!nj_is_string(v) || nj_str(v, fmt, sizeof fmt) < 0) return -1;
    /* New packages use nam-machine; keep accepting older nam-chain configs. */
    if (fmt[0] && !(streq(fmt, "nam-machine") || streq(fmt, "nam-machine-config") ||
                    streq(fmt, "nam-chain") || streq(fmt, "nam-chain-config"))) return -1;
  }
  v = nj_member(root, "version");
  if (v) {
    int ver = nj_int(v, &ok);
    if (!ok || ver != 1) return -1;
  }
  v = nj_member(root, "name");
  if (v && nj_is_string(v)) nj_str(v, cfg->name, sizeof cfg->name);
  if (!cfg->name[0]) {
    const char *def = "NAM MACHINE";
    for (i = 0; def[i] && i < (int)sizeof cfg->name - 1; i++) cfg->name[i] = def[i];
    cfg->name[i] = 0;
  }

  v = nj_member(root, "chain");
  if (v) {
    n = nj_int(v, &ok);
    if (!ok || n < 1 || n > NAM_SLOTS) return -1;
    cfg->chain = n;
  }

  read_eq(root, cfg);
  read_fx(root, cfg);
  read_guitar(root, cfg);
  read_slap_flat(root, cfg);
  v = nj_member(root, "guitar");
  if (v && nj_is_object(v)) {
    read_slap_flat(v, cfg);
    v = nj_member(v, "slap");
    if (v) read_slap_obj(v, cfg);
  }
  v = nj_member(root, "slap");
  if (v) read_slap_obj(v, cfg);
  cfg->style = read_style(root, cfg->style);

  slots = nj_member(root, "slots");
  if (!slots) return 0;
  if (!nj_is_array(slots)) return -1;
  n = nj_len(slots);
  if (n < 0) return -1;
  /* Older packages saved eight slots; NAM MACHINE runs the first four. */
  if (n > NAM_SLOTS) n = NAM_SLOTS;
  for (i = 0; i < n; i++) {
    const char *slot = nj_elem(slots, i), *file;
    if (!slot || !nj_is_object(slot)) return -1;
    file = nj_member(slot, "file");
    if (!file) file = nj_member(slot, "path");
    if (file) {
      if (!nj_is_string(file) || nj_str(file, cfg->file[i], sizeof cfg->file[0]) < 0) return -1;
      if (cfg->file[i][0] && !path_ok(cfg->file[i])) return -1;
    }
    cfg->level[i] = get_level(slot, "level", get_level(slot, "gain", 1.0f));
    cfg->on[i] = (unsigned char)get_on(slot);
    if (cfg->file[i][0]) cfg->slots++;
  }
  return 0;
}
