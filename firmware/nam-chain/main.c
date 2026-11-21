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
#include "fx.h"

VIBE_PARALLEL_AUDIO

#define ST_BANK(s)  ((s) & 1)
#define ST_ON(s)    (((s) >> 1) & 1)
#define ST_MAKE(b,o) (((b) & 1) | ((o) ? 2 : 0))

#define LOAD_READ_CHUNK 16384
#define LOAD_READS_PER_TICK 8
#define UI_ROWS 8
#define ED_CHUNK 2048
#define ED_OUT_MAX 512

/* One 128-frame block at 48 kHz has 2.67 ms. A WaveNet slot costs ~13k weighted
 * MACs/sample here, a full-length IR ~16k; two such slots fit with headroom.
 * The 96 kHz budget is half as large because the block arrives twice as often. */
#define DSP_BUDGET_48K 32000

enum { UI_TONE, UI_CHAIN, UI_BROWSER, UI_FX };
enum { L_IDLE, L_STAT, L_READ, L_APPLY, L_CLEAR };
enum { LK_MODEL, LK_CONFIG };
enum { UP_IDLE, UP_DATA };
enum { SV_IDLE, SV_CREATE, SV_APPEND, SV_CLOSE, SV_WAIT };
enum { FX_GATE, FX_COMP, FX_MOD, FX_DELAY, FX_REVERB, FX_N };

/* DAW / Editor parameter ids. */
enum {
  P_SLOT_LEVEL = 0,
  P_SLOT_BYPASS = NAM_SLOTS,
  P_CHAIN = NAM_SLOTS * 2,
  P_EQ_BASS, P_EQ_MID, P_EQ_TREBLE,
  P_GATE, P_COMP, P_DELAY_MIX, P_DELAY_MS, P_DELAY_FB,
  P_MOD_TYPE, P_MOD_RATE, P_MOD_DEPTH, P_MOD_MIX,
  P_REVERB_MIX, P_REVERB_ROOM, P_FX_ON,
  P_COUNT
};
#define P_FX_FIRST P_EQ_BASS
#define P_FX_LAST  P_FX_ON

/* Tone3000-inspired palette: charcoal panels, warm amber accent. */
#define C_BG     0x0B0F17
#define C_PANEL  0x151C2A
#define C_PANEL2 0x202A3C
#define C_ACC    0xF0A64A
#define C_FG     0xE9EEF7
#define C_MUTED  0x8B95A7
#define C_DIM    0x5B6577
#define C_GREEN  0x6EE7A8
#define C_RED    0xFF6B6B
#define C_BLUE   0x5AB6FF

static float sr = 48000.0f;

/* Shared state. Every field is a single-writer 32-bit value; audio takes an
 * acquire snapshot, holds a reader count on the bank it uses, then verifies
 * the snapshot before touching samples. */
static nam_bank banks[NAM_SLOTS][NAM_BANKS];
static int g_state[NAM_SLOTS];          /* bank bit + enabled bit */
static int g_level[NAM_SLOTS];          /* thousandths: 0..2000 */
static int g_cost[NAM_SLOTS];            /* estimated weighted MACs/sample */
static int g_readers[NAM_SLOTS][NAM_BANKS];
static int g_chain = NAM_SLOTS;
static int g_dsp_limit = NAM_SLOTS;      /* slots the audio flow may actually run */
static int g_master = 1;
static char g_names[NAM_SLOTS][NAM_MAX_NAME];
static int g_writing;                   /* 0 = idle; otherwise slot * NAM_BANKS + bank + 1 */
/* Post-chain FX parameters, indexed by id - P_FX_FIRST. Every entry is a
 * single-writer 32-bit value read atomically by either flow. */
static int g_fx[P_COUNT - P_FX_FIRST];

/* Control-flow-only UI state. */
static int ui_mode = UI_TONE, sel_slot, sel_entry, help;
static int sel_band, fx_sel;
static char status[128];
static char cur_dir[VIBE_MEDIA_PATH];
static char entries[24][128];
static int nentries, entry_top;
static int src_want = 1, list_want;
static float ui_levels[NAM_SLOTS];
static float ui_chain_f = (float)NAM_SLOTS;
static float ui_eq_f[3];
static float ui_fx_f[3];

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

/* Patch persistence (alternative to transient RAM uploads): save config/files
 * to host media and optionally autoload the last saved config on startup. */
static char slot_src_path[NAM_SLOTS][VIBE_MEDIA_PATH];
static char cfg_path[VIBE_MEDIA_PATH];
static char autoload_path[VIBE_MEDIA_PATH];
static int autoload_pending;
static int save_state = SV_IDLE, save_handle = -1, save_off, save_len;
static int save_set_autoload, save_wait_handle;
static char save_wish[96];
static char save_path[VIBE_MEDIA_PATH];
static char savebuf[4096];

static const char *const ON_OFF[] = { "OFF", "ON" };
static const char *const MOD_KINDS[] = { "OFF", "CHORUS", "FLANGER", "PHASER" };
#define PLEVEL(n) { "slot" #n "_level", "Slot " #n " Level", 0.0f, 2.0f, 1.0f, "", 0, 0 }
#define PBYPASS(n) { "slot" #n "_bypass", "Slot " #n " Bypass", 0.0f, 1.0f, 0.0f, "", 2, ON_OFF }
static const vibe_param PARAMS[] = {
  PLEVEL(1), PLEVEL(2), PLEVEL(3), PLEVEL(4), PLEVEL(5), PLEVEL(6), PLEVEL(7), PLEVEL(8),
  PBYPASS(1), PBYPASS(2), PBYPASS(3), PBYPASS(4), PBYPASS(5), PBYPASS(6), PBYPASS(7), PBYPASS(8),
  { "chain_slots", "Chain Slots", 1.0f, (float)NAM_SLOTS, (float)NAM_SLOTS, "", 0, 0 },
  { "eq_bass", "Bass", -18.0f, 18.0f, 0.0f, "dB", 0, 0 },
  { "eq_mid", "Middle", -18.0f, 18.0f, 0.0f, "dB", 0, 0 },
  { "eq_treble", "Treble", -18.0f, 18.0f, 0.0f, "dB", 0, 0 },
  { "gate_thr", "Gate Threshold", -80.0f, -10.0f, -80.0f, "dB", 0, 0 },
  { "comp", "Compressor", 0.0f, 1.0f, 0.0f, "", 0, 0 },
  { "delay_mix", "Delay Mix", 0.0f, 1.0f, 0.0f, "", 0, 0 },
  { "delay_ms", "Delay Time", 0.0f, 1200.0f, 400.0f, "ms", 0, 0 },
  { "delay_fb", "Delay Feedback", 0.0f, 0.9f, 0.3f, "", 0, 0 },
  { "mod_type", "Mod Type", 0.0f, 3.0f, 0.0f, "", 4, MOD_KINDS },
  { "mod_rate", "Mod Rate", 0.0f, 1.0f, 0.3f, "", 0, 0 },
  { "mod_depth", "Mod Depth", 0.0f, 1.0f, 0.5f, "", 0, 0 },
  { "mod_mix", "Mod Mix", 0.0f, 1.0f, 0.3f, "", 0, 0 },
  { "reverb_mix", "Reverb Mix", 0.0f, 1.0f, 0.0f, "", 0, 0 },
  { "reverb_room", "Reverb Room", 0.0f, 1.0f, 0.5f, "", 0, 0 },
  { "fx_on", "FX On", 0.0f, 1.0f, 1.0f, "", 2, ON_OFF }
};

