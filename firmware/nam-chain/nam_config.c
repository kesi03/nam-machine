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
  cfg->gate = -80.0f;
  cfg->comp = 0.0f;
  cfg->delay_mix = 0.0f;
  cfg->delay_ms = 400.0f;
  cfg->delay_fb = 0.3f;
  cfg->mod_type = 0.0f;
  cfg->mod_rate = 0.3f;
  cfg->mod_depth = 0.5f;
  cfg->mod_mix = 0.3f;
  cfg->reverb_mix = 0.0f;
  cfg->reverb_room = 0.5f;
  cfg->fx_on = 1;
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
  if (!t || !nj_is_object(t)) t = obj;
  cfg->eq[0] = get_num(t, "bass", cfg->eq[0], -18.0f, 18.0f);
  cfg->eq[1] = get_num(t, "mid", cfg->eq[1], -18.0f, 18.0f);
  cfg->eq[2] = get_num(t, "treble", cfg->eq[2], -18.0f, 18.0f);
}

static void read_fx(const char *obj, nam_chain_cfg *cfg)
{
  const char *f = nj_member(obj, "fx");
  if (!f || !nj_is_object(f)) return;
  {
    int ok = 0;
    cfg->fx_on = nj_bool(nj_member(f, "on"), cfg->fx_on, &ok);
    if (!ok) cfg->fx_on = 1;
  }
  cfg->gate = get_num(f, "gate", cfg->gate, -80.0f, -10.0f);
  cfg->comp = get_num(f, "comp", cfg->comp, 0.0f, 1.0f);
  cfg->delay_mix = get_num(f, "delay_mix", cfg->delay_mix, 0.0f, 1.0f);
  cfg->delay_ms = get_num(f, "delay_ms", cfg->delay_ms, 0.0f, 1200.0f);
  cfg->delay_fb = get_num(f, "delay_fb", cfg->delay_fb, 0.0f, 0.9f);
  cfg->mod_type = (float)(int)(get_num(f, "mod_type", cfg->mod_type, 0.0f, 3.0f) + 0.5f);
  cfg->mod_rate = get_num(f, "mod_rate", cfg->mod_rate, 0.0f, 1.0f);
  cfg->mod_depth = get_num(f, "mod_depth", cfg->mod_depth, 0.0f, 1.0f);
  cfg->mod_mix = get_num(f, "mod_mix", cfg->mod_mix, 0.0f, 1.0f);
  cfg->reverb_mix = get_num(f, "reverb_mix", cfg->reverb_mix, 0.0f, 1.0f);
  cfg->reverb_room = get_num(f, "reverb_room", cfg->reverb_room, 0.0f, 1.0f);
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
    if (fmt[0] && !(streq(fmt, "nam-chain") || streq(fmt, "nam-chain-config"))) return -1;
  }
  v = nj_member(root, "version");
  if (v) {
    int ver = nj_int(v, &ok);
    if (!ok || ver != 1) return -1;
  }
  v = nj_member(root, "name");
  if (v && nj_is_string(v)) nj_str(v, cfg->name, sizeof cfg->name);
  if (!cfg->name[0]) {
    cfg->name[0] = 'C'; cfg->name[1] = 'H'; cfg->name[2] = 'A';
    cfg->name[3] = 'I'; cfg->name[4] = 'N'; cfg->name[5] = 0;
  }

  v = nj_member(root, "chain");
  if (v) {
    n = nj_int(v, &ok);
    if (!ok || n < 1 || n > NAM_SLOTS) return -1;
    cfg->chain = n;
  }

  read_eq(root, cfg);
  read_fx(root, cfg);

  slots = nj_member(root, "slots");
  if (!slots) return 0;
  if (!nj_is_array(slots)) return -1;
  n = nj_len(slots);
  if (n < 0 || n > NAM_SLOTS) return -1;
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
