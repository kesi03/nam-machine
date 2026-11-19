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