static const char *const FX_NAMES[FX_N] = { "GATE", "COMP", "MOD", "DELAY", "REVERB" };
/* Two / three exposed knobs per FX page. -1 means "not used". */
static const int FX_IDS[FX_N][3] = {
  { P_GATE, -1, -1 },
  { P_COMP, -1, -1 },
  { P_MOD_TYPE, P_MOD_RATE, P_MOD_MIX },
  { P_DELAY_MIX, P_DELAY_MS, P_DELAY_FB },
  { P_REVERB_MIX, P_REVERB_ROOM, -1 }
};
static const char *const FX_LABELS[FX_N][3] = {
  { "THRESHOLD", "", "" },
  { "AMOUNT", "", "" },
  { "TYPE", "RATE", "MIX" },
  { "MIX", "TIME", "FEEDBACK" },
  { "MIX", "ROOM", "" }
};

static const char *const HELP[] = {
  "MENU", "cycle TONE / SLOTS / FX / MEDIA", "F1-F3 TONE", "bass / mid / treble",
  "F4-F6 TONE", "FX page / slots / media", "F1-F5 FX", "gate / comp / mod / delay / reverb",
  "F6 FX", "back to the TONE page", "K1", "reset the current page",
  "K2", "toggle FX or bypass a slot", "K3 / K4", "nudge the selected value",
  "KNOBS 1-3", "EQ bands in TONE, FX knobs in FX", "KNOB A", "cycle pages",
  "DATA / ENC", "adjust the selected band or knob", "LEFT / RIGHT", "move the selection",
  "SLOTS PAGE", "F1-F6 pick a slot", "K5", "open the media browser",
  "RETURN", "back one level / close help", "HOME", "this overview",
  "REC / STOP / PLAY", "reset / chain off / chain on"
};

