/* SPDX-License-Identifier: Apache-2.0 */
/*
 * NAM CHAIN - eight serial NAM/IR slots loaded from host media.
 *
 * Control flow (init, events, draw): browser, media reads, parsing, prewarm and
 * bank publication. Audio flow: atomic state snapshots and nam_process() only.
 */
#include "vibe.h"
#include "vibe_gfx.h"
#include "vibe_dsp.h"
#include "nam_model.h"
#include "nam_config.h"

VIBE_PARALLEL_AUDIO

#define ST_BANK(s)  ((s) & 1)
#define ST_ON(s)    (((s) >> 1) & 1)
#define ST_MAKE(b,o) (((b) & 1) | ((o) ? 2 : 0))

#define LOAD_READ_CHUNK 16384
#define LOAD_READS_PER_TICK 8
#define UI_ROWS 8
#define ED_CHUNK 2048
#define ED_OUT_MAX 512

enum { UI_CHAIN, UI_BROWSER };
enum { L_IDLE, L_STAT, L_READ, L_APPLY, L_CLEAR };
enum { LK_MODEL, LK_CONFIG };
enum { UP_IDLE, UP_DATA };

static float sr = 48000.0f;

/* Shared state. Every field is a single-writer 32-bit value; audio takes an
 * acquire snapshot, holds a reader count on the bank it uses, then verifies
 * the snapshot before touching samples. */
static nam_bank banks[NAM_SLOTS][NAM_BANKS];
static int g_state[NAM_SLOTS];          /* bank bit + enabled bit */
static int g_level[NAM_SLOTS];          /* thousandths: 0..2000 */
static int g_readers[NAM_SLOTS][NAM_BANKS];
static int g_chain = NAM_SLOTS;
static int g_master = 1;
static char g_names[NAM_SLOTS][NAM_MAX_NAME];
static int g_writing;                   /* 0 = idle; otherwise slot * NAM_BANKS + bank + 1 */

/* Control-flow-only UI state. */
static int ui_mode = UI_CHAIN, sel_slot, sel_entry, help;
static char status[128];
static char cur_dir[VIBE_MEDIA_PATH];
static char entries[24][128];
static int nentries, entry_top;
static int src_want = 1, list_want;
static float ui_levels[NAM_SLOTS];
static float ui_chain_f = (float)NAM_SLOTS;

/* Control-flow-only loader state. */
static int load_state = L_IDLE, load_slot, load_bank, load_len, load_kind = LK_MODEL;
static uint64_t load_off, load_size;
static char load_path[VIBE_MEDIA_PATH];
static char load_name[128];
static uint8_t filebuf[NAM_MAX_FILE + 1];

/* A config load queues one model per slot; each one still swaps its own bank. */
static nam_chain_cfg cfg;
static char cfg_base[VIBE_MEDIA_PATH];
static int cfg_next, cfg_active, cfg_failures;
static char src_keys[16][48];
static int nsrc;

/* Bytes from the Editor page: chunked upload into the same static file buffer. */
static int up_state = UP_IDLE, up_slot, up_kind, up_off, up_len;
static char up_name[128];
static uint8_t ed_out[ED_OUT_MAX];
static int ed_out_len, ed_pending;

static const char *const ON_OFF[] = { "OFF", "ON" };
#define PLEVEL(n) { "slot" #n "_level", "Slot " #n " Level", 0.0f, 2.0f, 1.0f, "", 0, 0 }
#define PBYPASS(n) { "slot" #n "_bypass", "Slot " #n " Bypass", 0.0f, 1.0f, 0.0f, "", 2, ON_OFF }
static const vibe_param PARAMS[] = {
  PLEVEL(1), PLEVEL(2), PLEVEL(3), PLEVEL(4), PLEVEL(5), PLEVEL(6), PLEVEL(7), PLEVEL(8),
  PBYPASS(1), PBYPASS(2), PBYPASS(3), PBYPASS(4), PBYPASS(5), PBYPASS(6), PBYPASS(7), PBYPASS(8),
  { "chain_slots", "Chain Slots", 1.0f, (float)NAM_SLOTS, (float)NAM_SLOTS, "", 0, 0 }
};

static const char *const HELP[] = {
  "F1-F6", "select slot 1-6", "K1", "clear the selected slot",
  "K2", "bypass the selected slot", "K3 / K4", "level down / up",
  "K5", "open the media browser", "K6", "enable every slot",
  "DATA / KNOB 1", "select a slot or a file", "KNOB 2 / VE_A", "level / chain length",
  "RETURN", "up one folder", "MENU", "chain / browser",
  "LEFT / RIGHT", "previous / next slot", "REC / STOP / PLAY", "reset levels / chain off / on",
  "HOME", "this overview"
};