static int aget(int *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void aset(int *p, int v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static int sget(int *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static void sset(int *p, int v) { __atomic_store_n(p, v, __ATOMIC_SEQ_CST); }

static void work(void);
static void reset_levels(void);
static void dsp_update_limit(void);
static void cfg_advance(void);
static void ed_queue_status(void);
static void ed_flush(void);
static void fx_sync(void);
static void set_fx_param(int id, int v);
static void set_ui_mode(int m);
static void cycle_page(void);
static void save_begin(const char *wish, int set_autoload);
static void save_work(void);
static void save_fail(const char *why);
static void try_autoload(void);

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
  vibe_param_set(P_CHAIN, (float)n);
  dsp_update_limit();
}

static int dsp_budget(void)
{
  float b = (float)DSP_BUDGET_48K * 48000.0f / (sr > 0.0f ? sr : 48000.0f);
  if (b < 8000.0f) b = 8000.0f;
  return (int)b;
}

/* Keep the audio flow inside a real-time budget. Slots are serial, so when the
 * estimate runs out we stop before the next slot instead of dropping random
 * ones. The first active slot always runs, even if its own estimate is high. */
static void dsp_update_limit(void)
{
  int chain = aget(&g_chain), total = 0, limit = 0, i, budget = dsp_budget();
  for (i = 0; i < chain; i++) {
    int st = aget(&g_state[i]);
    int cost;
    if (!ST_ON(st)) continue;
    cost = aget(&g_cost[i]);
    if (limit && total + cost > budget) break;
    total += cost;
    limit = i + 1;
  }
  if (aget(&g_dsp_limit) != limit) {
    char t[24];
    aset(&g_dsp_limit, limit);
    if (limit < chain) {
      scpy(status, "DSP limit: ", sizeof status);
      scat(status, vg_itoa(limit, t), sizeof status);
      scat(status, " / ", sizeof status);
      scat(status, vg_itoa(chain, t), sizeof status);
      scat(status, " slots", sizeof status);
      log2("dsp guard: ", status);
      ed_queue_status();
    }
  }
}

/* ---- post-chain tone / effects ---------------------------------------------- */

static const int FX_MIN[15] = { -180, -180, -180, -80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
static const int FX_MAX[15] = { 180, 180, 180, -10, 1000, 1000, 1200, 900, 3, 1000, 1000, 1000, 1000, 1000, 1 };
static const int FX_SCALE[15] = { 10, 10, 10, 10, 1000, 1000, 1, 1000, 1, 1000, 1000, 1000, 1000, 1000, 1 };

static int fx_index(int id) { return id >= P_FX_FIRST && id <= P_FX_LAST ? id - P_FX_FIRST : -1; }

static void fx_set_raw(int id, int v)
{
  int k = fx_index(id);
  if (k < 0) return;
  if (v < FX_MIN[k]) v = FX_MIN[k];
  if (v > FX_MAX[k]) v = FX_MAX[k];
  aset(&g_fx[k], v);
}

static void fx_sync(void)
{
  nam_fx_params p;
  p.bass = aget(&g_fx[P_EQ_BASS - P_FX_FIRST]);
  p.mid = aget(&g_fx[P_EQ_MID - P_FX_FIRST]);
  p.treble = aget(&g_fx[P_EQ_TREBLE - P_FX_FIRST]);
  p.gate = aget(&g_fx[P_GATE - P_FX_FIRST]);
  p.comp = aget(&g_fx[P_COMP - P_FX_FIRST]);
  p.delay_mix = aget(&g_fx[P_DELAY_MIX - P_FX_FIRST]);
  p.delay_ms = aget(&g_fx[P_DELAY_MS - P_FX_FIRST]);
  p.delay_fb = aget(&g_fx[P_DELAY_FB - P_FX_FIRST]);
  p.mod_type = aget(&g_fx[P_MOD_TYPE - P_FX_FIRST]);
  p.mod_rate = aget(&g_fx[P_MOD_RATE - P_FX_FIRST]);
  p.mod_depth = aget(&g_fx[P_MOD_DEPTH - P_FX_FIRST]);
  p.mod_mix = aget(&g_fx[P_MOD_MIX - P_FX_FIRST]);
  p.reverb_mix = aget(&g_fx[P_REVERB_MIX - P_FX_FIRST]);
  p.reverb_room = aget(&g_fx[P_REVERB_ROOM - P_FX_FIRST]);
  p.on = aget(&g_fx[P_FX_ON - P_FX_FIRST]);
  nam_fx_prepare(&p);
}

static void set_fx_param(int id, int v)
{
  fx_set_raw(id, v);
  fx_sync();
  vibe_param_set(id, (float)aget(&g_fx[fx_index(id)]) / (float)FX_SCALE[fx_index(id)]);
}

static int param_scaled(int id, float value)
{
  int k = fx_index(id);
  float s;
  if (k < 0) return 0;
  s = (float)FX_SCALE[k];
  return (int)(value * s + (value >= 0.0f ? 0.5f : -0.5f));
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
    dsp_update_limit();
  } else if (id == P_CHAIN) {
    set_chain((int)(value + 0.5f));
  } else if (fx_index(id) >= 0) {
    set_fx_param(id, param_scaled(id, value));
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
  set_ui_mode(UI_BROWSER);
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
  if (!cur_dir[0]) { set_ui_mode(UI_TONE); scpy(status, "tone page", sizeof status); return; }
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
  slot_src_path[slot][0] = 0;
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

    scpy(cfg_path, load_path, sizeof cfg_path);
    if (load_path[0]) {
      int plen = 0;
      scpy(autoload_path, load_path, sizeof autoload_path);
      while (autoload_path[plen]) plen++;
      vibe_store_write("last_cfg", autoload_path, plen);
    }

    for (i = 0; i < NAM_SLOTS; i++) {
      set_level(i, (int)(cfg.level[i] * 1000.0f + 0.5f));
      aset(&g_state[i], ST_MAKE(ST_BANK(aget(&g_state[i])), cfg.on[i]));
      vibe_param_set(NAM_SLOTS + i, cfg.on[i] ? 0.0f : 1.0f);
      ui_levels[i] = cfg.level[i];
      slot_src_path[i][0] = 0;
    }
    set_chain(cfg.chain);
    {
      int id;
      for (i = 0; i < 3; i++) fx_set_raw(P_EQ_BASS + i, param_scaled(P_EQ_BASS + i, cfg.eq[i]));
      fx_set_raw(P_GATE, param_scaled(P_GATE, cfg.gate));
      fx_set_raw(P_COMP, param_scaled(P_COMP, cfg.comp));
      fx_set_raw(P_DELAY_MIX, param_scaled(P_DELAY_MIX, cfg.delay_mix));
      fx_set_raw(P_DELAY_MS, param_scaled(P_DELAY_MS, cfg.delay_ms));
      fx_set_raw(P_DELAY_FB, param_scaled(P_DELAY_FB, cfg.delay_fb));
      fx_set_raw(P_MOD_TYPE, param_scaled(P_MOD_TYPE, cfg.mod_type));
      fx_set_raw(P_MOD_RATE, param_scaled(P_MOD_RATE, cfg.mod_rate));
      fx_set_raw(P_MOD_DEPTH, param_scaled(P_MOD_DEPTH, cfg.mod_depth));
      fx_set_raw(P_MOD_MIX, param_scaled(P_MOD_MIX, cfg.mod_mix));
      fx_set_raw(P_REVERB_MIX, param_scaled(P_REVERB_MIX, cfg.reverb_mix));
      fx_set_raw(P_REVERB_ROOM, param_scaled(P_REVERB_ROOM, cfg.reverb_room));
      fx_set_raw(P_FX_ON, cfg.fx_on ? 1 : 0);
      fx_sync();
      for (id = P_FX_FIRST; id <= P_FX_LAST; id++)
        vibe_param_set(id, (float)aget(&g_fx[id - P_FX_FIRST]) / (float)FX_SCALE[id - P_FX_FIRST]);
      nam_fx_reset();
    }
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

  aset(&g_cost[load_slot], nam_cost(b));
  dsp_update_limit();
  scpy(g_names[load_slot], b->d.name, sizeof g_names[0]);
  if (!g_names[load_slot][0]) scpy(g_names[load_slot], load_name, sizeof g_names[0]);
  scpy(slot_src_path[load_slot], load_path, sizeof slot_src_path[0]);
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

static int slen(const char *s)
{
  int n = 0;
  if (!s) return 0;
  while (s[n]) n++;
  return n;
}

static int sbuf_cat(char *dst, int max, int pos, const char *s)
{
  if (!dst || max <= 0 || pos < 0) return 0;
  if (pos >= max) return max;
  if (!s) return pos;
  while (*s && pos < max - 1) dst[pos++] = *s++;
  dst[pos] = 0;
  return pos;
}

static int sbuf_json(char *dst, int max, int pos, const char *s)
{
  if (!s) s = "";
  pos = sbuf_cat(dst, max, pos, "\"");
  while (*s && pos < max - 2) {
    unsigned char c = (unsigned char)*s++;
    if (c == '"' || c == '\\') {
      dst[pos++] = '\\';
      if (pos < max - 1) dst[pos++] = (char)c;
    } else if (c < 0x20) {
      dst[pos++] = ' ';
    } else {
      dst[pos++] = (char)c;
    }
  }
  pos = sbuf_cat(dst, max, pos, "\"");
  return pos;
}

static int build_config_json(char *out, int max)
{
  char t[32];
  int pos = 0, i;
  out[0] = 0;
  pos = sbuf_cat(out, max, pos, "{\n  \"format\": \"nam-chain\",\n  \"version\": 1,\n  \"name\": ");
  pos = sbuf_json(out, max, pos, cfg.name[0] ? cfg.name : "NAM CHAIN");
  pos = sbuf_cat(out, max, pos, ",\n  \"chain\": ");
  pos = sbuf_cat(out, max, pos, vg_itoa(aget(&g_chain), t));
  pos = sbuf_cat(out, max, pos, ",\n  \"tone\": { \"bass\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[P_EQ_BASS - P_FX_FIRST]) * 0.1f, 2, t));
  pos = sbuf_cat(out, max, pos, ", \"mid\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[P_EQ_MID - P_FX_FIRST]) * 0.1f, 2, t));
  pos = sbuf_cat(out, max, pos, ", \"treble\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[P_EQ_TREBLE - P_FX_FIRST]) * 0.1f, 2, t));
  pos = sbuf_cat(out, max, pos, " },\n  \"fx\": {\n    \"on\": ");
  pos = sbuf_cat(out, max, pos, aget(&g_fx[P_FX_ON - P_FX_FIRST]) ? "true" : "false");
  pos = sbuf_cat(out, max, pos, ",\n    \"gate\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[P_GATE - P_FX_FIRST]) * 0.1f, 1, t));
  pos = sbuf_cat(out, max, pos, ",\n    \"comp\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[P_COMP - P_FX_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, ",\n    \"delay_mix\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[P_DELAY_MIX - P_FX_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, ",\n    \"delay_ms\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[P_DELAY_MS - P_FX_FIRST]), 1, t));
  pos = sbuf_cat(out, max, pos, ",\n    \"delay_fb\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[P_DELAY_FB - P_FX_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, ",\n    \"mod_type\": ");
  pos = sbuf_cat(out, max, pos, vg_itoa(aget(&g_fx[P_MOD_TYPE - P_FX_FIRST]), t));
  pos = sbuf_cat(out, max, pos, ",\n    \"mod_rate\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[P_MOD_RATE - P_FX_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, ",\n    \"mod_depth\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[P_MOD_DEPTH - P_FX_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, ",\n    \"mod_mix\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[P_MOD_MIX - P_FX_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, ",\n    \"reverb_mix\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[P_REVERB_MIX - P_FX_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, ",\n    \"reverb_room\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[P_REVERB_ROOM - P_FX_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, "\n  },\n  \"slots\": [\n");

  for (i = 0; i < NAM_SLOTS; i++) {
    int st = aget(&g_state[i]);
    pos = sbuf_cat(out, max, pos, "    { \"file\": ");
    pos = sbuf_json(out, max, pos, slot_src_path[i]);
    pos = sbuf_cat(out, max, pos, ", \"level\": ");
    pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_level[i]) * 0.001f, 3, t));
    pos = sbuf_cat(out, max, pos, ", \"on\": ");
    pos = sbuf_cat(out, max, pos, ST_ON(st) ? "true" : "false");
    pos = sbuf_cat(out, max, pos, " }");
    if (i + 1 < NAM_SLOTS) pos = sbuf_cat(out, max, pos, ",");
    pos = sbuf_cat(out, max, pos, "\n");
  }
  pos = sbuf_cat(out, max, pos, "  ]\n}\n");
  return slen(out);
}

static void sanitize_save_name(const char *in, char *out, int max)
{
  int i = 0, j = 0, has_dot = 0;
  if (!out || max < 1) return;
  out[0] = 0;
  if (!in) in = "nam-chain";
  while (in[i] && j < max - 6) {
    char c = in[i++];
    if (c == '/' || c == '\\' || c == ':' || c == '"' || c == '\'' || c < 0x20) c = '_';
    out[j++] = c;
  }
  out[j] = 0;
  if (!out[0]) scpy(out, "nam-chain", max);
  for (i = 0; out[i]; i++) if (out[i] == '.') has_dot = 1;
  if (!has_dot || !ext_is(out, "json")) scat(out, ".json", max);
}

static void save_fail(const char *why)
{
  if (save_handle > 0) { vibe_media_close(save_handle, 0); save_handle = -1; }
  save_state = SV_IDLE;
  save_off = save_len = 0;
  save_wait_handle = -1;
  scpy(status, why, sizeof status);
  log2("save failed: ", why);
  ed_queue_status();
}

static void save_begin(const char *wish, int set_autoload)
{
  char name[96];
  if (save_state != SV_IDLE) { scpy(status, "save busy", sizeof status); ed_queue_status(); return; }
  sanitize_save_name(wish && wish[0] ? wish : "nam-chain.json", name, sizeof name);
  save_len = build_config_json(savebuf, (int)sizeof savebuf - 1);
  if (save_len <= 0 || save_len >= (int)sizeof savebuf - 1) { scpy(status, "config too large to save", sizeof status); ed_queue_status(); return; }
  scpy(save_wish, name, sizeof save_wish);
  save_path[0] = 0;
  save_handle = -1;
  save_off = 0;
  save_set_autoload = set_autoload;
  save_wait_handle = -1;
  save_state = SV_CREATE;
  scpy(status, "saving patch to media...", sizeof status);
  ed_queue_status();
}

static void save_work(void)
{
  if (save_state == SV_IDLE) return;
  if (save_state == SV_CREATE) {
    int h = vibe_media_create(save_wish, save_path, (int)sizeof save_path);
    if (h == VIBE_MEDIA_PENDING) return;
    if (h <= 0) { save_fail("no writable media for save"); return; }
    save_handle = h;
    save_off = 0;
    save_state = SV_APPEND;
  }
  if (save_state == SV_APPEND) {
    while (save_off < save_len) {
      int chunk = 1024, left = save_len - save_off;
      int r;
      if (chunk > left) chunk = left;
      r = vibe_media_append(save_handle, savebuf + save_off, chunk);
      if (r == VIBE_MEDIA_PENDING) return;
      if (r < 0) { save_fail("save write failed"); return; }
      save_off += chunk;
    }
    save_state = SV_CLOSE;
  }
  if (save_state == SV_CLOSE) {
    int r = vibe_media_close(save_handle, 1);
    if (r == VIBE_MEDIA_PENDING) return;
    if (r < 0) { save_handle = -1; save_fail("save close failed"); return; }
    save_wait_handle = save_handle;
    save_handle = -1;
    save_state = SV_WAIT;
    scpy(status, "finalizing saved patch...", sizeof status);
    ed_queue_status();
  }
}

static void try_autoload(void)
{
  if (!autoload_pending) return;
  if (!autoload_path[0]) { autoload_pending = 0; return; }
  if (src_want || load_state != L_IDLE || up_state != UP_IDLE || cfg_active || save_state != SV_IDLE) return;
  autoload_pending = 0;
  scpy(status, "autoloading last patch...", sizeof status);
  ed_queue_status();
  start_load_at(autoload_path, sel_slot, LK_CONFIG);
}

static void work(void)
{
  static char listbuf[4096];
  int r, i;

  save_work();
  try_autoload();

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
      slot_src_path[load_slot][0] = 0;
      aset(&g_cost[load_slot], 0);
      aset(&g_state[load_slot], ST_MAKE(load_bank, 0));
      dsp_update_limit();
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
  dsp_update_limit();
  status_num("slot ", slot + 1, on ? " bypassed" : " active");
}

/* ---- pages and their controls ----------------------------------------------- */

static void set_ui_mode(int m)
{
  int i;
  ui_mode = m;
  if (m == UI_CHAIN) src_want = 1;
  if (m == UI_TONE) {
    static const char *const L[6] = { "BASS", "MID", "TREBLE", "FX", "SLOTS", "MEDIA" };
    for (i = 0; i < 6; i++) vibe_label(VB_F1 + i, L[i]);
  } else if (m == UI_FX) {
    static const char *const L[6] = { "GATE", "COMP", "MOD", "DELAY", "REV", "TONE" };
    for (i = 0; i < 6; i++) vibe_label(VB_F1 + i, L[i]);
  } else if (m == UI_CHAIN) {
    char t[8];
    for (i = 0; i < 6; i++) {
      char label[10];
      scpy(label, "SLOT ", sizeof label);
      scat(label, vg_itoa(i + 1, t), sizeof label);
      vibe_label(VB_F1 + i, label);
    }
  } else {
    for (i = 0; i < 6; i++) vibe_label(VB_F1 + i, " ");
  }
}

static void cycle_page(void)
{
  int next = ui_mode == UI_TONE ? UI_CHAIN :
             ui_mode == UI_CHAIN ? UI_FX :
             ui_mode == UI_FX ? UI_BROWSER : UI_TONE;
  set_ui_mode(next);
  if (next == UI_BROWSER) open_browser();
  else {
    scpy(status, next == UI_TONE ? "tone page" : next == UI_FX ? "effects page" : "chain view", sizeof status);
    if (next == UI_CHAIN) src_want = 1;
  }
}

static void set_band(int b, float db)
{
  if (b < 0 || b > 2) return;
  set_fx_param(P_EQ_BASS + b, param_scaled(P_EQ_BASS + b, db));
  ui_eq_f[b] = (float)aget(&g_fx[b]) / 10.0f;
}

static void set_fx_knob(int eff, int knob, float value)
{
  int id;
  if (eff < 0 || eff >= FX_N || knob < 0 || knob > 2) return;
  id = FX_IDS[eff][knob];
  if (id < 0) return;
  set_fx_param(id, param_scaled(id, value));
  ui_fx_f[knob] = value;
}

static void reset_page(void)
{
  int i, id;
  if (ui_mode == UI_TONE) {
    for (i = 0; i < 3; i++) set_band(i, 0.0f);
    scpy(status, "EQ reset", sizeof status);
  } else if (ui_mode == UI_FX) {
    for (i = 0; i < 3; i++) {
      id = FX_IDS[fx_sel][i];
      if (id >= 0) set_fx_param(id, param_scaled(id, PARAMS[id].def));
    }
    scpy(status, FX_NAMES[fx_sel], sizeof status);
    scat(status, " reset", sizeof status);
  } else {
    reset_levels();
  }
}

static void toggle_page_effect(void)
{
  int id, cur;
  if (ui_mode == UI_TONE) {
    id = P_FX_ON;
  } else if (ui_mode == UI_FX) {
    id = FX_IDS[fx_sel][0];
    if (id < 0) return;
  } else {
    toggle_bypass(sel_slot);
    return;
  }
  cur = aget(&g_fx[id - P_FX_FIRST]);
  if (cur <= FX_MIN[id - P_FX_FIRST]) {
    int k = id - P_FX_FIRST;
    set_fx_param(id, (FX_MIN[k] + FX_MAX[k]) / 2);
  } else
    set_fx_param(id, FX_MIN[id - P_FX_FIRST]);
  scpy(status, ui_mode == UI_TONE ? "FX " : FX_NAMES[fx_sel], sizeof status);
  scat(status, cur <= FX_MIN[id - P_FX_FIRST] ? " on" : " off", sizeof status);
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
  dsp_update_limit();
  scpy(status, "all slots enabled", sizeof status);
}

static void handle_focus(int id)
{
  if (id >= 40 && id <= 42) {
    sel_band = id - 40;
    scpy(status, ui_mode == UI_TONE ? "EQ band selected" : "band selected", sizeof status);
    return;
  }
  if (id == 43) { set_ui_mode(UI_FX); return; }
  if (id == 44) { set_ui_mode(UI_CHAIN); return; }
  if (id == 45) { open_browser(); return; }
  if (id >= 50 && id < 50 + FX_N) { fx_sel = id - 50; return; }
  if (id >= 70 && id < 70 + FX_N) { fx_sel = id - 70; set_ui_mode(UI_FX); return; }
  if (id == 55) { set_ui_mode(UI_TONE); return; }
  if (id >= 0 && id < NAM_SLOTS) { sel_slot = id; status_num("slot ", id + 1, " selected"); return; }
  if (id == 8) { open_browser(); return; }
  if (id == 9) { start_clear(sel_slot); return; }
  if (id == 10) { toggle_bypass(sel_slot); return; }
}

static void handle_value(int id)
{
  if (id >= 40 && id < 43) {
    set_band(id - 40, ui_eq_f[id - 40]);
    scpy(status, "EQ changed", sizeof status);
  } else if (id >= 60 && id < 63) {
    set_fx_knob(fx_sel, id - 60, ui_fx_f[id - 60]);
    scpy(status, FX_NAMES[fx_sel], sizeof status);
    scat(status, " changed", sizeof status);
  } else if (id >= 20 && id < 20 + NAM_SLOTS) {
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

  if (cmd == 0x24) {
    char wish[96];
    path_from_bytes(b + 1, n - 1, wish, sizeof wish);
    save_begin(wish[0] ? wish : "nam-chain.json", 1);
    return;
  }

  if (cmd == 0x25) {
    char path[VIBE_MEDIA_PATH];
    path_from_bytes(b + 1, n - 1, path, sizeof path);
    if (path[0]) {
      int plen = 0;
      scpy(autoload_path, path, sizeof autoload_path);
      while (autoload_path[plen]) plen++;
      vibe_store_write("last_cfg", autoload_path, plen);
      scpy(cfg_path, path, sizeof cfg_path);
      scpy(status, "autoload set: ", sizeof status);
      scat(status, path, sizeof status);
    } else {
      autoload_path[0] = 0;
      vibe_store_delete("last_cfg");
      scpy(status, "autoload cleared", sizeof status);
    }
    ed_queue_status();
    return;
  }

  scpy(status, "unknown editor command", sizeof status);
  ed_queue_status();
}

static void nudge(int d)
{
  int id, cur, step;
  if (ui_mode == UI_TONE) {
    set_band(sel_band, ui_eq_f[sel_band] + (float)d * 0.5f);
    status_num("band ", sel_band + 1, " changed");
    return;
  }
  if (ui_mode == UI_FX) {
    id = FX_IDS[fx_sel][0];
    if (id < 0) return;
    cur = aget(&g_fx[id - P_FX_FIRST]);
    step = id == P_DELAY_MS ? 10 * FX_SCALE[id - P_FX_FIRST] :
           id == P_GATE ? FX_SCALE[id - P_FX_FIRST] :
           id == P_MOD_TYPE ? 1 : 50;
    set_fx_param(id, cur + d * step);
    scpy(status, FX_NAMES[fx_sel], sizeof status);
    scat(status, " changed", sizeof status);
    return;
  }
  set_level(sel_slot, aget(&g_level[sel_slot]) + d * 50);
  status_num("slot ", sel_slot + 1, d > 0 ? " level up" : " level down");
}

static void move_selection(int d)
{
  if (ui_mode == UI_TONE) {
    sel_band += d;
    if (sel_band < 0) sel_band = 2;
    if (sel_band > 2) sel_band = 0;
    scpy(status, "EQ band selected", sizeof status);
  } else if (ui_mode == UI_FX) {
    fx_sel += d;
    if (fx_sel < 0) fx_sel = FX_N - 1;
    if (fx_sel >= FX_N) fx_sel = 0;
    scpy(status, FX_NAMES[fx_sel], sizeof status);
  } else move_sel(d);
}

static void handle_button(const vibe_event *e)
{
  int id = e->id;
  if (id >= VB_F1 && id <= VB_F6) {
    int k = id - VB_F1;
    if (ui_mode == UI_TONE) {
      if (k < 3) { sel_band = k; scpy(status, "EQ band selected", sizeof status); }
      else if (k == 3) set_ui_mode(UI_FX);
      else if (k == 4) set_ui_mode(UI_CHAIN);
      else open_browser();
      return;
    }
    if (ui_mode == UI_FX) {
      if (k < FX_N) fx_sel = k;
      else set_ui_mode(UI_TONE);
      return;
    }
    if (ui_mode == UI_CHAIN) {
      sel_slot = k;
      status_num("slot ", sel_slot + 1, " selected");
    }
    return;
  }
  switch (id) {
    case VB_K1:
      if (ui_mode == UI_CHAIN) start_clear(sel_slot);
      else reset_page();
      break;
    case VB_K2: toggle_page_effect(); break;
    case VB_K3: nudge(-1); break;
    case VB_K4: nudge(1); break;
    case VB_K5: open_browser(); break;
    case VB_K6: enable_all(); break;
    case VB_RETURN:
      if (help) help = 0;
      else if (ui_mode == UI_BROWSER) up();
      else set_ui_mode(UI_TONE);
      break;
    case VB_HOME: help = !help; break;
    case VB_LEFT: move_selection(-1); break;
    case VB_MENU: cycle_page(); break;
    case VB_RIGHT: move_selection(1); break;
    case VB_REC:
      if (ui_mode == UI_CHAIN) reset_levels();
      else reset_page();
      break;
    case VB_STOP: aset(&g_master, 0); scpy(status, "chain stopped", sizeof status); break;
    case VB_PLAY: aset(&g_master, 1); scpy(status, "chain playing", sizeof status); break;
    case VB_ENTER:
    case VB_DATA_PUSH:
      if (ui_mode == UI_TONE) set_ui_mode(UI_FX);
      else if (ui_mode == UI_FX) set_ui_mode(UI_TONE);
      else open_sel();
      break;
    default:
      status_num("button ", id + 1, "");
      break;
  }
}

void vibe_on_event(const vibe_event *e)
{
  if (!e) return;
  vf_enable(ui_mode != UI_BROWSER && !help);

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
    } else if (e->id == VIBE_MEDIA_EV_WRITTEN) {
      if (save_state == SV_WAIT && save_wait_handle > 0 && (int)e->value == save_wait_handle) {
        if (e->down) {
          int plen = 0;
          scpy(cfg_path, save_path, sizeof cfg_path);
          scpy(autoload_path, save_path, sizeof autoload_path);
          while (autoload_path[plen]) plen++;
          vibe_store_write("last_cfg", autoload_path, plen);
          scpy(status, "saved: ", sizeof status);
          scat(status, save_path[0] ? save_path : save_wish, sizeof status);
          log2("patch saved: ", save_path[0] ? save_path : save_wish);
        } else {
          scpy(status, "save failed: write not completed", sizeof status);
        }
        save_state = SV_IDLE;
        save_wait_handle = -1;
        save_set_autoload = 0;
        ed_queue_status();
      }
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
  if (e->type == VIBE_EV_SAVE) {
    int n = build_config_json(savebuf, (int)sizeof savebuf - 1);
    if (n > 0) vibe_store_write("saved_patch", savebuf, n);
    if (autoload_path[0]) {
      int plen = 0;
      while (autoload_path[plen]) plen++;
      vibe_store_write("last_cfg", autoload_path, plen);
    }
    return;
  }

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
    } else if (e->id == VE_A) {
      cycle_page();
    } else if (ui_mode == UI_TONE) {
      if (e->id == VE_DATA) {
        set_band(sel_band, ui_eq_f[sel_band] + (float)d * 0.5f);
        scpy(status, "EQ changed", sizeof status);
      } else if (e->id >= VE_1 && e->id <= VE_3) {
        int b = e->id - VE_1;
        set_band(b, ui_eq_f[b] + (float)d * 0.5f);
        sel_band = b;
        scpy(status, "EQ changed", sizeof status);
      } else move_selection(d);
    } else if (ui_mode == UI_FX) {
      if (e->id == VE_DATA) {
        move_selection(d);
      } else if (e->id >= VE_1 && e->id <= VE_3) {
        int k = e->id - VE_1, id = FX_IDS[fx_sel][k];
        if (id >= 0) {
          float step = id == P_DELAY_MS ? 10.0f : (id == P_GATE ? 1.0f : 0.05f);
          float v = (float)aget(&g_fx[id - P_FX_FIRST]) / (float)FX_SCALE[id - P_FX_FIRST] + (float)d * step;
          set_fx_knob(fx_sel, k, v);
          scpy(status, FX_NAMES[fx_sel], sizeof status);
          scat(status, " changed", sizeof status);
        }
      }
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
  chain = aget(&g_dsp_limit);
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

  {
    nam_fx_coeff fc;
    nam_fx_copy(&fc);
    if (fc.on) nam_fx_process(out_l, n, &fc);
  }

  for (i = 0; i < n; i++) out_r[i] = out_l[i];
}

/* ---- drawing ---------------------------------------------------------------- */

static int fx_active(int e)
{
  int k = P_FX_ON - P_FX_FIRST;
  if (!aget(&g_fx[k])) return 0;
  if (e == FX_GATE) return aget(&g_fx[P_GATE - P_FX_FIRST]) > FX_MIN[P_GATE - P_FX_FIRST];
  if (e == FX_COMP) return aget(&g_fx[P_COMP - P_FX_FIRST]) > 0;
  if (e == FX_MOD) return aget(&g_fx[P_MOD_TYPE - P_FX_FIRST]) > 0;
  if (e == FX_DELAY) return aget(&g_fx[P_DELAY_MIX - P_FX_FIRST]) > 0 && aget(&g_fx[P_DELAY_MS - P_FX_FIRST]) > 0;
  if (e == FX_REVERB) return aget(&g_fx[P_REVERB_MIX - P_FX_FIRST]) > 0;
  return 0;
}

static void draw_softbar(const char *const *labels)
{
  int i;
  vg_rect(0, 288, 480, 32, C_PANEL);
  for (i = 0; i < 6; i++) {
    int x = 8 + i * 78;
    vg_round(x, 292, 70, 24, 4, C_PANEL2);
    vg_text(labels[i], x + 35, 298, VG_BOLD, C_ACC, VG_CENTER);
  }
}

static void draw_tone(void)
{
  static const char *const BAND[3] = { "BASS", "MIDDLE", "TREBLE" };
  static const char *const BAR[6] = { "BASS", "MID", "TREBLE", "FX", "SLOTS", "MEDIA" };
  static const char *const FREQS[] = { "50", "100", "200", "500", "1k", "2k", "5k", "10k" };
  static const float FHZ[8] = { 50, 100, 200, 500, 1000, 2000, 5000, 10000 };
  char t[24];
  float px = 20.0f, py, hz;
  int i, b, e, x, y;

  vf_begin();
  vg_round(12, 44, 456, 80, 6, C_PANEL);
  for (i = 0; i < 8; i++) {
    x = 20 + (int)(440.0f * vd_log2(FHZ[i] / 40.0f) / vd_log2(300.0f));
    vg_rect(x, 48, 1, 72, 0x28344A);
    vg_text(FREQS[i], x, 118, VG_SMALL, C_DIM, VG_CENTER);
  }
  for (i = -2; i <= 2; i++) {
    y = 84 - i * 16;
    vg_rect(20, y, 440, 1, i == 0 ? 0x3A4A63 : 0x202B3D);
  }
  /* Response curve from the same coefficients the audio path uses. */
  py = 84.0f;
  for (i = 0; i <= 112; i++) {
    float db, ny;
    px = 20.0f + 440.0f * (float)i / 112.0f;
    hz = 40.0f * vd_pow(300.0f, (float)i / 112.0f);
    db = nam_fx_response(hz);
    ny = 84.0f - vd_clamp(db, -20.0f, 20.0f) * 1.9f;
    if (i) vg_line(px - 440.0f / 112.0f, py, px, ny, 2.0f, C_ACC);
    py = ny;
  }
  vg_text("EQ RESPONSE", 20, 48, VG_SMALL, C_MUTED, VG_LEFT);

  /* Three bipolar faders: 0 dB is the centre, +18 dB at the top. */
  for (b = 0; b < 3; b++) {
    int cx = 88 + b * 152, top = 142, h = 100, mid = top + h / 2;
    float v = ui_eq_f[b];
    int fill = (int)(v * (float)(h / 2) / 18.0f);
    vg_round(cx - 20, top - 8, 40, h + 16, 5, b == sel_band ? C_PANEL2 : C_PANEL);
    vg_rect(cx - 4, top, 8, h, 0x0A0E16);
    if (fill > 0) vg_rect(cx - 4, mid - fill, 8, fill, C_ACC);
    else if (fill < 0) vg_rect(cx - 4, mid, 8, -fill, C_BLUE);
    vg_rect(cx - 10, mid - 1, 20, 2, C_FG);
    vg_text(BAND[b], cx, 130, VG_BOLD, b == sel_band ? C_ACC : C_FG, VG_CENTER);
    vg_ftoa(v, 1, t);
    scat(t, " dB", sizeof t);
    vg_text(t, cx, 250, VG_SMALL, C_MUTED, VG_CENTER);
    vf_value(40 + b, cx - 20, top - 8, 40, h + 16, &ui_eq_f[b], -18.0f, 18.0f, 0.1f);
  }

  /* FX status strip: clicking a cell opens that effect's page. */
  for (e = 0; e < FX_N; e++) {
    int x0 = 12 + e * 92;
    int on = fx_active(e);
    vg_round(x0, 260, 88, 22, 4, on ? C_PANEL2 : C_PANEL);
    vg_circle((float)(x0 + 12), 271.0f, 3.0f, on ? C_GREEN : C_DIM);
    vg_text(FX_NAMES[e], x0 + 20, 265, VG_SMALL, on ? C_FG : C_MUTED, VG_LEFT);
    vf_button(70 + e, x0, 260, 88, 22);
  }

  draw_softbar(BAR);
  vg_frame(8, 292, 70, 24, 1, C_PANEL2);
  vg_frame(86, 292, 70, 24, 1, C_PANEL2);
  vg_frame(164, 292, 70, 24, 1, C_PANEL2);
  vf_button(43, 242, 292, 70, 24);
  vf_button(44, 320, 292, 70, 24);
  vf_button(45, 398, 292, 70, 24);
  vf_end(C_ACC);
}

static void draw_fx(void)
{
  static const char *const BAR[6] = { "GATE", "COMP", "MOD", "DELAY", "REV", "TONE" };
  char t[32];
  int e, k, id, y;
  float v, norm;

  vf_begin();
  vg_text("EFFECTS", 16, 44, VG_BOLD, C_ACC, VG_LEFT);
  vg_text(aget(&g_fx[P_FX_ON - P_FX_FIRST]) ? "ON" : "OFF", 464, 44, VG_SMALL,
          aget(&g_fx[P_FX_ON - P_FX_FIRST]) ? C_GREEN : C_RED, VG_RIGHT);
  for (e = 0; e < FX_N; e++) {
    y = 70 + e * 38;
    if (e == fx_sel) vg_round(12, y - 4, 180, 32, 5, C_PANEL2);
    vg_circle(24.0f, (float)(y + 12), 3.0f, fx_active(e) ? C_GREEN : C_DIM);
    vg_text(FX_NAMES[e], 34, y, VG_BOLD, e == fx_sel ? C_ACC : C_FG, VG_LEFT);
    vg_text(fx_active(e) ? "ON" : "OFF", 182, y, VG_SMALL, fx_active(e) ? C_GREEN : C_MUTED, VG_RIGHT);
    vf_button(50 + e, 12, y - 4, 180, 32);
  }

  vg_round(204, 62, 264, 192, 6, C_PANEL);
  vg_text(FX_NAMES[fx_sel], 218, 72, VG_BOLD, C_ACC, VG_LEFT);
  for (k = 0; k < 3; k++) {
    id = FX_IDS[fx_sel][k];
    if (id < 0) continue;
    y = 104 + k * 46;
    v = ui_fx_f[k];
    norm = (v - PARAMS[id].min) / (PARAMS[id].max - PARAMS[id].min);
    if (norm < 0.0f) norm = 0.0f;
    if (norm > 1.0f) norm = 1.0f;
    vg_text(FX_LABELS[fx_sel][k], 218, y, VG_SMALL, C_MUTED, VG_LEFT);
    vg_rect(218, y + 16, 220, 10, 0x0A0E16);
    vg_rect(218, y + 16, (int)(220.0f * norm), 10, C_ACC);
    if (id == P_MOD_TYPE && (int)(v + 0.5f) < 4)
      vg_text(MOD_KINDS[(int)(v + 0.5f)], 452, y, VG_SMALL, C_FG, VG_RIGHT);
    else {
      vg_ftoa(v, id == P_DELAY_MS ? 0 : 2, t);
      vg_text(t, 452, y, VG_SMALL, C_FG, VG_RIGHT);
    }
    vf_value(60 + k, 218, y + 14, 220, 14, &ui_fx_f[k], PARAMS[id].min, PARAMS[id].max,
             id == P_DELAY_MS ? 10.0f : (id == P_GATE || id == P_MOD_TYPE ? 1.0f : 0.01f));
  }

  draw_softbar(BAR);
  vf_button(55, 398, 292, 70, 24);
  vf_end(C_ACC);
}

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
  char t[32], t2[24];
  work();
  ed_flush();
  vg_begin(fb);
  vf_enable(ui_mode != UI_BROWSER && !help);
  vibe_link_page(help ? "CONTROLS" : ui_mode == UI_BROWSER ? "MEDIA" :
                 ui_mode == UI_TONE ? "TONE" : ui_mode == UI_FX ? "FX" : "NAM CHAIN");
  for (int i = 0; i < NAM_SLOTS; i++) ui_levels[i] = (float)aget(&g_level[i]) * 0.001f;
  ui_chain_f = (float)aget(&g_chain);

  if (help) { vf_enable(0); vg_controls("NAM CHAIN", HELP, sizeof HELP / sizeof HELP[0] / 2); return; }

  vg_clear(C_BG);
  vg_text("NAM CHAIN", 16, 8, VG_BIG, C_ACC, VG_LEFT);
  vg_ftoa(sr, 0, t);
  scat(t, " Hz", sizeof t);
  vg_text(t, 464, 14, VG_SMALL, C_MUTED, VG_RIGHT);
  vg_rect(0, 36, 480, 1, 0x28344A);

  for (int b = 0; b < 3; b++)
    ui_eq_f[b] = (float)aget(&g_fx[b]) * 0.1f;
  for (int k = 0; k < 3; k++) {
    int id = FX_IDS[fx_sel][k];
    ui_fx_f[k] = id >= 0 ? (float)aget(&g_fx[id - P_FX_FIRST]) / (float)FX_SCALE[id - P_FX_FIRST] : 0.0f;
  }

  if (ui_mode == UI_TONE) {
    vg_text("TONE / EQ", 16, 39, VG_SMALL, C_MUTED, VG_LEFT);
    vg_text("POST CHAIN", 464, 39, VG_SMALL, C_DIM, VG_RIGHT);
    draw_tone();
    vg_text(status, 16, 278, VG_SMALL, C_MUTED, VG_LEFT);
    vibe_link_encoder(VE_1, "BASS", vg_ftoa(ui_eq_f[0], 1, t));
    vibe_link_encoder(VE_2, "MID", vg_ftoa(ui_eq_f[1], 1, t));
    vibe_link_encoder(VE_3, "TREBLE", vg_ftoa(ui_eq_f[2], 1, t));
    vibe_link_encoder(VE_A, "PAGE", "TONE");
  } else if (ui_mode == UI_FX) {
    vg_text("EFFECT RACK", 16, 39, VG_SMALL, C_MUTED, VG_LEFT);
    vg_text(FX_NAMES[fx_sel], 464, 39, VG_SMALL, C_ACC, VG_RIGHT);
    draw_fx();
    vg_text(status, 16, 278, VG_SMALL, C_MUTED, VG_LEFT);
    for (int k = 0; k < 3; k++) {
      int id = FX_IDS[fx_sel][k];
      if (id >= 0) vibe_link_encoder(VE_1 + k, FX_LABELS[fx_sel][k], vg_ftoa(ui_fx_f[k], 2, t));
    }
    vibe_link_encoder(VE_DATA, "EFFECT", FX_NAMES[fx_sel]);
    vibe_link_encoder(VE_A, "PAGE", "FX");
  } else if (ui_mode == UI_CHAIN) {
    int limit = aget(&g_dsp_limit);
    vg_text("8 SERIAL SLOTS", 16, 39, VG_SMALL, C_MUTED, VG_LEFT);
    if (limit < aget(&g_chain)) {
      scpy(t2, "DSP ", sizeof t2);
      scat(t2, vg_itoa(limit, t), sizeof t2);
      scat(t2, "/", sizeof t2);
      scat(t2, vg_itoa(aget(&g_chain), t), sizeof t2);
      vg_text(t2, 300, 39, VG_SMALL, C_RED, VG_LEFT);
    } else {
      vg_text("DSP OK", 300, 39, VG_SMALL, C_GREEN, VG_LEFT);
    }
    vg_text(aget(&g_master) ? "ON" : "OFF", 464, 39, VG_SMALL,
            aget(&g_master) ? C_GREEN : C_RED, VG_RIGHT);
    draw_chain();
    vg_text(status, 16, 300, VG_SMALL, C_MUTED, VG_LEFT);
    vibe_link_encoder(VE_1, "SLOT", vg_itoa(sel_slot + 1, t));
    vibe_link_encoder(VE_2, "LEVEL", vg_ftoa(ui_levels[sel_slot], 2, t));
    vibe_link_encoder(VE_A, "CHAIN", vg_itoa(limit, t));
  } else {
    vg_text("SLOT ", 16, 39, VG_SMALL, C_MUTED, VG_LEFT);
    vg_text(vg_itoa(sel_slot + 1, t), 52, 39, VG_SMALL, C_ACC, VG_LEFT);
    vg_text(cur_dir[0] ? cur_dir : "SOURCES", 80, 39, VG_SMALL, C_FG, VG_LEFT);
    draw_browser();
    vg_text(status, 16, 300, VG_SMALL, C_MUTED, VG_LEFT);
    vibe_link_encoder(VE_1, "FILE", vg_itoa(sel_entry + 1, t));
  }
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
    slot_src_path[s][0] = 0;
    aset(&g_state[s], ST_MAKE(0, 1));
    aset(&g_level[s], 1000);
    ui_levels[s] = 1.0f;
    for (int b = 0; b < NAM_BANKS; b++) aset(&g_readers[s][b], 0);
  }
  aset(&g_chain, NAM_SLOTS);
  aset(&g_master, 1);
  ui_chain_f = (float)NAM_SLOTS;
  for (int id = P_FX_FIRST; id <= P_FX_LAST; id++)
    aset(&g_fx[id - P_FX_FIRST], param_scaled(id, PARAMS[id].def));
  nam_fx_init(sr);
  fx_sync();
  sel_slot = 0;
  sel_entry = entry_top = 0;
  sel_band = 0;
  fx_sel = FX_GATE;
  help = 0;
  load_state = L_IDLE;
  load_kind = LK_MODEL;
  cfg_active = cfg_next = cfg_failures = 0;
  cfg_base[0] = 0;
  cfg_path[0] = 0;
  autoload_path[0] = 0;
  autoload_pending = 0;
  nsrc = 0;
  up_state = UP_IDLE;
  ed_pending = ed_out_len = 0;
  save_state = SV_IDLE;
  save_handle = -1;
  save_off = save_len = 0;
  save_set_autoload = 0;
  save_wait_handle = -1;
  save_wish[0] = 0;
  save_path[0] = 0;
  src_want = 1;
  list_want = 0;
  {
    int n = vibe_store_read("last_cfg", autoload_path, (int)sizeof autoload_path - 1);
    if (n > 0) {
      autoload_path[n] = 0;
      autoload_pending = autoload_path[0] ? 1 : 0;
    } else {
      autoload_path[0] = 0;
      autoload_pending = 0;
    }
  }
  scpy(status, "ready - MENU cycles TONE / SLOTS / FX / MEDIA", sizeof status);

  vibe_params(PARAMS, sizeof PARAMS / sizeof PARAMS[0]);
  vibe_editor_accent(C_ACC);
  set_ui_mode(UI_TONE);
  vibe_label(VB_K1, "RESET");
  vibe_label(VB_K2, "FX/BYP");
  vibe_label(VB_K3, "VALUE-");
  vibe_label(VB_K4, "VALUE+");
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