static int aget(int *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void aset(int *p, int v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static int sget(int *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static void sset(int *p, int v) { __atomic_store_n(p, v, __ATOMIC_SEQ_CST); }

static void work(void);
static void cfg_advance(void);
static void ed_queue_status(void);
static void ed_flush(void);

/* ---- tiny string helpers (no libc) ------------------------------------------ */

static int scpy(char *d, const char *s, int max)
{
  int n = 0;
  if (!d || max <= 0) return 0;
  if (!s) { d[0] = 0; return 0; }
  while (s[n] && n < max - 1) { d[n] = s[n]; n++; }
  d[n] = 0;
  return n;
}

static int scat(char *d, const char *s, int max)
{
  int n = 0;
  while (d[n] && n < max) n++;
  if (n >= max - 1) return n;
  return n + scpy(d + n, s, max - n);
}

static const char *field(const char *line, int k)
{
  while (k-- > 0) {
    while (*line && *line != '\t') line++;
    if (*line) line++;
  }
  return line;
}

static int field_copy(const char *line, int k, char *dst, int max)
{
  const char *s = field(line, k);
  int n = 0;
  if (!dst || max <= 0) return 0;
  while (s[n] && s[n] != '\t' && n < max - 1) { dst[n] = s[n]; n++; }
  dst[n] = 0;
  return n;
}

static int entry_is_dir(int i)
{
  return cur_dir[0] ? entries[i][0] == 'd' : 1;
}

static void status_num(const char *a, int n, const char *b)
{
  char t[24];
  scpy(status, a, sizeof status);
  scat(status, vg_itoa(n, t), sizeof status);
  scat(status, b, sizeof status);
}

static void log2(const char *a, const char *b)
{
  char m[272];
  scpy(m, a, sizeof m);
  scat(m, b, sizeof m);
  vibe_log(m);
}

static const char *base_of(const char *p)
{
  const char *b = p, *q;
  for (q = p; *q; q++) if (*q == '/') b = q + 1;
  return b;
}

static int ext_is(const char *p, const char *ext)
{
  const char *dot = 0, *q;
  for (q = p; *q; q++) if (*q == '.') dot = q;
  if (!dot) return 0;
  dot++;
  while (*dot && *ext) {
    char a = *dot, b = *ext;
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (a != b) return 0;
    dot++; ext++;
  }
  return *dot == 0 && *ext == 0;
}

static int streq_n(const char *a, const char *b, int n)
{
  int i;
  for (i = 0; i < n; i++) if (a[i] != b[i]) return 0;
  return 1;
}

static void parse_sources(const char *buf, int len)
{
  const char *p = buf, *end = buf + len;
  nsrc = 0;
  while (p < end && nsrc < (int)(sizeof src_keys / sizeof src_keys[0])) {
    const char *nl = p;
    while (nl < end && *nl != '\n') nl++;
    if (nl > p && field_copy(p, 0, src_keys[nsrc], sizeof src_keys[0])) nsrc++;
    p = nl < end ? nl + 1 : nl;
  }
}

static int media_absolute(const char *p)
{
  int n = 0, k, m;
  while (p[n] && p[n] != '/') n++;
  if (!p[n] || n < 1 || n >= (int)sizeof src_keys[0]) return 0;
  for (k = 0; k < nsrc; k++) {
    m = 0;
    while (src_keys[k][m]) m++;
    if (m == n && streq_n(p, src_keys[k], n)) return 1;
  }
  return 0;
}

static void cfg_resolve(const char *rel, char *out, int max)
{
  if (media_absolute(rel)) { scpy(out, rel, max); return; }
  if (cfg_base[0]) scpy(out, cfg_base, max);
  else if (nsrc > 0) scpy(out, src_keys[0], max);
  else out[0] = 0;
  if (out[0]) scat(out, "/", max);
  scat(out, rel, max);
}

static void ed_send(const uint8_t *b, int n)
{
  if (n < 1 || n > ED_OUT_MAX) return;
  for (int i = 0; i < n; i++) ed_out[i] = b[i];
  ed_out_len = n;
  ed_pending = 1;
}

static void ed_flush(void)
{
  if (!ed_pending) return;
  if (vibe_editor_post(ed_out, ed_out_len) == 0) ed_pending = 0;
}

static void ed_queue_status(void)
{
  char t[32], line[ED_OUT_MAX];
  int n = 0;
  line[0] = 0;
  scpy(line, status, sizeof line);
  for (int i = 0; i < NAM_SLOTS; i++) {
    scat(line, "\n", sizeof line);
    vg_itoa(i + 1, t);
    scat(line, t, sizeof line);
    scat(line, ":", sizeof line);
    scat(line, g_names[i], sizeof line);
  }
  while (line[n]) n++;
  ed_out[0] = 2;
  for (int i = 0; i < n; i++) ed_out[1 + i] = (uint8_t)line[i];
  ed_send(ed_out, 1 + n);
}

/* ---- shared-state helpers (control flow) ------------------------------------ */

static void set_level(int slot, int v)
{
  if (v < 0) v = 0;
  if (v > 2000) v = 2000;
  aset(&g_level[slot], v);
  vibe_param_set(slot, (float)v * 0.001f);
}

static void set_chain(int n)
{
  if (n < 1) n = 1;
  if (n > NAM_SLOTS) n = NAM_SLOTS;
  aset(&g_chain, n);
  ui_chain_f = (float)n;
  vibe_param_set(NAM_SLOTS * 2, (float)n);
}

static void apply_param(int id, float value)
{
  if (id >= 0 && id < NAM_SLOTS) {
    int v = (int)(value * 1000.0f + 0.5f);
    if (v < 0) v = 0;
    if (v > 2000) v = 2000;
    aset(&g_level[id], v);
    ui_levels[id] = (float)v * 0.001f;
  } else if (id >= NAM_SLOTS && id < NAM_SLOTS * 2) {
    int s = id - NAM_SLOTS, st = aget(&g_state[s]);
    aset(&g_state[s], ST_MAKE(ST_BANK(st), value < 0.5f));
  } else if (id == NAM_SLOTS * 2) {
    set_chain((int)(value + 0.5f));
  }
}

/* ---- browser / loader ------------------------------------------------------- */

static void parse_lines(const char *buf, int len)
{
  const char *p = buf, *end = buf + len;
  nentries = 0;
  while (p < end && nentries < 24) {
    const char *nl = p;
    int n;
    while (nl < end && *nl != '\n') nl++;
    n = (int)(nl - p);
    if (n > 127) n = 127;
    for (int i = 0; i < n; i++) entries[nentries][i] = p[i];
    entries[nentries][n] = 0;
    nentries++;
    p = nl < end ? nl + 1 : nl;
  }
  if (sel_entry >= nentries) sel_entry = nentries > 0 ? nentries - 1 : 0;
  if (sel_entry < 0) sel_entry = 0;
  if (sel_entry < entry_top) entry_top = sel_entry;
  if (sel_entry >= entry_top + UI_ROWS) entry_top = sel_entry - UI_ROWS + 1;
}

static void open_browser(void)
{
  ui_mode = UI_BROWSER;
  cur_dir[0] = 0;
  nentries = 0;
  sel_entry = entry_top = 0;
  src_want = 1;
  list_want = 0;
  scpy(status, "choose a .nam model or .wav IR", sizeof status);
}

static void up(void)
{
  int n;
  if (ui_mode != UI_BROWSER) return;
  if (!cur_dir[0]) { ui_mode = UI_CHAIN; scpy(status, "chain view", sizeof status); return; }
  n = 0;
  while (cur_dir[n]) n++;
  while (n > 0 && cur_dir[n - 1] != '/') n--;
  if (n > 0) cur_dir[n - 1] = 0;
  else cur_dir[0] = 0;
  nentries = 0;
  sel_entry = entry_top = 0;
  src_want = cur_dir[0] ? 0 : 1;
  list_want = cur_dir[0] ? 1 : 0;
  scpy(status, cur_dir[0] ? cur_dir : "media sources", sizeof status);
}

static void start_load_at(const char *path, int slot, int kind)
{
  if (!path || !path[0]) return;
  if (load_state != L_IDLE) { scpy(status, "loader busy", sizeof status); ed_queue_status(); return; }
  if (slot < 0 || slot >= NAM_SLOTS) return;
  scpy(load_path, path, sizeof load_path);
  scpy(load_name, base_of(path), sizeof load_name);
  load_slot = slot;
  load_bank = 1 - ST_BANK(aget(&g_state[slot]));
  load_off = load_len = 0;
  load_size = 0;
  load_kind = kind;
  load_state = L_STAT;
  if (kind == LK_CONFIG) {
    cfg_active = 0;
    scpy(status, "reading chain config", sizeof status);
  } else {
    status_num("loading ", slot + 1, "");
    scat(status, ": ", sizeof status);
    scat(status, load_name, sizeof status);
  }
  ed_queue_status();
  work();
}

static void start_load(const char *path)
{
  start_load_at(path, sel_slot, LK_MODEL);
}

static void cfg_advance(void)
{
  char path[VIBE_MEDIA_PATH];
  int slot;
  if (!cfg_active) return;
  while (cfg_next < NAM_SLOTS && !cfg.file[cfg_next][0]) cfg_next++;
  if (cfg_next >= NAM_SLOTS) {
    cfg_active = 0;
    {
      char t[24];
      scpy(status, "config ", sizeof status);
      scat(status, vg_itoa(cfg.slots - cfg_failures, t), sizeof status);
      scat(status, "/", sizeof status);
      scat(status, vg_itoa(cfg.slots, t), sizeof status);
      scat(status, " slots ready", sizeof status);
    }
    log2("nam config ok: ", cfg.name);
    ed_queue_status();
    return;
  }
  slot = cfg_next++;
  cfg_resolve(cfg.file[slot], path, sizeof path);
  start_load_at(path, slot, LK_MODEL);
}

static void start_clear(int slot)
{
  if (load_state != L_IDLE) { scpy(status, "loader busy", sizeof status); ed_queue_status(); return; }
  if (slot < 0 || slot >= NAM_SLOTS) return;
  load_slot = slot;
  load_bank = 1 - ST_BANK(aget(&g_state[slot]));
  load_kind = LK_MODEL;
  cfg_active = 0;
  load_state = L_CLEAR;
  status_num("clearing slot ", slot + 1, "");
  ed_queue_status();
  work();
}

static int readers_busy(int slot, int bank)
{
  return sget(&g_readers[slot][bank]) != 0;
}

static void fail_load(const char *why)
{
  sset(&g_writing, 0);
  load_state = L_IDLE;
  scpy(status, why, sizeof status);
  log2("nam load failed: ", why);
  if (cfg_active) {
    cfg_failures++;
    ed_queue_status();
    cfg_advance();
  } else {
    ed_queue_status();
  }
}

static void parse_loaded_file(void)
{
  nam_bank *b = &banks[load_slot][load_bank];
  int r;

  if (load_kind == LK_CONFIG) {
    nam_chain_cfg parsed;
    char t[24];
    int i, n, last = -1;
    if (nam_cfg_parse((const char *)filebuf, load_len, &parsed) != 0) {
      fail_load("invalid chain config");
      return;
    }
    cfg = parsed;
    n = 0;
    while (load_path[n]) { if (load_path[n] == '/') last = n; n++; }
    if (last >= 0) {
      for (i = 0; i < last; i++) cfg_base[i] = load_path[i];
      cfg_base[last] = 0;
    } else cfg_base[0] = 0;

    for (i = 0; i < NAM_SLOTS; i++) {
      set_level(i, (int)(cfg.level[i] * 1000.0f + 0.5f));
      aset(&g_state[i], ST_MAKE(ST_BANK(aget(&g_state[i])), cfg.on[i]));
      vibe_param_set(NAM_SLOTS + i, cfg.on[i] ? 0.0f : 1.0f);
      ui_levels[i] = cfg.level[i];
    }
    set_chain(cfg.chain);
    scpy(status, "config ", sizeof status);
    scat(status, cfg.name, sizeof status);
    scat(status, ": ", sizeof status);
    scat(status, vg_itoa(cfg.slots, t), sizeof status);
    scat(status, " slot(s)", sizeof status);
    sset(&g_writing, 0);
    load_state = L_IDLE;
    cfg_next = cfg_failures = 0;
    cfg_active = 1;
    log2("nam config loaded: ", cfg.name);
    ed_queue_status();
    cfg_advance();
    return;
  }

  nam_bank_init(b, load_name);
  if (ext_is(load_name, "nam")) {
    r = nam_parse_nam(b, (const char *)filebuf, load_len, sr);
  } else if (ext_is(load_name, "wav")) {
    r = nam_parse_wav_ir(b, filebuf, load_len, sr);
  } else if (load_len >= 12 && filebuf[0] == 'R' && filebuf[1] == 'I' &&
             filebuf[8] == 'W' && filebuf[9] == 'A' && filebuf[10] == 'V' && filebuf[11] == 'E') {
    r = nam_parse_wav_ir(b, filebuf, load_len, sr);
  } else {
    fail_load("unsupported file type");
    return;
  }
  if (r != NAM_OK) {
    if (r == NAM_ERR_RATE) fail_load("model sample rate mismatch");
    else if (r == NAM_ERR_WEIGHTS) fail_load("bad model weights");
    else if (r == NAM_ERR_MEMORY) fail_load("model too large");
    else if (r == NAM_ERR_ARCH) fail_load("unsupported architecture");
    else fail_load("invalid model file");
    return;
  }
  r = nam_alloc_runtime(b);
  if (r != NAM_OK) { fail_load("no room for model state"); return; }
  r = nam_prewarm(b, (int)sr);
  if (r != NAM_OK) { fail_load("model prewarm failed"); return; }

  scpy(g_names[load_slot], b->d.name, sizeof g_names[0]);
  if (!g_names[load_slot][0]) scpy(g_names[load_slot], load_name, sizeof g_names[0]);
  aset(&g_state[load_slot], ST_MAKE(load_bank, 1));
  sset(&g_writing, 0);
  load_state = L_IDLE;
  status_num("slot ", load_slot + 1, ": ");
  scat(status, g_names[load_slot], sizeof status);
  log2("nam load ok: ", g_names[load_slot]);
  ed_queue_status();
  if (cfg_active) cfg_advance();
}

static void open_sel(void)
{
  char path[VIBE_MEDIA_PATH];
  char name[128];
  if (ui_mode == UI_CHAIN) { open_browser(); return; }
  if (sel_entry < 0 || sel_entry >= nentries) return;
  field_copy(entries[sel_entry], cur_dir[0] ? 2 : 0, name, sizeof name);
  scpy(path, cur_dir, sizeof path);
  if (path[0]) scat(path, "/", sizeof path);
  scat(path, name, sizeof path);
  if (entry_is_dir(sel_entry)) {
    scpy(cur_dir, path, sizeof cur_dir);
    nentries = 0;
    sel_entry = entry_top = 0;
    list_want = 1;
    scpy(status, cur_dir, sizeof status);
  } else if (ext_is(name, "json") || ext_is(name, "cfg")) {
    start_load_at(path, sel_slot, LK_CONFIG);
  } else {
    start_load(path);
  }
}

static void move_sel(int d)
{
  int n = ui_mode == UI_BROWSER ? nentries : NAM_SLOTS;
  int cur = ui_mode == UI_BROWSER ? sel_entry : sel_slot;
  if (n <= 0) return;
  cur += d;
  if (cur < 0) cur = 0;
  if (cur >= n) cur = n - 1;
  if (ui_mode == UI_BROWSER) {
    sel_entry = cur;
    if (sel_entry < entry_top) entry_top = sel_entry;
    if (sel_entry >= entry_top + UI_ROWS) entry_top = sel_entry - UI_ROWS + 1;
    char count[16];
    status_num("file ", cur + 1, "");
    scat(status, " / ", sizeof status);
    scat(status, vg_itoa(n, count), sizeof status);
  } else {
    sel_slot = cur;
    status_num("slot ", cur + 1, " selected");
  }
}

static void work(void)
{
  static char listbuf[4096];
  int r, i;

  if (src_want) {
    r = vibe_media_sources(listbuf, sizeof listbuf - 1);
    if (r == VIBE_MEDIA_PENDING) return;
    src_want = 0;
    if (r < 0) {
      nentries = 0;
      scpy(status, "this host has no media", sizeof status);
      return;
    }
    listbuf[r] = 0;
    parse_sources(listbuf, r);
    if (ui_mode == UI_BROWSER && !cur_dir[0]) {
      parse_lines(listbuf, r);
      scpy(status, nentries ? "pick a media source" : "no media sources", sizeof status);
    } else if (cur_dir[0]) {
      list_want = 1;
    }
  }

  if (list_want && ui_mode == UI_BROWSER && cur_dir[0]) {
    r = vibe_media_list(cur_dir, 0, listbuf, sizeof listbuf - 1);
    if (r == VIBE_MEDIA_PENDING) return;
    list_want = 0;
    if (r < 0) {
      scpy(status, "folder is gone", sizeof status);
      up();
      return;
    }
    listbuf[r] = 0;
    parse_lines(listbuf, r);
    status_num("folder: ", nentries, " entries");
  }

  if (load_state == L_STAT) {
    uint64_t bytes = 0;
    int64_t mtime = 0;
    r = vibe_media_stat(load_path, &bytes, &mtime);
    if (r == VIBE_MEDIA_PENDING) return;
    if (r < 0 || bytes == 0) { fail_load("file is gone or empty"); return; }
    if (bytes > NAM_MAX_FILE) { fail_load("file is over 1 MB"); return; }
    load_size = bytes;
    load_state = L_READ;
  }

  if (load_state == L_READ) {
    for (i = 0; i < LOAD_READS_PER_TICK; i++) {
      int chunk = LOAD_READ_CHUNK, left = (int)(load_size - load_off);
      if (left < chunk) chunk = left;
      if (chunk <= 0) { load_state = L_APPLY; break; }
      r = vibe_media_read(load_path, load_off, filebuf + load_off, chunk);
      if (r == VIBE_MEDIA_PENDING) break;
      if (r < 0) { fail_load("file was removed"); return; }
      if (r == 0) { load_state = L_APPLY; break; }
      load_off += (uint64_t)r;
      load_len = (int)load_off;
      status_num("loading ", load_len / 1024, " KB");
    }
  }

  /* Claim the target bank before waiting for readers. Audio checks the claim
   * after taking its reader count, so a reader can never slip between the
   * "no readers" check and the bank write. */
  if (load_state == L_APPLY || load_state == L_CLEAR) {
    sset(&g_writing, load_slot * NAM_BANKS + load_bank + 1);
    if (readers_busy(load_slot, load_bank)) return;
    if (load_state == L_CLEAR) {
      nam_bank_init(&banks[load_slot][load_bank], "");
      scpy(g_names[load_slot], "EMPTY", sizeof g_names[0]);
      aset(&g_state[load_slot], ST_MAKE(load_bank, 0));
      load_state = L_IDLE;
      sset(&g_writing, 0);
      status_num("slot ", load_slot + 1, " cleared");
      log2("nam clear ok: slot ", vg_itoa(load_slot + 1, listbuf));
    } else {
      filebuf[load_len] = 0;
      parse_loaded_file();
    }
  }
}

/* ---- controls --------------------------------------------------------------- */

static void toggle_bypass(int slot)
{
  int st = aget(&g_state[slot]), on = !ST_ON(st);
  aset(&g_state[slot], ST_MAKE(ST_BANK(st), on));
  vibe_param_set(NAM_SLOTS + slot, on ? 0.0f : 1.0f);
  status_num("slot ", slot + 1, on ? " bypassed" : " active");
}

static void reset_levels(void)
{
  for (int i = 0; i < NAM_SLOTS; i++) set_level(i, 1000);
  scpy(status, "levels reset", sizeof status);
}

static void enable_all(void)
{
  for (int i = 0; i < NAM_SLOTS; i++) {
    int st = aget(&g_state[i]);
    aset(&g_state[i], ST_MAKE(ST_BANK(st), 1));
    vibe_param_set(NAM_SLOTS + i, 0.0f);
  }
  aset(&g_master, 1);
  scpy(status, "all slots enabled", sizeof status);
}

static void handle_focus(int id)
{
  if (id >= 0 && id < NAM_SLOTS) { sel_slot = id; status_num("slot ", id + 1, " selected"); return; }
  if (id == 8) { open_browser(); return; }
  if (id == 9) { start_clear(sel_slot); return; }
  if (id == 10) { toggle_bypass(sel_slot); return; }
}

static void handle_value(int id)
{
  if (id >= 20 && id < 20 + NAM_SLOTS) {
    int slot = id - 20, v = (int)(ui_levels[slot] * 1000.0f + 0.5f);
    set_level(slot, v);
    status_num("slot ", slot + 1, " level changed");
  } else if (id == 30) {
    set_chain((int)(ui_chain_f + 0.5f));
    status_num("chain slots: ", aget(&g_chain), "");
  }
}

static uint32_t rd32le(const uint8_t *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void path_from_bytes(const uint8_t *b, int n, char *dst, int max)
{
  int i = 0;
  if (max < 1) return;
  while (i < n && i < max - 1 && b[i]) { dst[i] = (char)b[i]; i++; }
  dst[i] = 0;
}

static void handle_editor_data(const uint8_t *b, int n)
{
  int cmd, len, i;
  uint32_t off;
  char path[VIBE_MEDIA_PATH];

  if (!b || n < 1) return;
  cmd = b[0];
  if (cmd == 0x20) { ed_queue_status(); return; }

  if (cmd == 0x10) {
    if (n < 8 || b[7] > 127 || n < 8 + b[7]) {
      scpy(status, "bad upload header", sizeof status); ed_queue_status(); return;
    }
    if (load_state != L_IDLE || up_state != UP_IDLE || b[1] >= NAM_SLOTS ||
        (b[2] != 0 && b[2] != 1)) {
      scpy(status, "loader or upload busy", sizeof status); ed_queue_status(); return;
    }
    len = (int)rd32le(b + 3);
    if (len < 1 || len > NAM_MAX_FILE) {
      scpy(status, "file is over 1 MB", sizeof status); ed_queue_status(); return;
    }
    for (i = 0; i < b[7]; i++) up_name[i] = (char)b[8 + i];
    up_name[b[7]] = 0;
    up_slot = b[1];
    up_kind = b[2] ? LK_CONFIG : LK_MODEL;
    up_len = len;
    up_off = 0;
    up_state = UP_DATA;
    if (len < 1024) {
      char t[24];
      scpy(status, "uploading ", sizeof status);
      scat(status, vg_itoa(len, t), sizeof status);
      scat(status, " bytes", sizeof status);
    } else status_num("uploading ", len / 1024, " KB");
    ed_queue_status();
    return;
  }

  if (cmd == 0x11) {
    int take;
    if (n < 5 || up_state != UP_DATA) return;
    off = rd32le(b + 1);
    take = n - 5;
    if ((int)off != up_off || take < 0 || up_off + take > up_len) {
      scpy(status, "upload out of order", sizeof status);
      up_state = UP_IDLE;
      ed_queue_status();
      return;
    }
    for (i = 0; i < take; i++) filebuf[up_off + i] = b[5 + i];
    up_off += take;
    return;
  }

  if (cmd == 0x12) {
    if (up_state != UP_DATA) return;
    if (up_off != up_len) {
      scpy(status, "upload incomplete", sizeof status);
      up_state = UP_IDLE;
      ed_queue_status();
      return;
    }
    filebuf[up_len] = 0;
    scpy(load_name, up_name, sizeof load_name);
    load_slot = up_slot;
    load_bank = 1 - ST_BANK(aget(&g_state[up_slot]));
    load_off = load_len = up_len;
    load_size = (uint64_t)up_len;
    load_kind = up_kind;
    load_path[0] = 0;
    up_state = UP_IDLE;
    if (up_kind == LK_CONFIG) cfg_active = 0;
    load_state = L_APPLY;
    scpy(status, "parsing uploaded file", sizeof status);
    ed_queue_status();
    work();
    return;
  }

  if (cmd == 0x13) {
    up_state = UP_IDLE;
    scpy(status, "upload cancelled", sizeof status);
    ed_queue_status();
    return;
  }

  if (cmd == 0x21) {
    path_from_bytes(b + 1, n - 1, path, sizeof path);
    start_load_at(path, sel_slot, LK_CONFIG);
    return;
  }

  if (cmd == 0x22) {
    if (n < 2 || b[1] >= NAM_SLOTS) return;
    sel_slot = b[1];
    path_from_bytes(b + 2, n - 2, path, sizeof path);
    start_load_at(path, sel_slot, LK_MODEL);
    return;
  }

  if (cmd == 0x23) {
    if (n < 2 || b[1] >= NAM_SLOTS) return;
    sel_slot = b[1];
    start_clear(b[1]);
    return;
  }

  scpy(status, "unknown editor command", sizeof status);
  ed_queue_status();
}

static void handle_button(const vibe_event *e)
{
  int id = e->id;
  if (id >= VB_F1 && id <= VB_F6) {
    sel_slot = id - VB_F1;
    status_num("slot ", sel_slot + 1, " selected");
    return;
  }
  switch (id) {
    case VB_K1: start_clear(sel_slot); break;
    case VB_K2: toggle_bypass(sel_slot); break;
    case VB_K3:
      set_level(sel_slot, aget(&g_level[sel_slot]) - 50);
      status_num("slot ", sel_slot + 1, " level down");
      break;
    case VB_K4:
      set_level(sel_slot, aget(&g_level[sel_slot]) + 50);
      status_num("slot ", sel_slot + 1, " level up");
      break;
    case VB_K5: open_browser(); break;
    case VB_K6: enable_all(); break;
    case VB_RETURN:
      if (help) help = 0;
      else {
        up();
        if (ui_mode == UI_CHAIN) scpy(status, "chain view", sizeof status);
      }
      break;
    case VB_HOME: help = !help; break;
    case VB_LEFT: move_sel(-1); break;
    case VB_MENU:
      if (ui_mode == UI_CHAIN) open_browser();
      else { ui_mode = UI_CHAIN; scpy(status, "chain view", sizeof status); }
      break;
    case VB_RIGHT: move_sel(1); break;
    case VB_REC: reset_levels(); break;
    case VB_STOP: aset(&g_master, 0); scpy(status, "chain stopped", sizeof status); break;
    case VB_PLAY: aset(&g_master, 1); scpy(status, "chain playing", sizeof status); break;
    case VB_ENTER:
    case VB_DATA_PUSH: open_sel(); break;
    default:
      status_num("button ", id + 1, "");
      break;
  }
}

void vibe_on_event(const vibe_event *e)
{
  if (!e) return;
  vf_enable(ui_mode == UI_CHAIN && !help);

  if (e->type == VIBE_EV_EDITOR_DATA) {
    handle_editor_data(vibe_editor_data(), (int)e->value);
    return;
  }

  if (e->type == VIBE_EV_MEDIA) {
    if (e->id == VIBE_MEDIA_EV_SOURCES) {
      src_want = 1;
      list_want = cur_dir[0] ? 1 : 0;
      scpy(status, e->down ? "media sources changed" : "a media source went", sizeof status);
    } else if (e->id == VIBE_MEDIA_EV_READY) {
      work();
    } else if (e->id == VIBE_MEDIA_EV_DROPPED) {
      char path[VIBE_MEDIA_PATH];
      int pad = -1, x = -1, y = -1;
      if (vibe_media_dropped(path, sizeof path, &pad, &x, &y) == 1) {
        sel_slot = pad >= 0 && pad < NAM_SLOTS ? pad : sel_slot;
        if (ext_is(path, "json") || ext_is(path, "cfg")) start_load_at(path, sel_slot, LK_CONFIG);
        else start_load(path);
      }
    }
    return;
  }

  if (e->type == VIBE_EV_PARAM) { apply_param(e->id, e->value); return; }

  {
    int id = -1, r = vf_event(e, &id);
    if (r == VF_CHANGED) { handle_value(id); return; }
    if (r == VF_PRESS) { handle_focus(id); return; }
    if (r == VF_MOVED) return;
  }

  if (e->type == VIBE_EV_BUTTON) {
    if (e->down) handle_button(e);
    return;
  }
  if (e->type == VIBE_EV_ENCODER) {
    int d = e->value > 0.0f ? 1 : (e->value < 0.0f ? -1 : 0);
    if (!d) return;
    if (ui_mode == UI_BROWSER) {
      move_sel(d);
    } else if (e->id == VE_1 || e->id == VE_DATA) {
      move_sel(d);
    } else if (e->id == VE_A) {
      set_chain(aget(&g_chain) + d);
      status_num("chain slots: ", aget(&g_chain), "");
    } else {
      set_level(sel_slot, aget(&g_level[sel_slot]) + d * 50);
      status_num("slot ", sel_slot + 1, " level changed");
    }
    return;
  }
}

/* ---- audio flow ------------------------------------------------------------- */

void vibe_on_audio(const float *in, float *out_l, float *out_r, int frames)
{
  int n = frames > VIBE_MAX_BLOCK ? VIBE_MAX_BLOCK : frames;
  int chain, master, s, i;
  if (n < 0) n = 0;
  chain = aget(&g_chain);
  master = aget(&g_master);
  if (chain < 0) chain = 0;
  if (chain > NAM_SLOTS) chain = NAM_SLOTS;

  for (i = 0; i < n; i++) {
    float v = in ? in[i] : 0.0f;
    out_l[i] = v;
    out_r[i] = v;
  }
  for (i = n; i < frames; i++) { out_l[i] = 0.0f; out_r[i] = 0.0f; }

  if (!master) return;

  for (s = 0; s < chain; s++) {
    int st = aget(&g_state[s]), retry;
    float gain = (float)aget(&g_level[s]) * 0.001f;
    if (!ST_ON(st)) continue;
    for (retry = 0; retry < 4 && ST_ON(st); retry++) {
      int bank = ST_BANK(st);
      int claim = s * NAM_BANKS + bank + 1;
      __atomic_fetch_add(&g_readers[s][bank], 1, __ATOMIC_SEQ_CST);
      if (sget(&g_writing) != claim && aget(&g_state[s]) == st) {
        nam_process(&banks[s][bank], out_l, n);
        for (i = 0; i < n; i++) out_l[i] *= gain;
        __atomic_fetch_sub(&g_readers[s][bank], 1, __ATOMIC_SEQ_CST);
        break;
      }
      __atomic_fetch_sub(&g_readers[s][bank], 1, __ATOMIC_SEQ_CST);
      st = aget(&g_state[s]);
    }
  }

  for (i = 0; i < n; i++) out_r[i] = out_l[i];
}

/* ---- drawing ---------------------------------------------------------------- */

static void draw_chain(void)
{
  int i, st;
  char t[24];
  vf_begin();
  for (i = 0; i < NAM_SLOTS; i++) {
    int y = 44 + i * 29;
    st = aget(&g_state[i]);
    if (i == sel_slot) vg_round(8, y - 3, 464, 27, 5, 0x24314A);
    vg_text(vg_itoa(i + 1, t), 18, y, VG_BOLD, i == sel_slot ? 0xFF6A1A : 0xE6EAF2, VG_LEFT);
    vg_text(g_names[i], 48, y, VG_SMALL, ST_ON(st) ? 0xE6EAF2 : 0x6B7280, VG_LEFT);
    vg_text(ST_ON(st) ? (i == sel_slot ? "ACTIVE" : "") : "BYP",
            300, y, VG_SMALL, ST_ON(st) ? 0x6EE7A8 : 0xF59E8B, VG_LEFT);
    vg_rect(354, y + 4, 74, 10, 0x172033);
    vg_rect(354, y + 4, (int)(74.0f * ui_levels[i] * 0.5f), 10, 0x3FA9F5);
    vf_button(i, 8, y - 3, 330, 27);
    vf_value(20 + i, 354, y, 74, 20, &ui_levels[i], 0.0f, 2.0f, 0.05f);
  }
  vg_frame(8, 272, 220, 20, 1, 0x374151);
  vg_text("BROWSE", 16, 275, VG_SMALL, 0xFF6A1A, VG_LEFT);
  vf_button(8, 8, 272, 220, 20);
  vg_frame(238, 272, 220, 20, 1, 0x374151);
  vg_text("CLEAR", 246, 275, VG_SMALL, 0xF59E8B, VG_LEFT);
  vf_button(9, 238, 272, 220, 20);
  vg_frame(468, 272, 4, 20, 1, 0x374151);
  vf_button(10, 8, 272, 464, 20);
  vf_end(0xFF6A1A);
}

static void draw_browser(void)
{
  int i, y, n = nentries;
  char name[128];
  if (sel_entry < entry_top) entry_top = sel_entry;
  if (sel_entry >= entry_top + UI_ROWS) entry_top = sel_entry - UI_ROWS + 1;
  for (i = 0; i < UI_ROWS && i + entry_top < n; i++) {
    int k = i + entry_top;
    y = 78 + i * 23;
    if (k == sel_entry) vg_round(8, y - 3, 464, 21, 4, 0x24314A);
    vg_text(entry_is_dir(k) ? ">" : " ", 18, y, VG_SMALL, 0x3FA9F5, VG_LEFT);
    field_copy(entries[k], cur_dir[0] ? 2 : 0, name, sizeof name);
    vg_text(name, 36, y, VG_SMALL, k == sel_entry ? 0xFF6A1A : 0xE6EAF2, VG_LEFT);
    if (!entry_is_dir(k) && cur_dir[0]) {
      field_copy(entries[k], 1, name, sizeof name);
      vg_text(name, 462, y, VG_SMALL, 0x7B8496, VG_RIGHT);
    }
  }
}

void vibe_on_draw(uint16_t *fb)
{
  char t[32];
  work();
  ed_flush();
  vg_begin(fb);
  vf_enable(ui_mode == UI_CHAIN && !help);
  vibe_link_page(help ? "CONTROLS" : ui_mode == UI_BROWSER ? "MEDIA" : "NAM CHAIN");
  for (int i = 0; i < NAM_SLOTS; i++) ui_levels[i] = (float)aget(&g_level[i]) * 0.001f;
  ui_chain_f = (float)aget(&g_chain);

  if (help) { vf_enable(0); vg_controls("NAM CHAIN", HELP, sizeof HELP / sizeof HELP[0] / 2); return; }

  vg_clear(0x0B1220);
  vg_text("NAM CHAIN", 16, 8, VG_BIG, 0xFF6A1A, VG_LEFT);
  vg_ftoa(sr, 0, t);
  scat(t, " Hz", sizeof t);
  vg_text(t, 464, 14, VG_SMALL, 0x7B8496, VG_RIGHT);
  vg_rect(0, 36, 480, 1, 0x374151);

  if (ui_mode == UI_CHAIN) {
    vg_text("8 SERIAL SLOTS", 16, 39, VG_SMALL, 0x7B8496, VG_LEFT);
    vg_text(aget(&g_master) ? "ON" : "OFF", 464, 39, VG_SMALL,
            aget(&g_master) ? 0x6EE7A8 : 0xF59E8B, VG_RIGHT);
    draw_chain();
  } else {
    vg_text("SLOT ", 16, 39, VG_SMALL, 0x7B8496, VG_LEFT);
    vg_text(vg_itoa(sel_slot + 1, t), 52, 39, VG_SMALL, 0xFF6A1A, VG_LEFT);
    vg_text(cur_dir[0] ? cur_dir : "SOURCES", 80, 39, VG_SMALL, 0xE6EAF2, VG_LEFT);
    draw_browser();
  }

  vg_text(status, 16, 300, VG_SMALL, 0x9CA3AF, VG_LEFT);
  vibe_link_encoder(VE_1, "SLOT", vg_itoa(sel_slot + 1, t));
  vibe_link_encoder(VE_2, "LEVEL", vg_ftoa(ui_levels[sel_slot], 2, t));
  vibe_link_encoder(VE_A, "CHAIN", vg_itoa(aget(&g_chain), t));
}

/* ---- init ------------------------------------------------------------------- */

void vibe_on_init(float sample_rate)
{
  sr = sample_rate;
  for (int s = 0; s < NAM_SLOTS; s++) {
    char label[16], num[16];
    vg_itoa(s + 1, num);
    scpy(label, "SLOT ", sizeof label);
    scat(label, num, sizeof label);
    for (int b = 0; b < NAM_BANKS; b++) {
      nam_bank_init(&banks[s][b], label);
    }
    scpy(g_names[s], "EMPTY", sizeof g_names[0]);
    aset(&g_state[s], ST_MAKE(0, 1));
    aset(&g_level[s], 1000);
    ui_levels[s] = 1.0f;
    for (int b = 0; b < NAM_BANKS; b++) aset(&g_readers[s][b], 0);
  }
  aset(&g_chain, NAM_SLOTS);
  aset(&g_master, 1);
  ui_chain_f = (float)NAM_SLOTS;
  sel_slot = 0;
  sel_entry = entry_top = 0;
  ui_mode = UI_CHAIN;
  help = 0;
  load_state = L_IDLE;
  load_kind = LK_MODEL;
  cfg_active = cfg_next = cfg_failures = 0;
  cfg_base[0] = 0;
  nsrc = 0;
  up_state = UP_IDLE;
  ed_pending = ed_out_len = 0;
  src_want = 1;
  list_want = 0;
  scpy(status, "ready - K5 opens the media browser", sizeof status);

  vibe_params(PARAMS, sizeof PARAMS / sizeof PARAMS[0]);
  vibe_editor_accent(0xFF6A1A);
  vibe_label(VB_F1, "SLOT 1");
  vibe_label(VB_F2, "SLOT 2");
  vibe_label(VB_F3, "SLOT 3");
  vibe_label(VB_F4, "SLOT 4");
  vibe_label(VB_F5, "SLOT 5");
  vibe_label(VB_F6, "SLOT 6");
  vibe_label(VB_K1, "CLEAR");
  vibe_label(VB_K2, "BYPASS");
  vibe_label(VB_K3, "LVL-");
  vibe_label(VB_K4, "LVL+");
  vibe_label(VB_K5, "MEDIA");
  vibe_label(VB_K6, "ALL ON");
  vf_mode(VF_ON_HOLD);
  vf_clicks(1);
  vibe_request(VIBE_REQ_AUDIO_INPUT);

  {
    char path[VIBE_MEDIA_PATH];
    int pad = -1, x = -1, y = -1;
    if (vibe_media_dropped(path, sizeof path, &pad, &x, &y) == 1) {
      if (pad >= 0 && pad < NAM_SLOTS) sel_slot = pad;
      if (ext_is(path, "json") || ext_is(path, "cfg")) start_load_at(path, sel_slot, LK_CONFIG);
      else start_load(path);
    }
  }
  work();
}
