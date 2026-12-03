/* SPDX-License-Identifier: Apache-2.0 */
/*
 * NAM MACHINE - four serial NAM/IR slots loaded from host media.
 *
 * Control flow (init, events, draw): browser, media reads, parsing, prewarm and
 * bank publication. Audio flow: atomic state snapshots and nam_process() only.
 */
#include "vibe.h"
#include "vibe_gfx.h"
#include "vibe_dsp.h"
#include "nam_model.h"
#include "nam_config.h"
#include "effects.h"
#include "eq.h"
#include "guitar.h"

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

/* Bass instruments get a deliberately dark, heavy character EQ whenever the
 * Instrument selector chooses Bass or Upright Bass. Raw EQ units are dB x10. */
#define NAM_BASS_EQ_BASS   180
#define NAM_BASS_EQ_MID    -90
#define NAM_BASS_EQ_TREBLE -140
#define NAM_IS_BASS_TYPE(t) ((t) == NAM_GUITAR_TYPE_BASS || (t) == NAM_GUITAR_TYPE_UPRIGHT)

enum { UI_PRESETS, UI_TONE, UI_SOURCE, UI_CHAIN, UI_FX, UI_BROWSER };
enum { L_IDLE, L_STAT, L_READ, L_APPLY, L_CLEAR };
enum { LK_MODEL, LK_CONFIG };
enum { UP_IDLE, UP_DATA };
enum { SV_IDLE, SV_CREATE, SV_APPEND, SV_CLOSE, SV_WAIT };
enum {
  ED_PICK_FOLDER = 0, ED_SOURCE = 1, ED_PANIC = 2, ED_DELAY_PRESET = 3,
  ED_STYLE_PRESET = 4
};

/* Focus ids for the eight-pedal FX page. Pedals, footswitches and the four
 * controls of the selected pedal are separate, DATA-walkable items. */
#define FX_FOCUS_PEDAL   60
#define FX_FOCUS_PANIC   68
#define FX_FOCUS_SWITCH  70
#define FX_FOCUS_CTL     80
#define FX_PEDALS        8   /* physical device grid */
#define FX_EFFECTS       12  /* FX_PEDALS plus Tremolo, Chorus, Flanger, Octave */

/* DAW / Editor parameter ids. EQ keeps its original indices; input_source is 13
 * after the old FX removal. Guitar-source parameters 14-18 and bass_style 19
 * are appended after it so existing DAW automation keeps its index. The guitar
 * rig FX keep 20-36, pickup 37-39, then Echo/Body 40-47, style 48, the resonant
 * pickup voice 49 and Upright slap 50-53 are appended. The full wah and Leslie
 * controls are appended at 54-72, then the 1.10 modulation and octaver pedals
 * at 73-88. Never reorder ids. */
enum {
  P_SLOT_LEVEL = 0,
  P_SLOT_BYPASS = NAM_SLOTS,
  P_CHAIN = NAM_SLOTS * 2,
  P_EQ_BASS, P_EQ_MID, P_EQ_TREBLE, P_EQ_ON,
  P_INPUT,
  P_STRING_TYPE, P_PICK_POSITION, P_DAMPING, P_BRIGHTNESS, P_OUTPUT_LEVEL,
  P_BASS_STYLE,
  P_FX_FIRST,
  P_GATE_ON = P_FX_FIRST + NAM_FX_GATE_ON,
  P_GATE_THRESHOLD = P_FX_FIRST + NAM_FX_GATE_THRESHOLD,
  P_COMP_ON = P_FX_FIRST + NAM_FX_COMP_ON,
  P_COMP_THRESHOLD = P_FX_FIRST + NAM_FX_COMP_THRESHOLD,
  P_COMP_RATIO = P_FX_FIRST + NAM_FX_COMP_RATIO,
  P_WAH_ON = P_FX_FIRST + NAM_FX_WAH_ON,
  P_WAH_SENSITIVITY = P_FX_FIRST + NAM_FX_WAH_SENSITIVITY,
  P_WAH_DEPTH = P_FX_FIRST + NAM_FX_WAH_DEPTH,
  P_DELAY_ON = P_FX_FIRST + NAM_FX_DELAY_ON,
  P_DELAY_MIX = P_FX_FIRST + NAM_FX_DELAY_MIX,
  P_DELAY_FEEDBACK = P_FX_FIRST + NAM_FX_DELAY_FEEDBACK,
  P_DELAY_TIME = P_FX_FIRST + NAM_FX_DELAY_TIME,
  P_DELAY_PRESET = P_FX_FIRST + NAM_FX_DELAY_PRESET,
  P_REVERB_ON = P_FX_FIRST + NAM_FX_REVERB_ON,
  P_REVERB_ROOM = P_FX_FIRST + NAM_FX_REVERB_ROOM,
  P_REVERB_DAMP = P_FX_FIRST + NAM_FX_REVERB_DAMP,
  P_REVERB_MIX = P_FX_FIRST + NAM_FX_REVERB_MIX,
  /* Pickup-monitoring parameters are appended after the fixed FX block so
   * indices 20-36 never move. */
  P_PICKUP_MODE,
  P_PICKUP_TONE,
  P_PICKUP_HUMBUCKER,
  P_RIG_FIRST = P_PICKUP_HUMBUCKER + 1,
  P_ECHO_ON = P_RIG_FIRST + (NAM_RIG_ECHO_ON - NAM_FX_COUNT),
  P_ECHO_MODE = P_RIG_FIRST + (NAM_RIG_ECHO_MODE - NAM_FX_COUNT),
  P_ECHO_TIME = P_RIG_FIRST + (NAM_RIG_ECHO_TIME - NAM_FX_COUNT),
  P_ECHO_FEEDBACK = P_RIG_FIRST + (NAM_RIG_ECHO_FEEDBACK - NAM_FX_COUNT),
  P_ECHO_MIX = P_RIG_FIRST + (NAM_RIG_ECHO_MIX - NAM_FX_COUNT),
  P_BODY_ON = P_RIG_FIRST + (NAM_RIG_BODY_ON - NAM_FX_COUNT),
  P_BODY_TYPE = P_RIG_FIRST + (NAM_RIG_BODY_TYPE - NAM_FX_COUNT),
  P_BODY_MIX = P_RIG_FIRST + (NAM_RIG_BODY_MIX - NAM_FX_COUNT),
  P_STYLE = P_RIG_FIRST + (NAM_RIG_V1_COUNT - NAM_FX_COUNT),
  P_PICKUP_VOICE,
  P_SLAP_ON, P_SLAP_PROBABILITY, P_SLAP_LEVEL, P_SLAP_TONE,
  /* 1.9 additions: fixed indices 54-72, mapped to g_fx[25..43]. */
  P_NEW_FIRST = P_SLAP_TONE + 1,
  P_WAH_MODE = P_NEW_FIRST,
  P_WAH_VOICING, P_WAH_SHAPE, P_WAH_SPEED, P_WAH_RES,
  P_WAH_LOW, P_WAH_HIGH, P_WAH_ATTACK, P_WAH_RELEASE, P_WAH_HOLD,
  P_WAH_DRIVE, P_WAH_MIX,
  P_LESLIE_ON, P_LESLIE_SPEED, P_LESLIE_RAMP, P_LESLIE_BALANCE,
  P_LESLIE_DEPTH, P_LESLIE_DRIVE,
  P_LOW_CPU,
  /* 1.10 additions: fixed indices 73-88. */
  P_TREMOLO_ON, P_TREMOLO_DEPTH, P_TREMOLO_RATE, P_TREMOLO_SHAPE,
  P_CHORUS_ON, P_CHORUS_MIX, P_CHORUS_RATE, P_CHORUS_DEPTH,
  P_FLANGER_ON, P_FLANGER_MIX, P_FLANGER_RATE, P_FLANGER_DEPTH,
  P_OCTAVE_ON, P_OCTAVE_SUB, P_OCTAVE_UP, P_OCTAVE_MIX,
  P_COUNT = P_NEW_FIRST + (NAM_RIG_COUNT - NAM_RIG_V1_COUNT)
};
#define P_EQ_FIRST P_EQ_BASS
#define P_EQ_LAST  P_EQ_ON
#define P_GUITAR_FIRST P_STRING_TYPE
#define P_GUITAR_LAST  P_BASS_STYLE
#define P_GUITAR_N     (P_GUITAR_LAST - P_GUITAR_FIRST + 1)
#define P_FX_LAST      (P_FX_FIRST + NAM_FX_COUNT - 1)
#define P_PICKUP_FIRST P_PICKUP_MODE
#define P_PICKUP_LAST  P_PICKUP_HUMBUCKER
#define P_PICKUP_N     (P_PICKUP_LAST - P_PICKUP_FIRST + 1)
#define P_RIG_LAST     (P_RIG_FIRST + NAM_RIG_V1_COUNT - NAM_FX_COUNT - 1)
#define P_NEW_LAST     (P_COUNT - 1)
#define P_SLAP_FIRST   P_SLAP_ON
#define P_SLAP_LAST    P_SLAP_TONE
#define P_SLAP_N       (P_SLAP_LAST - P_SLAP_FIRST + 1)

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
/* One pedal colour each, used on the FX page and in the standard Editor. */
#define C_GATE   0xF0A64A
#define C_COMP   0x2DD4BF
#define C_WAH    0x6EE7A8
#define C_DELAY  0x5AB6FF
#define C_REVERB 0xB794F6
#define C_ECHO   0xF59E0B
#define C_BODY   0x34D399
#define C_LESLIE 0xF97316
#define C_STYLE  0xF472B6
#define C_PICKUP 0xF472B6
#define C_SLAP   0xD9A066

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
static int g_input = 0;                  /* INPUT_AUTO: auto, 1 = host audio in, 2 = keys */
static int g_input_active;               /* 0 = keys, 1 = host audio in (audio flow writes) */
static int g_notes_held;                 /* control flow only: notes currently held */
static uint8_t note_active[128];         /* control flow only: one entry per MIDI note */
static int g_in_peak;                    /* 0..1000, audio flow writes, Editor reads it */
/* Built-in guitar source: the control flow queues notes and publishes its nine
 * settings; the audio flow owns the strings. Data first, then VIBE_RELEASE(),
 * then the counter; the reader loads the counter, VIBE_ACQUIRE(), then reads the
 * data (two-flow rule in vibe.h). */
#define SRC_QUEUE 32
static int src_q[SRC_QUEUE][3];            /* note, down, velocity in thousandths */
static int src_q_w, src_q_r;               /* written by control, read by audio */
static char g_names[NAM_SLOTS][NAM_MAX_NAME];
static int g_writing;                   /* 0 = idle; otherwise slot * NAM_BANKS + bank + 1 */
/* Pre-chain EQ parameters, indexed by id - P_EQ_FIRST. Every entry is a
 * single-writer 32-bit value read atomically by either flow. */
static int g_eq[P_COUNT - P_EQ_FIRST];
/* Built-in guitar settings, indexed by id - P_GUITAR_FIRST: type/pick/style as
 * indices, damping/brightness/level in thousandths. */
static int g_guitar[P_GUITAR_N];
/* FX and rig parameters in effects.h order, scaled as the DAW parameters.
 * 0..24 are the 1.8.x rig; 25..43 hold the appended 1.9 controls. */
static int g_fx[NAM_RIG_COUNT];
/* Output pickup blend, tone and humbucker, indexed by id - P_PICKUP_FIRST. */
static int g_pickup[P_PICKUP_N];
/* Style, resonant pickup voice and Upright slap are appended settings. */
static int g_style, g_pickup_voice;
static int g_slap[P_SLAP_N];

/* Control-flow-only UI state. */
static int ui_mode = UI_PRESETS, sel_slot, sel_entry, help;
static int sel_band, sel_source, sel_fx, sel_fx_ctl;
static char status[128];
static char cur_dir[VIBE_MEDIA_PATH];
static char entries[24][128];
static int nentries, entry_top;
static int src_want = 1, list_want;
static float ui_levels[NAM_SLOTS];
static float ui_chain_f = (float)NAM_SLOTS;
static float ui_eq_f[3];
static float ui_guitar_f[P_GUITAR_N];
static float ui_fx_f[NAM_RIG_COUNT];
static float ui_pickup_f[P_PICKUP_N];

/* Control-flow-only loader state. clear_all_next counts the slots still to be
 * emptied before a new package is uploaded; NAM_SLOTS means no reset pending. */
static int load_state = L_IDLE, load_slot, load_bank, load_len, load_kind = LK_MODEL;
static int clear_all_next = NAM_SLOTS;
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

/* STANDARD Editor cards have no file input, so the closest equivalent is a
 * host folder picker followed by the firmware's own media browser. */
static const vibe_card EDITOR_CARDS[] = {
  { "PARAMETERS", 12, "Use PICK FOLDER, then load .nam/.wav/.json from the device MEDIA page. Direct .nam/.wav/.zip upload needs CUSTOM." },
  { "INSTRUMENT", 6, "Guitar / Bass / 12 String / Mandolin / Upright Bass. Bass Style adds Thumb, 2 Finger and Slap; Upright Bass is a deep 50s rockabilly voice. Both basses play an octave below the keys with darker, thicker strings and a longer pitch-scaled release." },
  { "SLAP", 4, "Hard notes on Upright Bass add a wooden knock through 90, 180 and 350 Hz body modes; on Bass they add a brighter roundwound pop. Probability, level and Warm / Woody / Tight colour the transient before pickup simulation." },
  { "FX", 12, "Gate, compressor and the full wah engine run before EQ and the four NAM/IR slots; Tremolo, Chorus, Flanger and the mono Octaver follow, then Delay, Echo and algorithmic reverb and an optional stereo Leslie. PANIC switches every effect off without touching EQ or the slots. LOW CPU uses the lean wah path and bypasses the Leslie." },
  { "WAH", 12, "Sweep, Envelope, Touch, Talk, Pedal or Off. Crybaby / Vox / Bass voicings, four sweep shapes, resonance, low / high range, envelope attack / release / hold, drive and mix. The original Wah On / Sensitivity / Depth remain live aliases." },
  { "LESLIE", 6, "Stereo dual-rotor cabinet after Reverb. Stop, Slow, Medium or Fast with adjustable ramp, horn / bass balance, Doppler depth and horn drive. Off by default; LOW CPU bypasses it completely." },
  { "INPUT", 6, "AUTO uses keys when you play and switches to the host audio input (sidechain in the VST) when it receives audio. EXTERNAL / KEYS force one." },
  { "PICKUP", 4, "Bridge / middle / neck taps feed a resonant pickup voice and tone control before the NAM/IR slots. The voice sets the resonant peak and cable low-pass; humbucker adds a darker blend." },
  { "STYLE", 3, "Legacy styles set tone and FX but leave EQ alone. Instrument presets 9-18 set Instrument, Bass Style, pickup/body, FX and a character EQ (bass-heavy for basses); bass presets turn Delay and Echo off. Jazz Solo Octave adds the upper octave; Double Bass Octave adds the sub octave. No preset replaces the NAM/IR slots, full Wah, Leslie or Low CPU." }
};
static const char *PARAM_GROUPS[P_COUNT];  /* filled in init: one card per parameter */

static const char *const ON_OFF[] = { "OFF", "ON" };
enum { INPUT_AUTO = 0, INPUT_EXTERNAL = 1, INPUT_KEYS = 2 };
static const char *const SOURCE_NAMES[] = { "AUTO", "EXTERNAL", "KEYS" };
static const char *const INPUT_MODE_NAMES[] = { "AUTO", "EXTERNAL", "KEYS" };
static const char *const STRING_TYPES[] = {
  "Guitar", "Bass", "12 String", "Mandolin", "Upright Bass"
};
static const char *const PICK_POSITIONS[] = { "Bridge", "Middle", "Neck" };
static const char *const BASS_STYLES[] = { "Thumb", "2 Finger", "Slap", "Upright" };
static const char *const PICKUP_MODES[] = {
  "Bridge", "Bridge+Middle", "Middle", "Middle+Neck", "Neck", "All 3"
};
static const char *const PICKUP_VOICES[] = {
  "Single Coil", "P90", "Humbucker", "Hot Humbucker"
};
static const char *const ECHO_MODES[] = { "Analogue", "Tape" };
static const char *const BODY_TYPES[] = { "Electric", "Semi-Hollow", "Acoustic" };
static const char *const SLAP_TONES[] = { "Warm", "Woody", "Tight" };
static const char *const STYLE_NAMES[] = {
  "Custom", "Clean", "Blues", "Rock", "Jazz", "Funk", "Country", "Metal", "Acoustic",
  "Jazz Double Bass", "Rockabilly Double Bass", "Memphis Electric Bass",
  "Motown Electric Bass", "Rock Bass", "Funk Bass", "Acoustic Guitar", "Electric Guitar",
  "Jazz Solo Octave", "Double Bass Octave"
};
static const char *const DELAY_PRESETS[] = { "Slapback", "Analog", "Tape" };
static const char *const WAH_MODES[] = {
  "Off", "Sweep", "Envelope", "Touch", "Talk", "Pedal"
};
static const char *const WAH_VOICINGS[] = { "Crybaby", "Vox", "Bass" };
static const char *const WAH_SHAPES[] = { "Sine", "Triangle", "Saw", "Square" };
static const char *const TREMOLO_SHAPES[] = { "Sine", "Triangle", "Square" };
static const char *const LESLIE_SPEEDS[] = { "Stop", "Slow", "Medium", "Fast" };
#define PLEVEL(n) { "slot" #n "_level", "Slot " #n " Level", 0.0f, 2.0f, 1.0f, "", 0, 0 }
#define PBYPASS(n) { "slot" #n "_bypass", "Slot " #n " Bypass", 0.0f, 1.0f, 0.0f, "", 2, ON_OFF }
static const vibe_param PARAMS[] = {
  PLEVEL(1), PLEVEL(2), PLEVEL(3), PLEVEL(4),
  PBYPASS(1), PBYPASS(2), PBYPASS(3), PBYPASS(4),
  { "chain_slots", "Chain Slots", 1.0f, (float)NAM_SLOTS, (float)NAM_SLOTS, "", 0, 0 },
  { "eq_bass", "Bass", -18.0f, 18.0f, 0.0f, "dB", 0, 0 },
  { "eq_mid", "Middle", -18.0f, 18.0f, 0.0f, "dB", 0, 0 },
  { "eq_treble", "Treble", -18.0f, 18.0f, 0.0f, "dB", 0, 0 },
  { "eq_on", "EQ On", 0.0f, 1.0f, 1.0f, "", 2, ON_OFF },
  { "input_source", "Input Source", 0.0f, 2.0f, 0.0f, "", 3, SOURCE_NAMES },
  { "string_type", "Instrument", 0.0f, 4.0f, 0.0f, "", 5, STRING_TYPES },
  { "pick_position", "Pick Position", 0.0f, 2.0f, 1.0f, "", 3, PICK_POSITIONS },
  { "damping", "Damping", 0.0f, 1.0f, 0.70f, "", 0, 0 },
  { "brightness", "Brightness", 0.0f, 1.0f, 0.65f, "", 0, 0 },
  { "output_level", "Output Level", 0.0f, 2.0f, 1.0f, "", 0, 0 },
  { "bass_style", "Bass Style", 0.0f, 3.0f, 0.0f, "", 4, BASS_STYLES },
  { "gate_on", "Gate", 0.0f, 1.0f, 1.0f, "", 2, ON_OFF },
  { "gate_threshold", "Gate Threshold", -60.0f, 0.0f, -54.0f, "dB", 0, 0 },
  { "comp_on", "Compressor", 0.0f, 1.0f, 1.0f, "", 2, ON_OFF },
  { "comp_threshold", "Comp Threshold", -36.0f, 0.0f, -24.0f, "dB", 0, 0 },
  { "comp_ratio", "Comp Ratio", 1.0f, 10.0f, 3.0f, ":1", 0, 0 },
  { "wah_on", "Auto-Wah", 0.0f, 1.0f, 1.0f, "", 2, ON_OFF },
  { "wah_sensitivity", "Wah Sensitivity", 0.0f, 1.0f, 0.45f, "", 0, 0 },
  { "wah_depth", "Wah Depth", 0.0f, 1.0f, 0.35f, "", 0, 0 },
  { "delay_on", "Delay", 0.0f, 1.0f, 1.0f, "", 2, ON_OFF },
  { "delay_mix", "Delay Mix", 0.0f, 1.0f, 0.20f, "", 0, 0 },
  { "delay_feedback", "Delay Feedback", 0.0f, 0.9f, 0.25f, "", 0, 0 },
  { "delay_time", "Delay Time", 20.0f, 600.0f, 280.0f, "ms", 0, 0 },
  { "delay_preset", "Delay Preset", 0.0f, 2.0f, 1.0f, "", 3, DELAY_PRESETS },
  { "reverb_on", "Reverb", 0.0f, 1.0f, 1.0f, "", 2, ON_OFF },
  { "reverb_room", "Reverb Room", 0.0f, 1.0f, 0.45f, "", 0, 0 },
  { "reverb_damp", "Reverb Damp", 0.0f, 1.0f, 0.45f, "", 0, 0 },
  { "reverb_mix", "Reverb Mix", 0.0f, 1.0f, 0.18f, "", 0, 0 },
  { "pickup_mode", "Pickup Blend", 0.0f, 5.0f, 1.0f, "", 6, PICKUP_MODES },
  { "pickup_tone", "Pickup Tone", 0.0f, 1.0f, 1.0f, "", 0, 0 },
  { "pickup_humbucker", "Humbucker", 0.0f, 1.0f, 0.0f, "", 2, ON_OFF },
  { "echo_on", "Echo", 0.0f, 1.0f, 1.0f, "", 2, ON_OFF },
  { "echo_mode", "Echo Mode", 0.0f, 1.0f, 1.0f, "", 2, ECHO_MODES },
  { "echo_time", "Echo Time", 20.0f, 600.0f, 350.0f, "ms", 0, 0 },
  { "echo_feedback", "Echo Feedback", 0.0f, 0.9f, 0.35f, "", 0, 0 },
  { "echo_mix", "Echo Mix", 0.0f, 1.0f, 0.25f, "", 0, 0 },
  { "body_on", "Body Resonator", 0.0f, 1.0f, 1.0f, "", 2, ON_OFF },
  { "body_type", "Body Type", 0.0f, 2.0f, 0.0f, "", 3, BODY_TYPES },
  { "body_mix", "Body Mix", 0.0f, 1.0f, 0.20f, "", 0, 0 },
  { "style_preset", "Style Preset", 0.0f, (float)NAM_STYLE_COUNT - 1.0f, 0.0f, "", NAM_STYLE_COUNT, STYLE_NAMES },
  { "pickup_voice", "Pickup Voice", 0.0f, 3.0f, 0.0f, "", 4, PICKUP_VOICES },
  { "slap_on", "Upright Slap", 0.0f, 1.0f, 1.0f, "", 2, ON_OFF },
  { "slap_probability", "Slap Probability", 0.0f, 1.0f, 0.20f, "", 0, 0 },
  { "slap_level", "Slap Level", 0.0f, 1.0f, 0.25f, "", 0, 0 },
  { "slap_tone", "Slap Tone", 0.0f, 2.0f, 0.0f, "", 3, SLAP_TONES },
  { "wah_mode", "Wah Mode", 0.0f, 5.0f, 2.0f, "", 6, WAH_MODES },
  { "wah_voicing", "Wah Voicing", 0.0f, 2.0f, 0.0f, "", 3, WAH_VOICINGS },
  { "wah_shape", "Sweep Shape", 0.0f, 3.0f, 0.0f, "", 4, WAH_SHAPES },
  { "wah_speed", "Wah Speed", 0.1f, 10.0f, 2.4f, "Hz", 0, 0 },
  { "wah_res", "Wah Resonance", 0.7f, 12.0f, 5.5f, "", 0, 0 },
  { "wah_low", "Wah Low", 100.0f, 7000.0f, 330.0f, "Hz", 0, 0 },
  { "wah_high", "Wah High", 800.0f, 12000.0f, 3400.0f, "Hz", 0, 0 },
  { "wah_attack", "Wah Attack", 1.0f, 200.0f, 12.0f, "ms", 0, 0 },
  { "wah_release", "Wah Release", 20.0f, 1000.0f, 180.0f, "ms", 0, 0 },
  { "wah_hold", "Wah Hold", 0.0f, 500.0f, 120.0f, "ms", 0, 0 },
  { "wah_drive", "Wah Drive", 0.0f, 1.0f, 0.2f, "", 0, 0 },
  { "wah_mix", "Wah Mix", 0.0f, 1.0f, 0.9f, "", 0, 0 },
  { "leslie_on", "Leslie", 0.0f, 1.0f, 0.0f, "", 2, ON_OFF },
  { "leslie_speed", "Rotor Speed", 0.0f, 3.0f, 1.0f, "", 4, LESLIE_SPEEDS },
  { "leslie_ramp", "Rotor Ramp", 0.05f, 10.0f, 1.5f, "s", 0, 0 },
  { "leslie_balance", "Horn / Bass", 0.0f, 1.0f, 0.55f, "", 0, 0 },
  { "leslie_depth", "Rotor Depth", 0.0f, 1.0f, 0.75f, "", 0, 0 },
  { "leslie_drive", "Horn Drive", 0.0f, 1.0f, 0.25f, "", 0, 0 },
  { "low_cpu", "Low CPU", 0.0f, 1.0f, 0.0f, "", 2, ON_OFF },
  { "tremolo_on", "Tremolo", 0.0f, 1.0f, 0.0f, "", 2, ON_OFF },
  { "tremolo_depth", "Tremolo Depth", 0.0f, 1.0f, 0.55f, "", 0, 0 },
  { "tremolo_rate", "Tremolo Rate", 0.1f, 12.0f, 5.2f, "Hz", 0, 0 },
  { "tremolo_shape", "Tremolo Shape", 0.0f, 2.0f, 0.0f, "", 3, TREMOLO_SHAPES },
  { "chorus_on", "Chorus", 0.0f, 1.0f, 0.0f, "", 2, ON_OFF },
  { "chorus_mix", "Chorus Mix", 0.0f, 1.0f, 0.45f, "", 0, 0 },
  { "chorus_rate", "Chorus Rate", 0.1f, 5.0f, 0.45f, "Hz", 0, 0 },
  { "chorus_depth", "Chorus Depth", 0.0f, 1.0f, 0.55f, "", 0, 0 },
  { "flanger_on", "Flanger", 0.0f, 1.0f, 0.0f, "", 2, ON_OFF },
  { "flanger_mix", "Flanger Mix", 0.0f, 1.0f, 0.50f, "", 0, 0 },
  { "flanger_rate", "Flanger Rate", 0.05f, 8.0f, 0.35f, "Hz", 0, 0 },
  { "flanger_depth", "Flanger Depth", 0.0f, 1.0f, 0.55f, "", 0, 0 },
  { "octave_on", "Octaver", 0.0f, 1.0f, 0.0f, "", 2, ON_OFF },
  { "octave_sub", "Sub Octave", 0.0f, 1.0f, 0.60f, "", 0, 0 },
  { "octave_up", "Upper Octave", 0.0f, 1.0f, 0.45f, "", 0, 0 },
  { "octave_mix", "Octave Mix", 0.0f, 1.0f, 0.70f, "", 0, 0 }
};

static const char *const HELP[] = {
  "MENU", "cycle TONE / SOURCE / SLOTS / FX / MEDIA", "F1-F3 TONE", "bass / mid / treble",
  "F4 TONE", "toggle EQ on / off", "F5 TONE", "SOURCE page",
  "F6 TONE", "media browser", "F1-F6 SOURCE", "type / pick / damp / bright / level / style / slots",
  "F6 SOURCE", "SLOTS page", "K1 SOURCE", "reset string settings",
  "K2 SOURCE", "cycle string type", "K3 / K4", "nudge the selected value",
  "KNOBS 1-3", "EQ / source / slot values", "KNOB A", "cycle pages",
  "DATA / ENC", "adjust the selected value", "LEFT / RIGHT", "move the selection",
  "SLOTS PAGE", "F1-F6 pick a slot / page", "FX PAGE", "eight coloured pedals",
  "F1-F6 FX", "select gate / comp / wah / delay / reverb / echo", "K1 FX", "cycle BODY / LESLIE",
  "F6 FX", "select ECHO pedal", "K2 FX", "cycle delay preset",
  "K6 FX", "PANIC: all FX off",
  "VE_1-4 FX", "selected pedal controls", "PANIC", "all FX off",
  "PICKUP", "bridge / middle / neck taps", "PICKUP VOICE", "single coil / P90 / humbucker / hot",
  "PICKUP TONE", "500 Hz - 12 kHz", "BODY", "four resonant modes before the pickup",
  "BASS", "octave below keys: thick dark strings with a long tail",
  "BASS STYLE", "thumb / 2 finger / slap / upright",
  "SLAP", "hard notes: woody upright knock / electric pop",
  "SLAP TONE", "Warm / Woody / Tight fingerboard colour",
  "STYLE 0-8", "legacy styles: EQ stays untouched",
  "STYLE 9-16", "instrument presets set FX and character EQ",
  "RETURN", "back one level / close help", "HOME", "this overview",
  "REC / STOP / PLAY", "reset / chain off / chain on",
  "KEYS / PADS", "pluck the built-in strings", "input_source", "0 = auto / 1 = host audio in / 2 = keys"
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
static void eq_sync(void);
static void set_eq_param(int id, int v);
static void guitar_sync(void);
static void set_guitar_param(int id, int v);
static int guitar_scaled(int id, float value);
static void apply_guitar_cfg(const nam_chain_cfg *c);
static void set_pickup_param(int id, int v);
static int pickup_scaled(int id, float value);
static void apply_pickup_cfg(const nam_chain_cfg *c);
static void set_pickup_voice(int v);
static void apply_slap_cfg(const nam_chain_cfg *c);
static void set_slap_param(int id, int v);
static int slap_scaled(int id, float value);
static void fx_sync(void);
static void set_fx_param(int id, int v);
static void set_fx_control(int id, int v);
static int fx_scaled(int id, float value);
static void apply_fx_cfg(const nam_chain_cfg *c);
static void set_delay_preset(int preset);
static void apply_style_preset(int preset);
static void select_style_preset(int preset);
static void panic_fx(void);
static void toggle_fx(int k);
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
  if (line[0]) scat(line, " | ", sizeof line);
  {
    int m = aget(&g_input);
    if (m < 0 || m > INPUT_KEYS) m = INPUT_AUTO;
    scat(line, INPUT_MODE_NAMES[m], sizeof line);
    scat(line, "/", sizeof line);
    scat(line, aget(&g_input_active) ? "EXTERNAL" : "KEYS", sizeof line);
  }
  scat(line, " | ", sizeof line);
  scat(line, aget(&g_master) ? "PLAY" : "STOP", sizeof line);
  scat(line, " | IN ", sizeof line);
  scat(line, vg_itoa(aget(&g_in_peak) / 10, t), sizeof line);
  scat(line, "%", sizeof line);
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

/* ---- post-chain 3-band EQ --------------------------------------------------- */

static const int EQ_MIN[4] = { -180, -180, -180, 0 };
static const int EQ_MAX[4] = { 180, 180, 180, 1 };
static const int EQ_SCALE[4] = { 10, 10, 10, 1 };

static int eq_index(int id) { return id >= P_EQ_FIRST && id <= P_EQ_LAST ? id - P_EQ_FIRST : -1; }

static void eq_set_raw(int id, int v)
{
  int k = eq_index(id);
  if (k < 0) return;
  if (v < EQ_MIN[k]) v = EQ_MIN[k];
  if (v > EQ_MAX[k]) v = EQ_MAX[k];
  aset(&g_eq[k], v);
}

static void eq_sync(void)
{
  nam_eq_params p;
  p.bass = aget(&g_eq[P_EQ_BASS - P_EQ_FIRST]);
  p.mid = aget(&g_eq[P_EQ_MID - P_EQ_FIRST]);
  p.treble = aget(&g_eq[P_EQ_TREBLE - P_EQ_FIRST]);
  p.on = aget(&g_eq[P_EQ_ON - P_EQ_FIRST]);
  nam_eq_prepare(&p);
}

static void set_eq_param(int id, int v)
{
  int k = eq_index(id);
  if (k < 0) return;
  eq_set_raw(id, v);
  eq_sync();
  vibe_param_set(id, (float)aget(&g_eq[k]) / (float)EQ_SCALE[k]);
}

static int param_scaled(int id, float value)
{
  int k = eq_index(id);
  float s;
  if (k < 0) return 0;
  s = (float)EQ_SCALE[k];
  return (int)(value * s + (value >= 0.0f ? 0.5f : -0.5f));
}

/* ---- built-in guitar source parameters -------------------------------------- */

static const int GUITAR_MAX[6] = {
  NAM_GUITAR_TYPE_COUNT - 1, 2, 1000, 1000, 2000, NAM_BASS_STYLE_COUNT - 1
};

static int guitar_index(int id)
{
  return id >= P_GUITAR_FIRST && id <= P_GUITAR_LAST ? id - P_GUITAR_FIRST : -1;
}

static void guitar_sync(void)
{
  nam_guitar_params p;
  p.type = aget(&g_guitar[P_STRING_TYPE - P_GUITAR_FIRST]);
  p.pick = aget(&g_guitar[P_PICK_POSITION - P_GUITAR_FIRST]);
  p.damping = aget(&g_guitar[P_DAMPING - P_GUITAR_FIRST]);
  p.brightness = aget(&g_guitar[P_BRIGHTNESS - P_GUITAR_FIRST]);
  p.level = aget(&g_guitar[P_OUTPUT_LEVEL - P_GUITAR_FIRST]);
  p.style = aget(&g_guitar[P_BASS_STYLE - P_GUITAR_FIRST]);
  p.pickup = aget(&g_pickup[P_PICKUP_MODE - P_PICKUP_FIRST]);
  p.voice = aget(&g_pickup_voice);
  p.tone = aget(&g_pickup[P_PICKUP_TONE - P_PICKUP_FIRST]);
  p.humbucker = aget(&g_pickup[P_PICKUP_HUMBUCKER - P_PICKUP_FIRST]);
  p.body_on = aget(&g_fx[NAM_RIG_BODY_ON]);
  p.body_type = aget(&g_fx[NAM_RIG_BODY_TYPE]);
  p.body_mix = aget(&g_fx[NAM_RIG_BODY_MIX]);
  p.slap_on = aget(&g_slap[P_SLAP_ON - P_SLAP_FIRST]);
  p.slap_probability = aget(&g_slap[P_SLAP_PROBABILITY - P_SLAP_FIRST]);
  p.slap_level = aget(&g_slap[P_SLAP_LEVEL - P_SLAP_FIRST]);
  p.slap_tone = aget(&g_slap[P_SLAP_TONE - P_SLAP_FIRST]);
  nam_guitar_prepare(&p);
}

static void set_guitar_param(int id, int v)
{
  int k = guitar_index(id);
  if (k < 0) return;
  if (v < 0) v = 0;
  if (v > GUITAR_MAX[k]) v = GUITAR_MAX[k];
  aset(&g_guitar[k], v);
  guitar_sync();
  vibe_param_set(id, (float)v / ((k < 2 || k == 5) ? 1.0f : 1000.0f));
}

static int guitar_scaled(int id, float value)
{
  int k = guitar_index(id);
  if (k < 0) return 0;
  return (int)(value * ((k < 2 || k == 5) ? 1.0f : 1000.0f) + 0.5f);
}

/* Selecting a bass instrument from the Editor, DAW or device sets its character
 * EQ. A style patch still applies its own EQ first, and explicit config tone
 * keys are written afterwards, so they always win. */
static void apply_bass_instrument_eq(void)
{
  set_eq_param(P_EQ_BASS, NAM_BASS_EQ_BASS);
  set_eq_param(P_EQ_MID, NAM_BASS_EQ_MID);
  set_eq_param(P_EQ_TREBLE, NAM_BASS_EQ_TREBLE);
  set_eq_param(P_EQ_ON, 1);
}

static void set_instrument_type(int type)
{
  set_guitar_param(P_STRING_TYPE, type);
  if (NAM_IS_BASS_TYPE(type)) apply_bass_instrument_eq();
}

static void apply_guitar_cfg(const nam_chain_cfg *c)
{
  int styled;
  if (!c) return;
  styled = c->style > NAM_STYLE_CUSTOM;
  /* With a real style patch, an omitted key must inherit the preset instead of
   * the parser's hardcoded fallback. Custom keeps the old default behaviour. */
  if (!styled || (c->has_guitar & NAM_CFG_G_TYPE))
    set_instrument_type(c->guitar_type);
  if (!styled || (c->has_guitar & NAM_CFG_G_PICK))
    set_guitar_param(P_PICK_POSITION, c->guitar_pick);
  if (!styled || (c->has_guitar & NAM_CFG_G_DAMPING))
    set_guitar_param(P_DAMPING, (int)(c->guitar_damping * 1000.0f + 0.5f));
  if (!styled || (c->has_guitar & NAM_CFG_G_BRIGHTNESS))
    set_guitar_param(P_BRIGHTNESS, (int)(c->guitar_brightness * 1000.0f + 0.5f));
  if (!styled || (c->has_guitar & NAM_CFG_G_LEVEL))
    set_guitar_param(P_OUTPUT_LEVEL, (int)(c->guitar_level * 1000.0f + 0.5f));
  if (!styled || (c->has_guitar & NAM_CFG_G_STYLE))
    set_guitar_param(P_BASS_STYLE, c->guitar_style);
}

/* ---- output pickup monitoring ------------------------------------------------ */

static int pickup_index(int id)
{
  return id >= P_PICKUP_FIRST && id <= P_PICKUP_LAST ? id - P_PICKUP_FIRST : -1;
}

static void set_pickup_param(int id, int v)
{
  int k = pickup_index(id);
  if (k < 0) return;
  if (v < 0) v = 0;
  if (v > (k == 0 ? NAM_PICKUP_MODE_COUNT - 1 : 1000)) v = k == 0 ? NAM_PICKUP_MODE_COUNT - 1 : 1000;
  aset(&g_pickup[k], v);
  guitar_sync();
  vibe_param_set(id, (float)v / (k == 0 ? 1.0f : 1000.0f));
}

static int pickup_scaled(int id, float value)
{
  int k = pickup_index(id);
  if (k < 0) return 0;
  return (int)(value * (k == 0 ? 1.0f : 1000.0f) + 0.5f);
}

static void set_pickup_voice(int v)
{
  if (v < 0) v = 0;
  if (v >= NAM_PICKUP_VOICE_COUNT) v = NAM_PICKUP_VOICE_COUNT - 1;
  aset(&g_pickup_voice, v);
  guitar_sync();
  vibe_param_set(P_PICKUP_VOICE, (float)v);
}

static void apply_pickup_cfg(const nam_chain_cfg *c)
{
  int styled;
  if (!c) return;
  styled = c->style > NAM_STYLE_CUSTOM;
  if (!styled || (c->has_guitar & NAM_CFG_G_PICKUP))
    set_pickup_param(P_PICKUP_MODE, c->guitar_pickup);
  if (!styled || (c->has_guitar & NAM_CFG_G_VOICE))
    set_pickup_voice(c->guitar_voice);
  if (!styled || (c->has_guitar & NAM_CFG_G_TONE))
    set_pickup_param(P_PICKUP_TONE, (int)(c->guitar_pickup_tone * 1000.0f + 0.5f));
  if (!styled || (c->has_guitar & NAM_CFG_G_HUMBUCKER))
    set_pickup_param(P_PICKUP_HUMBUCKER, c->guitar_humbucker ? 1000 : 0);
}

/* ---- upright body-knock / fingerboard slap ----------------------------------- */

static int slap_index(int id)
{
  return id >= P_SLAP_FIRST && id <= P_SLAP_LAST ? id - P_SLAP_FIRST : -1;
}

static void set_slap_param(int id, int v)
{
  int k = slap_index(id);
  if (k < 0) return;
  if (v < 0) v = 0;
  if (k == 0 || k == 3) { if (v > (k == 0 ? 1 : NAM_SLAP_TONE_COUNT - 1)) v = k == 0 ? 1 : NAM_SLAP_TONE_COUNT - 1; }
  else if (v > 1000) v = 1000;
  aset(&g_slap[k], v);
  guitar_sync();
  vibe_param_set(id, (float)v / (k == 0 || k == 3 ? 1.0f : 1000.0f));
}

static int slap_scaled(int id, float value)
{
  int k = slap_index(id);
  if (k < 0) return 0;
  return (int)(value * (k == 0 || k == 3 ? 1.0f : 1000.0f) + 0.5f);
}

static void apply_slap_cfg(const nam_chain_cfg *c)
{
  int styled;
  if (!c) return;
  styled = c->style > NAM_STYLE_CUSTOM;
  if (!styled || (c->has_slap & NAM_CFG_SLAP_ON))
    set_slap_param(P_SLAP_ON, c->slap_on);
  if (!styled || (c->has_slap & NAM_CFG_SLAP_PROBABILITY))
    set_slap_param(P_SLAP_PROBABILITY, c->slap_probability);
  if (!styled || (c->has_slap & NAM_CFG_SLAP_LEVEL))
    set_slap_param(P_SLAP_LEVEL, c->slap_level);
  if (!styled || (c->has_slap & NAM_CFG_SLAP_TONE))
    set_slap_param(P_SLAP_TONE, c->slap_tone);
}

/* ---- guitar-rig FX parameters ------------------------------------------------ */

static const int FX_MIN[NAM_RIG_COUNT] = {
  0, -600, 0, -360, 10, 0, 0, 0, 0, 0, 0, 20, 0, 0, 0, 0, 0,
  0, 0, 20, 0, 0, 0, 0, 0,
  /* 1.9: mode/choices are integers; Hz, ms and seconds are x1000. */
  0, 0, 0, 100, 700, 100000, 800000, 1000, 20000, 0, 0, 0,
  0, 0, 50, 0, 0, 0, 0,
  /* 1.10: tremolo, chorus, flanger, octaver. */
  0, 0, 100, 0, 0, 0, 100, 0, 0, 0, 50, 0, 0, 0, 0, 0
};
static const int FX_MAX[NAM_RIG_COUNT] = {
  1, 0, 1, 0, 100, 1, 1000, 1000, 1, 1000, 900, 600, 2, 1, 1000, 1000, 1000,
  1, 1, 600, 900, 1000, 1, 2, 1000,
  5, 2, 3, 10000, 12000, 7000000, 12000000, 200000, 1000000, 500000, 1000, 1000,
  1, 3, 10000, 1000, 1000, 1000, 1,
  1, 1000, 12000, 2, 1, 1000, 5000, 1000, 1, 1000, 8000, 1000,
  1, 1000, 1000, 1000
};
static const int FX_SCALE[NAM_RIG_COUNT] = {
  1, 10, 1, 10, 10, 1, 1000, 1000, 1, 1000, 1000, 1, 1, 1, 1000, 1000, 1000,
  1, 1, 1, 1000, 1000, 1, 1, 1000,
  1, 1, 1, 1000, 1000, 1000, 1000, 1000, 1000, 1000, 1000, 1000,
  1, 1, 1000, 1000, 1000, 1000, 1,
  1, 1000, 1000, 1, 1, 1000, 1000, 1000, 1, 1000, 1000, 1000,
  1, 1000, 1000, 1000
};
static const float FX_STEP[NAM_RIG_COUNT] = {
  1.0f, 1.0f, 1.0f, 1.0f, 0.1f, 1.0f, 0.01f, 0.01f, 1.0f, 0.01f,
  0.01f, 5.0f, 1.0f, 1.0f, 0.01f, 0.01f, 0.01f,
  1.0f, 1.0f, 5.0f, 0.01f, 0.01f, 1.0f, 1.0f, 0.01f,
  1.0f, 1.0f, 1.0f, 0.05f, 0.1f, 10.0f, 10.0f, 1.0f, 5.0f, 5.0f, 0.01f, 0.01f,
  1.0f, 1.0f, 0.05f, 0.01f, 0.01f, 0.01f, 1.0f,
  1.0f, 0.01f, 0.01f, 1.0f, 1.0f, 0.01f, 0.01f, 0.01f,
  1.0f, 0.01f, 0.01f, 0.01f, 1.0f, 0.01f, 0.01f, 0.01f
};
static int fx_defaults[NAM_RIG_COUNT];
static const int FX_ON_PARAM[FX_EFFECTS] = {
  P_GATE_ON, P_COMP_ON, P_WAH_ON, P_DELAY_ON, P_REVERB_ON, P_ECHO_ON,
  P_BODY_ON, P_LESLIE_ON,
  P_TREMOLO_ON, P_CHORUS_ON, P_FLANGER_ON, P_OCTAVE_ON
};
static const char *const FX_KEYS[NAM_RIG_COUNT] = {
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
static const char *const FX_PEDAL_NAME[FX_PEDALS] = {
  "GATE", "COMP", "WAH", "DELAY", "REVERB", "ECHO", "BODY", "LESLIE"
};
static const uint32_t FX_PEDAL_COLOR[FX_PEDALS] = {
  C_GATE, C_COMP, C_WAH, C_DELAY, C_REVERB, C_ECHO, C_BODY, C_LESLIE
};
static const int FX_PEDAL_PARAMS[FX_PEDALS][4] = {
  { P_GATE_THRESHOLD, -1, -1, -1 },
  { P_COMP_THRESHOLD, P_COMP_RATIO, -1, -1 },
  { P_WAH_MODE, P_WAH_SENSITIVITY, P_WAH_DEPTH, P_LOW_CPU },
  { P_DELAY_MIX, P_DELAY_FEEDBACK, P_DELAY_TIME, P_DELAY_PRESET },
  { P_REVERB_ROOM, P_REVERB_DAMP, P_REVERB_MIX, -1 },
  { P_ECHO_MODE, P_ECHO_TIME, P_ECHO_FEEDBACK, P_ECHO_MIX },
  { P_BODY_TYPE, P_BODY_MIX, -1, -1 },
  { P_LESLIE_SPEED, P_LESLIE_RAMP, P_LESLIE_BALANCE, P_LESLIE_DEPTH }
};
static const char *const FX_PEDAL_CTL_NAME[FX_PEDALS][4] = {
  { "THRESH", "", "", "" },
  { "THRESH", "RATIO", "", "" },
  { "MODE", "SENS", "DEPTH", "LOW CPU" },
  { "MIX", "FDBK", "TIME", "PRESET" },
  { "ROOM", "DAMP", "MIX", "" },
  { "MODE", "TIME", "FDBK", "MIX" },
  { "TYPE", "MIX", "", "" },
  { "SPEED", "RAMP", "HORN", "DEPTH" }
};
static const int FX_PEDAL_COUNT[FX_PEDALS] = { 1, 2, 4, 4, 3, 4, 2, 4 };

static int rig_index(int id)
{
  return id >= P_RIG_FIRST && id <= P_RIG_LAST ? id - P_RIG_FIRST + NAM_FX_COUNT : -1;
}

static int new_index(int id)
{
  return id >= P_NEW_FIRST && id <= P_NEW_LAST ? id - P_NEW_FIRST + NAM_RIG_V1_COUNT : -1;
}

static int fx_index(int id)
{
  int k = id >= P_FX_FIRST && id <= P_FX_LAST ? id - P_FX_FIRST : -1;
  if (k >= 0) return k;
  k = rig_index(id);
  return k >= 0 ? k : new_index(id);
}

/* effects.h rig index -> stable DAW parameter id, including the 1.9 tail. */
static int fx_param_id(int k)
{
  if (k < NAM_FX_COUNT) return P_FX_FIRST + k;
  if (k < NAM_RIG_V1_COUNT) return P_RIG_FIRST + k - NAM_FX_COUNT;
  return P_NEW_FIRST + k - NAM_RIG_V1_COUNT;
}

static void fx_sync(void)
{
  nam_fx_params p;
  p.gate_on = aget(&g_fx[NAM_FX_GATE_ON]);
  p.gate_threshold = aget(&g_fx[NAM_FX_GATE_THRESHOLD]);
  p.comp_on = aget(&g_fx[NAM_FX_COMP_ON]);
  p.comp_threshold = aget(&g_fx[NAM_FX_COMP_THRESHOLD]);
  p.comp_ratio = aget(&g_fx[NAM_FX_COMP_RATIO]);
  p.wah_on = aget(&g_fx[NAM_FX_WAH_ON]);
  p.wah_sensitivity = aget(&g_fx[NAM_FX_WAH_SENSITIVITY]);
  p.wah_depth = aget(&g_fx[NAM_FX_WAH_DEPTH]);
  p.delay_on = aget(&g_fx[NAM_FX_DELAY_ON]);
  p.delay_mix = aget(&g_fx[NAM_FX_DELAY_MIX]);
  p.delay_feedback = aget(&g_fx[NAM_FX_DELAY_FEEDBACK]);
  p.delay_time = aget(&g_fx[NAM_FX_DELAY_TIME]);
  p.delay_preset = aget(&g_fx[NAM_FX_DELAY_PRESET]);
  p.reverb_on = aget(&g_fx[NAM_FX_REVERB_ON]);
  p.reverb_room = aget(&g_fx[NAM_FX_REVERB_ROOM]);
  p.reverb_damp = aget(&g_fx[NAM_FX_REVERB_DAMP]);
  p.reverb_mix = aget(&g_fx[NAM_FX_REVERB_MIX]);
  p.echo_on = aget(&g_fx[NAM_RIG_ECHO_ON]);
  p.echo_mode = aget(&g_fx[NAM_RIG_ECHO_MODE]);
  p.echo_time = aget(&g_fx[NAM_RIG_ECHO_TIME]);
  p.echo_feedback = aget(&g_fx[NAM_RIG_ECHO_FEEDBACK]);
  p.echo_mix = aget(&g_fx[NAM_RIG_ECHO_MIX]);
  p.body_on = aget(&g_fx[NAM_RIG_BODY_ON]);
  p.body_type = aget(&g_fx[NAM_RIG_BODY_TYPE]);
  p.body_mix = aget(&g_fx[NAM_RIG_BODY_MIX]);
  p.tremolo_on = aget(&g_fx[NAM_RIG_TREMOLO_ON]);
  p.tremolo_depth = aget(&g_fx[NAM_RIG_TREMOLO_DEPTH]);
  p.tremolo_rate = aget(&g_fx[NAM_RIG_TREMOLO_RATE]);
  p.tremolo_shape = aget(&g_fx[NAM_RIG_TREMOLO_SHAPE]);
  p.chorus_on = aget(&g_fx[NAM_RIG_CHORUS_ON]);
  p.chorus_mix = aget(&g_fx[NAM_RIG_CHORUS_MIX]);
  p.chorus_rate = aget(&g_fx[NAM_RIG_CHORUS_RATE]);
  p.chorus_depth = aget(&g_fx[NAM_RIG_CHORUS_DEPTH]);
  p.flanger_on = aget(&g_fx[NAM_RIG_FLANGER_ON]);
  p.flanger_mix = aget(&g_fx[NAM_RIG_FLANGER_MIX]);
  p.flanger_rate = aget(&g_fx[NAM_RIG_FLANGER_RATE]);
  p.flanger_depth = aget(&g_fx[NAM_RIG_FLANGER_DEPTH]);
  p.octave_on = aget(&g_fx[NAM_RIG_OCTAVE_ON]);
  p.octave_sub = aget(&g_fx[NAM_RIG_OCTAVE_SUB]);
  p.octave_up = aget(&g_fx[NAM_RIG_OCTAVE_UP]);
  p.octave_mix = aget(&g_fx[NAM_RIG_OCTAVE_MIX]);
  p.full.low_cpu = aget(&g_fx[NAM_RIG_LOW_CPU]);
  p.full.wah_on = p.wah_on;
  p.full.wah_sensitivity = p.wah_sensitivity;
  p.full.wah_depth = p.wah_depth;
  p.full.wah_mode = aget(&g_fx[NAM_RIG_WAH_MODE]);
  p.full.wah_voicing = aget(&g_fx[NAM_RIG_WAH_VOICING]);
  p.full.wah_shape = aget(&g_fx[NAM_RIG_WAH_SHAPE]);
  p.full.wah_speed = aget(&g_fx[NAM_RIG_WAH_SPEED]);
  p.full.wah_res = aget(&g_fx[NAM_RIG_WAH_RES]);
  p.full.wah_low = aget(&g_fx[NAM_RIG_WAH_LOW]);
  p.full.wah_high = aget(&g_fx[NAM_RIG_WAH_HIGH]);
  p.full.wah_attack = aget(&g_fx[NAM_RIG_WAH_ATTACK]);
  p.full.wah_release = aget(&g_fx[NAM_RIG_WAH_RELEASE]);
  p.full.wah_hold = aget(&g_fx[NAM_RIG_WAH_HOLD]);
  p.full.wah_drive = aget(&g_fx[NAM_RIG_WAH_DRIVE]);
  p.full.wah_mix = aget(&g_fx[NAM_RIG_WAH_MIX]);
  p.full.les_on = aget(&g_fx[NAM_RIG_LESLIE_ON]);
  p.full.les_speed = aget(&g_fx[NAM_RIG_LESLIE_SPEED]);
  p.full.les_ramp = aget(&g_fx[NAM_RIG_LESLIE_RAMP]);
  p.full.les_balance = aget(&g_fx[NAM_RIG_LESLIE_BALANCE]);
  p.full.les_depth = aget(&g_fx[NAM_RIG_LESLIE_DEPTH]);
  p.full.les_drive = aget(&g_fx[NAM_RIG_LESLIE_DRIVE]);
  nam_fx_prepare(&p);
}

static void set_fx_param(int id, int v)
{
  int k = fx_index(id);
  if (k < 0) return;
  if (v < FX_MIN[k]) v = FX_MIN[k];
  if (v > FX_MAX[k]) v = FX_MAX[k];
  aset(&g_fx[k], v);
  fx_sync();
  /* Body lives in the guitar source, so its snapshot changes with the FX. */
  if (k == NAM_RIG_BODY_ON || k == NAM_RIG_BODY_TYPE || k == NAM_RIG_BODY_MIX)
    guitar_sync();
  /* Toggles, presets and time changes must not leak an old tail. */
  if (k == NAM_FX_GATE_ON || k == NAM_FX_COMP_ON || k == NAM_FX_WAH_ON ||
      k == NAM_FX_DELAY_ON || k == NAM_FX_REVERB_ON ||
      k == NAM_FX_DELAY_PRESET || k == NAM_RIG_ECHO_ON ||
      k == NAM_RIG_ECHO_MODE || k == NAM_RIG_ECHO_TIME ||
      k == NAM_RIG_WAH_MODE || k == NAM_RIG_LESLIE_ON ||
      k == NAM_RIG_LOW_CPU) nam_fx_reset_request();
  /* A freshly enabled modulation pedal starts from clean lines, but its own
   * off fade must not clear Delay / Echo / Reverb tails. */
  if (v && (k == NAM_RIG_TREMOLO_ON || k == NAM_RIG_CHORUS_ON ||
            k == NAM_RIG_FLANGER_ON || k == NAM_RIG_OCTAVE_ON))
    nam_fx_mod_reset_request();
  vibe_param_set(id, (float)v / (float)FX_SCALE[k]);
}

static int fx_scaled(int id, float value)
{
  int k = fx_index(id);
  float s;
  if (k < 0) return 0;
  s = (float)FX_SCALE[k];
  return (int)(value * s + (value >= 0.0f ? 0.5f : -0.5f));
}

static float fx_value_float(int id)
{
  int k = fx_index(id);
  if (k < 0) return 0.0f;
  return (float)aget(&g_fx[k]) / (float)FX_SCALE[k];
}

static void apply_fx_cfg(const nam_chain_cfg *c)
{
  int styled, i;
  if (!c) return;
  styled = c->style > NAM_STYLE_CUSTOM;
  /* A preset write loads the delay time/feedback/mix too. Do it before the
   * other explicit FX values so per-field overrides still win. */
  i = NAM_FX_DELAY_PRESET;
  if (!styled || (c->has_fx & NAM_CFG_FX_BIT(i))) {
    int id = P_FX_FIRST + i;
    if (!styled || !(c->has_fx & NAM_CFG_FX_BIT(i))) set_fx_param(id, c->fx[i]);
    else set_fx_control(id, c->fx[i]);
  }
  for (i = 0; i < NAM_RIG_COUNT; i++) {
    int id;
    if (i == NAM_FX_DELAY_PRESET) continue;
    if (styled && !(c->has_fx & NAM_CFG_FX_BIT(i))) continue;
    id = fx_param_id(i);
    set_fx_param(id, c->fx[i]);
  }
  nam_fx_reset_request();
}

static int delay_preset_busy;

static void set_delay_preset(int preset)
{
  static const int TIME[3] = { 110, 280, 420 };
  static const int FEEDBACK[3] = { 150, 250, 480 };
  static const int MIX[3] = { 250, 200, 380 };
  if (delay_preset_busy) return;
  if (preset < 0) preset = 0;
  if (preset > 2) preset = 2;
  delay_preset_busy = 1;
  set_fx_param(P_DELAY_PRESET, preset);
  set_fx_param(P_DELAY_TIME, TIME[preset]);
  set_fx_param(P_DELAY_FEEDBACK, FEEDBACK[preset]);
  set_fx_param(P_DELAY_MIX, MIX[preset]);
  delay_preset_busy = 0;
  scpy(status, "delay: ", sizeof status);
  scat(status, DELAY_PRESETS[preset], sizeof status);
}

/* Any UI, DAW or config write to the preset parameter must load its time,
 * feedback and mix too; a raw set_fx_param() would only change the label. */
static void set_fx_control(int id, int v)
{
  if (id == P_DELAY_PRESET) set_delay_preset(v);
  else set_fx_param(id, v);
}

/* One-shot control-flow writes: instrument, pickup voice, body, upright slap,
 * post-instrument effects and, for instrument presets 9+, a character EQ. The
 * four NAM/IR slots and the full Wah / Leslie / Low CPU controls are untouched. */
typedef struct {
  int type, pick, damping, brightness, level, style;
  int pickup, voice, tone, humbucker;
  int body_type, body_mix;
  int slap_on, slap_probability, slap_level, slap_tone;
  int gate_on, gate_threshold;
  int comp_on, comp_threshold, comp_ratio;
  int wah_on, wah_sensitivity, wah_depth;
  int delay_on, delay_preset;
  int echo_on, echo_mode, echo_time, echo_feedback, echo_mix;
  int reverb_on, reverb_room, reverb_damp, reverb_mix;
  int eq_bass, eq_mid, eq_treble, eq_on;  /* raw EQ units: dB x10, on 0/1 */
  int octave_on, octave_sub, octave_up, octave_mix;
} nam_style_patch;

static const nam_style_patch STYLE_PATCH[NAM_STYLE_COUNT] = {
  /* Custom: no writes at all. */
  { 0 },
  /* Clean */ { 0, 1, 650, 700, 1000, 0, 4, 0, 850, 0, 0, 120,
               1, 200, 250, NAM_SLAP_TONE_WARM,
               0, -540, 1, -300, 20, 0, 450, 200, 1, 0, 110, 150, 250,
               1, 300, 550, 120 },
  /* Blues */ { 0, 1, 700, 700, 1000, 0, 3, 1, 750, 0, 1, 280,
               1, 200, 250, NAM_SLAP_TONE_WARM,
               0, -540, 1, -280, 30, 1, 450, 300, 1, 0, 110, 150, 220,
               1, 450, 500, 200 },
  /* Rock */ { 0, 0, 750, 700, 1000, 0, 0, 2, 900, 1, 0, 180,
              1, 200, 250, NAM_SLAP_TONE_WARM,
              1, -540, 1, -240, 40, 0, 450, 350, 1, 1, 300, 300, 200,
              1, 350, 450, 150 },
  /* Jazz */ { 0, 2, 700, 600, 1000, 0, 4, 2, 600, 1, 1, 350,
              1, 100, 120, NAM_SLAP_TONE_WARM,
              0, -540, 1, -300, 20, 0, 450, 200, 0, 1, 350, 250, 120,
              1, 650, 600, 250 },
  /* Funk */ { 0, 0, 800, 800, 1000, 0, 1, 0, 1000, 0, 0, 100,
              1, 200, 250, NAM_SLAP_TONE_WARM,
              1, -500, 1, -280, 50, 1, 650, 550, 1, 0, 110, 150, 220,
              1, 250, 550, 100 },
  /* Country */ { 0, 0, 750, 850, 1000, 0, 0, 0, 1000, 0, 0, 80,
                 1, 500, 450, NAM_SLAP_TONE_WOODY,
                 1, -480, 1, -300, 30, 0, 450, 200, 1, 1, 260, 220, 180,
                 1, 350, 600, 120 },
  /* Metal */ { 0, 0, 600, 850, 1000, 0, 0, 3, 700, 1, 0, 120,
               1, 200, 250, NAM_SLAP_TONE_WARM,
               1, -560, 1, -200, 80, 0, 450, 200, 0, 1, 350, 250, 100,
               1, 450, 650, 120 },
  /* Acoustic */ { 2, 1, 650, 750, 1000, 0, 5, 0, 900, 0, 2, 260,
                  1, 200, 250, NAM_SLAP_TONE_WARM,
                  0, -540, 1, -340, 20, 0, 450, 200, 1, 0, 350, 250, 180,
                  1, 700, 350, 350 },

  /* Instrument-first presets. Basses turn Delay and Echo off and get a fuller,
   * darker EQ; no preset touches the slots or the full 1.9 engine. */
  /* Jazz Double Bass */
  { .type = NAM_GUITAR_TYPE_UPRIGHT, .pick = 2, .damping = 780,
    .brightness = 520, .level = 1050, .style = NAM_BASS_STYLE_UPRIGHT,
    .pickup = NAM_PICKUP_NECK, .voice = NAM_PICKUP_VOICE_HUMBUCKER,
    .tone = 650, .humbucker = 0,
    .body_type = NAM_BODY_ACOUSTIC, .body_mix = 330,
    .slap_on = 1, .slap_probability = 100, .slap_level = 150,
    .slap_tone = NAM_SLAP_TONE_WARM,
    .gate_on = 0, .gate_threshold = -540,
    .comp_on = 1, .comp_threshold = -320, .comp_ratio = 18,
    .wah_on = 0, .wah_sensitivity = 350, .wah_depth = 180,
    .delay_on = 0, .delay_preset = 1,
    .echo_on = 0, .echo_mode = 1, .echo_time = 350,
    .echo_feedback = 250, .echo_mix = 120,
    .reverb_on = 1, .reverb_room = 620, .reverb_damp = 650, .reverb_mix = 180,
    .eq_bass = NAM_BASS_EQ_BASS, .eq_mid = NAM_BASS_EQ_MID,
    .eq_treble = NAM_BASS_EQ_TREBLE, .eq_on = 1 },
  /* Rockabilly Double Bass */
  { .type = NAM_GUITAR_TYPE_UPRIGHT, .pick = 1, .damping = 720,
    .brightness = 620, .level = 1100, .style = NAM_BASS_STYLE_SLAP,
    .pickup = NAM_PICKUP_MIDDLE_NECK, .voice = NAM_PICKUP_VOICE_HUMBUCKER,
    .tone = 720, .humbucker = 0,
    .body_type = NAM_BODY_ACOUSTIC, .body_mix = 400,
    .slap_on = 1, .slap_probability = 520, .slap_level = 520,
    .slap_tone = NAM_SLAP_TONE_WOODY,
    .gate_on = 1, .gate_threshold = -520,
    .comp_on = 1, .comp_threshold = -260, .comp_ratio = 24,
    .wah_on = 0, .wah_sensitivity = 450, .wah_depth = 280,
    .delay_on = 0, .delay_preset = 1,
    .echo_on = 0, .echo_mode = 0, .echo_time = 180,
    .echo_feedback = 300, .echo_mix = 180,
    .reverb_on = 1, .reverb_room = 420, .reverb_damp = 520, .reverb_mix = 130,
    .eq_bass = NAM_BASS_EQ_BASS, .eq_mid = NAM_BASS_EQ_MID,
    .eq_treble = NAM_BASS_EQ_TREBLE, .eq_on = 1 },
  /* Memphis Electric Bass */
  { .type = NAM_GUITAR_TYPE_BASS, .pick = 2, .damping = 660,
    .brightness = 560, .level = 1050, .style = NAM_BASS_STYLE_FINGERS,
    .pickup = NAM_PICKUP_NECK, .voice = NAM_PICKUP_VOICE_HUMBUCKER,
    .tone = 700, .humbucker = 0,
    .body_type = NAM_BODY_ELECTRIC, .body_mix = 180,
    .slap_on = 0, .slap_probability = 0, .slap_level = 200,
    .slap_tone = NAM_SLAP_TONE_WARM,
    .gate_on = 0, .gate_threshold = -540,
    .comp_on = 1, .comp_threshold = -300, .comp_ratio = 20,
    .wah_on = 0, .wah_sensitivity = 400, .wah_depth = 220,
    .delay_on = 0, .delay_preset = 1,
    .echo_on = 0, .echo_mode = 1, .echo_time = 300,
    .echo_feedback = 250, .echo_mix = 150,
    .reverb_on = 0, .reverb_room = 400, .reverb_damp = 500, .reverb_mix = 80,
    .eq_bass = NAM_BASS_EQ_BASS, .eq_mid = NAM_BASS_EQ_MID,
    .eq_treble = NAM_BASS_EQ_TREBLE, .eq_on = 1 },
  /* Motown Electric Bass */
  { .type = NAM_GUITAR_TYPE_BASS, .pick = 1, .damping = 640,
    .brightness = 600, .level = 1100, .style = NAM_BASS_STYLE_THUMB,
    .pickup = NAM_PICKUP_MIDDLE_NECK, .voice = NAM_PICKUP_VOICE_HUMBUCKER,
    .tone = 760, .humbucker = 0,
    .body_type = NAM_BODY_ELECTRIC, .body_mix = 160,
    .slap_on = 0, .slap_probability = 0, .slap_level = 200,
    .slap_tone = NAM_SLAP_TONE_WARM,
    .gate_on = 1, .gate_threshold = -530,
    .comp_on = 1, .comp_threshold = -280, .comp_ratio = 30,
    .wah_on = 0, .wah_sensitivity = 420, .wah_depth = 240,
    .delay_on = 0, .delay_preset = 1,
    .echo_on = 0, .echo_mode = 1, .echo_time = 260,
    .echo_feedback = 250, .echo_mix = 120,
    .reverb_on = 0, .reverb_room = 350, .reverb_damp = 520, .reverb_mix = 60,
    .eq_bass = NAM_BASS_EQ_BASS, .eq_mid = NAM_BASS_EQ_MID,
    .eq_treble = NAM_BASS_EQ_TREBLE, .eq_on = 1 },
  /* Rock Bass */
  { .type = NAM_GUITAR_TYPE_BASS, .pick = 1, .damping = 720,
    .brightness = 700, .level = 1100, .style = NAM_BASS_STYLE_FINGERS,
    .pickup = NAM_PICKUP_BRIDGE_MIDDLE, .voice = NAM_PICKUP_VOICE_HOT,
    .tone = 850, .humbucker = 1,
    .body_type = NAM_BODY_ELECTRIC, .body_mix = 200,
    .slap_on = 0, .slap_probability = 0, .slap_level = 250,
    .slap_tone = NAM_SLAP_TONE_WARM,
    .gate_on = 1, .gate_threshold = -500,
    .comp_on = 1, .comp_threshold = -240, .comp_ratio = 30,
    .wah_on = 0, .wah_sensitivity = 500, .wah_depth = 320,
    .delay_on = 0, .delay_preset = 1,
    .echo_on = 0, .echo_mode = 1, .echo_time = 220,
    .echo_feedback = 250, .echo_mix = 140,
    .reverb_on = 0, .reverb_room = 380, .reverb_damp = 550, .reverb_mix = 80,
    .eq_bass = NAM_BASS_EQ_BASS, .eq_mid = NAM_BASS_EQ_MID,
    .eq_treble = NAM_BASS_EQ_TREBLE, .eq_on = 1 },
  /* Funk Bass */
  { .type = NAM_GUITAR_TYPE_BASS, .pick = 1, .damping = 760,
    .brightness = 760, .level = 1050, .style = NAM_BASS_STYLE_THUMB,
    .pickup = NAM_PICKUP_BRIDGE_MIDDLE, .voice = NAM_PICKUP_VOICE_P90,
    .tone = 820, .humbucker = 0,
    .body_type = NAM_BODY_ELECTRIC, .body_mix = 150,
    .slap_on = 1, .slap_probability = 300, .slap_level = 620,
    .slap_tone = NAM_SLAP_TONE_TIGHT,
    .gate_on = 1, .gate_threshold = -500,
    .comp_on = 1, .comp_threshold = -260, .comp_ratio = 35,
    .wah_on = 1, .wah_sensitivity = 600, .wah_depth = 500,
    .delay_on = 0, .delay_preset = 1,
    .echo_on = 0, .echo_mode = 0, .echo_time = 110,
    .echo_feedback = 150, .echo_mix = 200,
    .reverb_on = 0, .reverb_room = 300, .reverb_damp = 550, .reverb_mix = 60,
    .eq_bass = NAM_BASS_EQ_BASS, .eq_mid = NAM_BASS_EQ_MID,
    .eq_treble = NAM_BASS_EQ_TREBLE, .eq_on = 1 },
  /* Acoustic Guitar */
  { .type = NAM_GUITAR_TYPE_GUITAR, .pick = 1, .damping = 650,
    .brightness = 820, .level = 1050, .style = NAM_BASS_STYLE_THUMB,
    .pickup = NAM_PICKUP_MIDDLE_NECK, .voice = NAM_PICKUP_VOICE_SINGLE,
    .tone = 900, .humbucker = 0,
    .body_type = NAM_BODY_ACOUSTIC, .body_mix = 420,
    .slap_on = 0, .slap_probability = 0, .slap_level = 150,
    .slap_tone = NAM_SLAP_TONE_WARM,
    .gate_on = 0, .gate_threshold = -540,
    .comp_on = 1, .comp_threshold = -340, .comp_ratio = 15,
    .wah_on = 0, .wah_sensitivity = 450, .wah_depth = 350,
    .delay_on = 0, .delay_preset = 1,
    .echo_on = 0, .echo_mode = 1, .echo_time = 350,
    .echo_feedback = 250, .echo_mix = 180,
    .reverb_on = 1, .reverb_room = 720, .reverb_damp = 620, .reverb_mix = 300,
    .eq_bass = 20, .eq_mid = 10, .eq_treble = 10, .eq_on = 1 },
  /* Electric Guitar */
  { .type = NAM_GUITAR_TYPE_GUITAR, .pick = 0, .damping = 700,
    .brightness = 780, .level = 1100, .style = NAM_BASS_STYLE_THUMB,
    .pickup = NAM_PICKUP_BRIDGE_MIDDLE, .voice = NAM_PICKUP_VOICE_HOT,
    .tone = 880, .humbucker = 0,
    .body_type = NAM_BODY_ELECTRIC, .body_mix = 180,
    .slap_on = 0, .slap_probability = 0, .slap_level = 150,
    .slap_tone = NAM_SLAP_TONE_WARM,
    .gate_on = 1, .gate_threshold = -540,
    .comp_on = 1, .comp_threshold = -250, .comp_ratio = 25,
    .wah_on = 0, .wah_sensitivity = 450, .wah_depth = 350,
    .delay_on = 1, .delay_preset = 1,
    .echo_on = 0, .echo_mode = 1, .echo_time = 300,
    .echo_feedback = 250, .echo_mix = 180,
    .reverb_on = 1, .reverb_room = 450, .reverb_damp = 550, .reverb_mix = 120,
    .eq_bass = 10, .eq_mid = 10, .eq_treble = 0, .eq_on = 1 },
  /* Jazz Solo Octave: neck humbucker, short room and a clean upper octave for
   * the Wes Montgomery-style doubled lead line. */
  { .type = NAM_GUITAR_TYPE_GUITAR, .pick = 2, .damping = 620,
    .brightness = 650, .level = 1050, .style = NAM_BASS_STYLE_THUMB,
    .pickup = NAM_PICKUP_NECK, .voice = NAM_PICKUP_VOICE_HUMBUCKER,
    .tone = 650, .humbucker = 0,
    .body_type = NAM_BODY_SEMI_HOLLOW, .body_mix = 300,
    .slap_on = 0, .slap_probability = 0, .slap_level = 150,
    .slap_tone = NAM_SLAP_TONE_WARM,
    .gate_on = 0, .gate_threshold = -540,
    .comp_on = 1, .comp_threshold = -300, .comp_ratio = 20,
    .wah_on = 0, .wah_sensitivity = 450, .wah_depth = 350,
    .delay_on = 0, .delay_preset = 1,
    .echo_on = 0, .echo_mode = 1, .echo_time = 300,
    .echo_feedback = 250, .echo_mix = 120,
    .reverb_on = 1, .reverb_room = 500, .reverb_damp = 600, .reverb_mix = 140,
    .eq_bass = 20, .eq_mid = 10, .eq_treble = -10, .eq_on = 1,
    .octave_on = 1, .octave_sub = 150, .octave_up = 700, .octave_mix = 600 },
  /* Double Bass Octave: upright body and sub-octave weight for walking lines. */
  { .type = NAM_GUITAR_TYPE_UPRIGHT, .pick = 2, .damping = 780,
    .brightness = 520, .level = 1050, .style = NAM_BASS_STYLE_UPRIGHT,
    .pickup = NAM_PICKUP_NECK, .voice = NAM_PICKUP_VOICE_HUMBUCKER,
    .tone = 650, .humbucker = 0,
    .body_type = NAM_BODY_ACOUSTIC, .body_mix = 330,
    .slap_on = 1, .slap_probability = 100, .slap_level = 150,
    .slap_tone = NAM_SLAP_TONE_WARM,
    .gate_on = 0, .gate_threshold = -540,
    .comp_on = 1, .comp_threshold = -320, .comp_ratio = 18,
    .wah_on = 0, .wah_sensitivity = 350, .wah_depth = 180,
    .delay_on = 0, .delay_preset = 1,
    .echo_on = 0, .echo_mode = 1, .echo_time = 350,
    .echo_feedback = 250, .echo_mix = 120,
    .reverb_on = 1, .reverb_room = 620, .reverb_damp = 650, .reverb_mix = 180,
    .eq_bass = NAM_BASS_EQ_BASS, .eq_mid = NAM_BASS_EQ_MID,
    .eq_treble = NAM_BASS_EQ_TREBLE, .eq_on = 1,
    .octave_on = 1, .octave_sub = 700, .octave_up = 0, .octave_mix = 650 }
};

static void apply_style_preset(int preset)
{
  const nam_style_patch *s;
  if (preset <= NAM_STYLE_CUSTOM || preset >= NAM_STYLE_COUNT) return;
  s = &STYLE_PATCH[preset];
  set_guitar_param(P_STRING_TYPE, s->type);
  set_guitar_param(P_PICK_POSITION, s->pick);
  set_guitar_param(P_DAMPING, s->damping);
  set_guitar_param(P_BRIGHTNESS, s->brightness);
  set_guitar_param(P_OUTPUT_LEVEL, s->level);
  set_guitar_param(P_BASS_STYLE, s->style);
  set_pickup_param(P_PICKUP_MODE, s->pickup);
  set_pickup_voice(s->voice);
  set_pickup_param(P_PICKUP_TONE, s->tone);
  set_pickup_param(P_PICKUP_HUMBUCKER, s->humbucker);
  set_slap_param(P_SLAP_ON, s->slap_on);
  set_slap_param(P_SLAP_PROBABILITY, s->slap_probability);
  set_slap_param(P_SLAP_LEVEL, s->slap_level);
  set_slap_param(P_SLAP_TONE, s->slap_tone);
  set_fx_param(P_BODY_ON, 1);
  set_fx_param(P_BODY_TYPE, s->body_type);
  set_fx_param(P_BODY_MIX, s->body_mix);
  set_fx_param(P_GATE_ON, s->gate_on);
  set_fx_param(P_GATE_THRESHOLD, s->gate_threshold);
  set_fx_param(P_COMP_ON, s->comp_on);
  set_fx_param(P_COMP_THRESHOLD, s->comp_threshold);
  set_fx_param(P_COMP_RATIO, s->comp_ratio);
  set_fx_param(P_WAH_ON, s->wah_on);
  set_fx_param(P_WAH_SENSITIVITY, s->wah_sensitivity);
  set_fx_param(P_WAH_DEPTH, s->wah_depth);
  set_fx_control(P_DELAY_PRESET, s->delay_preset);
  set_fx_param(P_DELAY_ON, s->delay_on);
  set_fx_param(P_ECHO_ON, s->echo_on);
  set_fx_param(P_ECHO_MODE, s->echo_mode);
  set_fx_param(P_ECHO_TIME, s->echo_time);
  set_fx_param(P_ECHO_FEEDBACK, s->echo_feedback);
  set_fx_param(P_ECHO_MIX, s->echo_mix);
  set_fx_param(P_REVERB_ON, s->reverb_on);
  set_fx_param(P_REVERB_ROOM, s->reverb_room);
  set_fx_param(P_REVERB_DAMP, s->reverb_damp);
  set_fx_param(P_REVERB_MIX, s->reverb_mix);
  /* Presets that do not use the octaver only switch it off; they leave the SUB /
   * UP / MIX values alone so a later footswitch keeps the user's tuning. The two
   * octave presets write all four controls. */
  set_fx_param(P_OCTAVE_ON, s->octave_on);
  if (s->octave_on) {
    set_fx_param(P_OCTAVE_SUB, s->octave_sub);
    set_fx_param(P_OCTAVE_UP, s->octave_up);
    set_fx_param(P_OCTAVE_MIX, s->octave_mix);
  }
  /* Only instrument-first presets set a character EQ; legacy styles 0-8 and
   * Custom leave it exactly as it was. */
  if (preset >= NAM_STYLE_JAZZ_DOUBLE_BASS) {
    set_eq_param(P_EQ_BASS, s->eq_bass);
    set_eq_param(P_EQ_MID, s->eq_mid);
    set_eq_param(P_EQ_TREBLE, s->eq_treble);
    set_eq_param(P_EQ_ON, s->eq_on);
  }
  nam_guitar_reset();
  nam_fx_reset_request();
}

static void select_style_preset(int preset)
{
  if (preset < 0) preset = 0;
  if (preset >= NAM_STYLE_COUNT) preset = NAM_STYLE_COUNT - 1;
  aset(&g_style, preset);
  vibe_param_set(P_STYLE, (float)preset);
  apply_style_preset(preset);
  scpy(status, "style: ", sizeof status);
  scat(status, STYLE_NAMES[preset], sizeof status);
  ed_queue_status();
}

/* The start page mirrors Little Piano: DATA steps through the factory presets
 * and wraps around, while ENTER opens the tone page. */
static void step_style_preset(int d)
{
  int preset = aget(&g_style) + d;
  preset %= NAM_STYLE_COUNT;
  if (preset < 0) preset += NAM_STYLE_COUNT;
  select_style_preset(preset);
}

static int fx_on_index(int k)
{
  if (k < 0 || k >= FX_EFFECTS) return -1;
  return fx_index(FX_ON_PARAM[k]);
}

static void toggle_fx(int k)
{
  int n = fx_on_index(k);
  if (n < 0) return;
  set_fx_param(FX_ON_PARAM[k], aget(&g_fx[n]) ? 0 : 1);
  status_num("FX ", k + 1, aget(&g_fx[n]) ? " on" : " off");
}

static void panic_fx(void)
{
  int k;
  for (k = 0; k < FX_EFFECTS; k++) set_fx_param(FX_ON_PARAM[k], 0);
  nam_fx_reset_request();
  aset(&g_master, 1);
  scpy(status, "PANIC: all FX off, instrument > EQ > NAM/IR", sizeof status);
  ed_queue_status();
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
  } else if (id == P_INPUT) {
    int v = value < 0.5f ? INPUT_AUTO : (value < 1.5f ? INPUT_EXTERNAL : INPUT_KEYS);
    aset(&g_input, v);
    if (v != INPUT_KEYS) vibe_request(VIBE_REQ_AUDIO_INPUT);  /* the host may drop it when not in use */
    scpy(status, v == INPUT_AUTO ? "input: AUTO" : (v == INPUT_EXTERNAL ? "input: EXTERNAL" : "input: KEYS"), sizeof status);
    ed_queue_status();
  } else if (id == P_STYLE) {
    select_style_preset((int)(value + 0.5f));
  } else if (id == P_PICKUP_VOICE) {
    set_pickup_voice((int)(value + 0.5f));
  } else if (guitar_index(id) >= 0) {
    if (id == P_STRING_TYPE) set_instrument_type(guitar_scaled(id, value));
    else set_guitar_param(id, guitar_scaled(id, value));
  } else if (pickup_index(id) >= 0) {
    set_pickup_param(id, pickup_scaled(id, value));
  } else if (slap_index(id) >= 0) {
    set_slap_param(id, slap_scaled(id, value));
  } else if (eq_index(id) >= 0) {
    set_eq_param(id, param_scaled(id, value));
  } else if (fx_index(id) >= 0) {
    set_fx_control(id, fx_scaled(id, value));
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
  set_level(slot, 1000);
  ui_levels[slot] = 1.0f;
  vibe_param_set(P_SLOT_BYPASS + slot, 1.0f);
  load_state = L_CLEAR;
  status_num("clearing slot ", slot + 1, "");
  ed_queue_status();
  work();
}

/* Opening a new package must not leave files from the old one in slots the new
 * package does not fill. The clears run one bank at a time from work() so audio
 * can finish with the bank it is reading before each swap. */
static void start_clear_all(void)
{
  if (load_state != L_IDLE || up_state != UP_IDLE) {
    scpy(status, "loader or upload busy", sizeof status);
    ed_queue_status();
    return;
  }
  autoload_pending = 0;
  cfg_active = 0;
  clear_all_next = 0;
  scpy(status, "clearing all slots", sizeof status);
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
      /* A saved style is applied first, then explicit config values win. The
       * instrument is resolved before EQ so a Bass / Upright choice supplies
       * its character EQ when no tone object is saved. This matches the Editor. */
      select_style_preset(cfg.style);
      apply_guitar_cfg(&cfg);
      for (i = 0; i < 3; i++) {
        int bit = NAM_CFG_EQ_BASS << i;
        if (cfg.has_eq & bit)
          set_eq_param(P_EQ_BASS + i, param_scaled(P_EQ_BASS + i, cfg.eq[i]));
        else if (cfg.style < NAM_STYLE_JAZZ_DOUBLE_BASS) {
          int type = aget(&g_guitar[P_STRING_TYPE - P_GUITAR_FIRST]);
          int v = NAM_IS_BASS_TYPE(type) ?
                  (i == 0 ? NAM_BASS_EQ_BASS :
                   i == 1 ? NAM_BASS_EQ_MID : NAM_BASS_EQ_TREBLE) : 0;
          set_eq_param(P_EQ_BASS + i, v);
        }
      }
      if (cfg.has_eq & NAM_CFG_EQ_ON) set_eq_param(P_EQ_ON, cfg.eq_on ? 1 : 0);
      else if (cfg.style < NAM_STYLE_JAZZ_DOUBLE_BASS) set_eq_param(P_EQ_ON, 1);
      nam_eq_reset();
      apply_pickup_cfg(&cfg);
      apply_slap_cfg(&cfg);
      nam_guitar_reset();
      apply_fx_cfg(&cfg);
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
  scpy(g_names[load_slot], b->d.name, sizeof g_names[0]);
  if (!g_names[load_slot][0]) scpy(g_names[load_slot], load_name, sizeof g_names[0]);
  scpy(slot_src_path[load_slot], load_path, sizeof slot_src_path[0]);
  aset(&g_state[load_slot], ST_MAKE(load_bank, 1));
  dsp_update_limit();   /* the freshly loaded slot is now ON and has a cost */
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
  pos = sbuf_cat(out, max, pos, "{\n  \"format\": \"nam-machine\",\n  \"version\": 1,\n  \"name\": ");
  pos = sbuf_json(out, max, pos, cfg.name[0] ? cfg.name : "NAM MACHINE");
  pos = sbuf_cat(out, max, pos, ",\n  \"style\": ");
  pos = sbuf_cat(out, max, pos, vg_itoa(aget(&g_style), t));
  pos = sbuf_cat(out, max, pos, ",\n  \"chain\": ");
  pos = sbuf_cat(out, max, pos, vg_itoa(aget(&g_chain), t));
  pos = sbuf_cat(out, max, pos, ",\n  \"tone\": { \"on\": ");
  pos = sbuf_cat(out, max, pos, aget(&g_eq[P_EQ_ON - P_EQ_FIRST]) ? "true" : "false");
  pos = sbuf_cat(out, max, pos, ", \"bass\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_eq[P_EQ_BASS - P_EQ_FIRST]) * 0.1f, 2, t));
  pos = sbuf_cat(out, max, pos, ", \"mid\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_eq[P_EQ_MID - P_EQ_FIRST]) * 0.1f, 2, t));
  pos = sbuf_cat(out, max, pos, ", \"treble\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_eq[P_EQ_TREBLE - P_EQ_FIRST]) * 0.1f, 2, t));
  pos = sbuf_cat(out, max, pos, " },\n  \"fx\": { ");
  for (i = 0; i < NAM_RIG_COUNT; i++) {
    int v = aget(&g_fx[i]), is_on = 0, p;
    for (p = 0; p < FX_EFFECTS; p++) if (fx_on_index(p) == i) is_on = 1;
    pos = sbuf_cat(out, max, pos, "\"");
    pos = sbuf_cat(out, max, pos, FX_KEYS[i]);
    pos = sbuf_cat(out, max, pos, "\": ");
    if (FX_SCALE[i] == 1 && is_on)
      pos = sbuf_cat(out, max, pos, v ? "true" : "false");
    else if (FX_SCALE[i] == 10)
      pos = sbuf_cat(out, max, pos, vg_ftoa((float)v * 0.1f, 1, t));
    else if (FX_SCALE[i] == 1000)
      pos = sbuf_cat(out, max, pos, vg_ftoa((float)v * 0.001f, 3, t));
    else
      pos = sbuf_cat(out, max, pos, vg_itoa(v, t));
    if (i + 1 < NAM_RIG_COUNT) pos = sbuf_cat(out, max, pos, ", ");
  }
  pos = sbuf_cat(out, max, pos, " },\n  \"guitar\": { \"type\": ");
  pos = sbuf_cat(out, max, pos, vg_itoa(aget(&g_guitar[P_STRING_TYPE - P_GUITAR_FIRST]), t));
  pos = sbuf_cat(out, max, pos, ", \"pick\": ");
  pos = sbuf_cat(out, max, pos, vg_itoa(aget(&g_guitar[P_PICK_POSITION - P_GUITAR_FIRST]), t));
  pos = sbuf_cat(out, max, pos, ", \"damping\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_guitar[P_DAMPING - P_GUITAR_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, ", \"brightness\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_guitar[P_BRIGHTNESS - P_GUITAR_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, ", \"level\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_guitar[P_OUTPUT_LEVEL - P_GUITAR_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, ", \"style\": ");
  pos = sbuf_cat(out, max, pos, vg_itoa(aget(&g_guitar[P_BASS_STYLE - P_GUITAR_FIRST]), t));
  pos = sbuf_cat(out, max, pos, ", \"pickup\": ");
  pos = sbuf_cat(out, max, pos, vg_itoa(aget(&g_pickup[P_PICKUP_MODE - P_PICKUP_FIRST]), t));
  pos = sbuf_cat(out, max, pos, ", \"pickup_tone\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_pickup[P_PICKUP_TONE - P_PICKUP_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, ", \"humbucker\": ");
  pos = sbuf_cat(out, max, pos, aget(&g_pickup[P_PICKUP_HUMBUCKER - P_PICKUP_FIRST]) ? "true" : "false");
  pos = sbuf_cat(out, max, pos, ", \"voice\": ");
  pos = sbuf_cat(out, max, pos, vg_itoa(aget(&g_pickup_voice), t));
  pos = sbuf_cat(out, max, pos, ", \"body_on\": ");
  pos = sbuf_cat(out, max, pos, aget(&g_fx[NAM_RIG_BODY_ON]) ? "true" : "false");
  pos = sbuf_cat(out, max, pos, ", \"body_type\": ");
  pos = sbuf_cat(out, max, pos, vg_itoa(aget(&g_fx[NAM_RIG_BODY_TYPE]), t));
  pos = sbuf_cat(out, max, pos, ", \"body_mix\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_fx[NAM_RIG_BODY_MIX]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, " },\n  \"slap\": { \"on\": ");
  pos = sbuf_cat(out, max, pos, aget(&g_slap[P_SLAP_ON - P_SLAP_FIRST]) ? "true" : "false");
  pos = sbuf_cat(out, max, pos, ", \"probability\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_slap[P_SLAP_PROBABILITY - P_SLAP_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, ", \"level\": ");
  pos = sbuf_cat(out, max, pos, vg_ftoa((float)aget(&g_slap[P_SLAP_LEVEL - P_SLAP_FIRST]) * 0.001f, 3, t));
  pos = sbuf_cat(out, max, pos, ", \"tone\": ");
  pos = sbuf_json(out, max, pos, SLAP_TONES[aget(&g_slap[P_SLAP_TONE - P_SLAP_FIRST])]);
  pos = sbuf_cat(out, max, pos, " },\n  \"slots\": [\n");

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
  if (!in) in = "nam-machine";
  while (in[i] && j < max - 6) {
    char c = in[i++];
    if (c == '/' || c == '\\' || c == ':' || c == '"' || c == '\'' || c < 0x20) c = '_';
    out[j++] = c;
  }
  out[j] = 0;
  if (!out[0]) scpy(out, "nam-machine", max);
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
  sanitize_save_name(wish && wish[0] ? wish : "nam-machine.json", name, sizeof name);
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

  /* A package reset owns the loader until every slot has been emptied. Let an
   * in-progress clear reach the L_CLEAR branch below so it can finish. */
  if (clear_all_next < NAM_SLOTS) {
    if (load_state == L_IDLE && up_state == UP_IDLE) {
      int slot = clear_all_next++;
      start_clear(slot);
      return;
    }
    if (load_state != L_CLEAR) return;
  }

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
      if (clear_all_next >= NAM_SLOTS) scpy(status, "all slots cleared", sizeof status);
      else status_num("slot ", load_slot + 1, " cleared");
      log2("nam clear ok: slot ", vg_itoa(load_slot + 1, listbuf));
      ed_queue_status();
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
  if (m == UI_PRESETS) {
    static const char *const L[6] = { "TONE", "PREV", "SOURCE", "NEXT", "FX", "MEDIA" };
    for (i = 0; i < 6; i++) vibe_label(VB_F1 + i, L[i]);
  } else if (m == UI_TONE) {
    static const char *const L[6] = { "BASS", "MID", "TREBLE", "EQ ON", "SOURCE", "MEDIA" };
    for (i = 0; i < 6; i++) vibe_label(VB_F1 + i, L[i]);
  } else if (m == UI_SOURCE) {
    static const char *const L[6] = { "TYPE", "PICK", "DAMP", "BRIGHT", "LEVEL", "SLOTS" };
    for (i = 0; i < 6; i++) vibe_label(VB_F1 + i, L[i]);
  } else if (m == UI_CHAIN) {
    char t[8];
    for (i = 0; i < NAM_SLOTS; i++) {
      char label[10];
      scpy(label, "SLOT ", sizeof label);
      scat(label, vg_itoa(i + 1, t), sizeof label);
      vibe_label(VB_F1 + i, label);
    }
    vibe_label(VB_F1 + 4, "TONE");
    vibe_label(VB_F1 + 5, "FX");
  } else if (m == UI_FX) {
    static const char *const L[6] = { "GATE", "COMP", "WAH", "DELAY", "REV", "ECHO" };
    for (i = 0; i < 6; i++) vibe_label(VB_F1 + i, L[i]);
  } else {
    for (i = 0; i < 6; i++) vibe_label(VB_F1 + i, " ");
  }
  if (m == UI_PRESETS) {
    vibe_label(VB_K1, "TONE");
    vibe_label(VB_K2, "SOURCE");
    vibe_label(VB_K3, "VALUE-");
    vibe_label(VB_K4, "VALUE+");
    vibe_label(VB_K5, "MEDIA");
    vibe_label(VB_K6, "ALL ON");
  } else {
    vibe_label(VB_K1, m == UI_FX ? "BODY/LES" : (m == UI_CHAIN ? "CLEAR" : "RESET"));
    vibe_label(VB_K2, m == UI_FX ? "PRESET" : "MODE");
    vibe_label(VB_K3, "VALUE-");
    vibe_label(VB_K4, "VALUE+");
    vibe_label(VB_K5, "MEDIA");
    vibe_label(VB_K6, m == UI_FX ? "PANIC" : "ALL ON");
  }
}

static void cycle_page(void)
{
  int next = ui_mode == UI_PRESETS ? UI_TONE :
             ui_mode == UI_TONE ? UI_SOURCE :
             ui_mode == UI_SOURCE ? UI_CHAIN :
             ui_mode == UI_CHAIN ? UI_FX :
             ui_mode == UI_FX ? UI_BROWSER : UI_PRESETS;
  set_ui_mode(next);
  if (next == UI_BROWSER) open_browser();
  else {
    scpy(status, next == UI_PRESETS ? "preset list" :
                 next == UI_TONE ? "tone page" :
                 next == UI_SOURCE ? "string source" :
                 next == UI_CHAIN ? "chain view" : "FX pedalboard", sizeof status);
    if (next == UI_CHAIN) src_want = 1;
  }
}

static void set_band(int b, float db)
{
  if (b < 0 || b > 2) return;
  set_eq_param(P_EQ_BASS + b, param_scaled(P_EQ_BASS + b, db));
  ui_eq_f[b] = (float)aget(&g_eq[b]) / 10.0f;
}

static void set_source_value(int k, float v)
{
  if (k < 0 || k >= P_GUITAR_N) return;
  if (k == 0) set_instrument_type(guitar_scaled(P_STRING_TYPE, v));
  else set_guitar_param(P_GUITAR_FIRST + k, guitar_scaled(P_GUITAR_FIRST + k, v));
}

static void cycle_source(int k)
{
  int v;
  if (k < 0 || k >= P_GUITAR_N) return;
  v = aget(&g_guitar[k]) + 1;
  if (v > GUITAR_MAX[k]) v = 0;
  if (k == 0) set_instrument_type(v);
  else set_guitar_param(P_GUITAR_FIRST + k, v);
}

static void reset_source(void)
{
  for (int k = 0; k < P_GUITAR_N; k++)
    set_source_value(k, PARAMS[P_GUITAR_FIRST + k].def);
  scpy(status, "string settings reset", sizeof status);
}

static void reset_page(void)
{
  int i;
  if (ui_mode == UI_TONE) {
    for (i = 0; i < 3; i++) set_band(i, 0.0f);
    scpy(status, "EQ reset", sizeof status);
  } else if (ui_mode == UI_SOURCE) {
    reset_source();
  } else if (ui_mode == UI_FX) {
    for (i = 0; i < FX_PEDAL_COUNT[sel_fx]; i++) {
      int id = FX_PEDAL_PARAMS[sel_fx][i], k = fx_index(id);
      set_fx_control(id, fx_defaults[k]);
      ui_fx_f[k] = fx_value_float(id);
    }
    scpy(status, FX_PEDAL_NAME[sel_fx], sizeof status);
    scat(status, " reset", sizeof status);
  } else {
    reset_levels();
  }
}

static void toggle_eq_on(void)
{
  int k = P_EQ_ON - P_EQ_FIRST;
  int cur = aget(&g_eq[k]);
  set_eq_param(P_EQ_ON, cur ? 0 : 1);
  scpy(status, cur ? "EQ off" : "EQ on", sizeof status);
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
  if (id >= FX_FOCUS_PEDAL && id < FX_FOCUS_PEDAL + FX_PEDALS) {
    sel_fx = id - FX_FOCUS_PEDAL;
    sel_fx_ctl = 0;
    scpy(status, FX_PEDAL_NAME[sel_fx], sizeof status);
    scat(status, " selected", sizeof status);
    return;
  }
  if (id == FX_FOCUS_PANIC) { panic_fx(); return; }
  if (id >= FX_FOCUS_SWITCH && id < FX_FOCUS_SWITCH + FX_PEDALS) {
    toggle_fx(id - FX_FOCUS_SWITCH);
    return;
  }
  if (id >= FX_FOCUS_CTL && id < FX_FOCUS_CTL + FX_PEDALS * 4) {
    int p = (id - FX_FOCUS_CTL) / 4, c = (id - FX_FOCUS_CTL) % 4;
    if (c < FX_PEDAL_COUNT[p]) {
      int pid = FX_PEDAL_PARAMS[p][c], k = fx_index(pid);
      sel_fx = p;
      sel_fx_ctl = c;
      set_fx_control(pid, fx_scaled(pid, ui_fx_f[k]));
      ui_fx_f[k] = fx_value_float(pid);
      scpy(status, "FX changed", sizeof status);
    }
    return;
  }
  if (id >= 40 && id <= 42) {
    sel_band = id - 40;
    scpy(status, "EQ band selected", sizeof status);
    return;
  }
  if (id >= 50 && id < 56) {
    sel_source = id - 50;
    scpy(status, "source value selected", sizeof status);
    return;
  }
  if (id == 43) { toggle_eq_on(); return; }
  if (id == 44) { set_ui_mode(UI_SOURCE); return; }
  if (id == 45 || id == 56) { open_browser(); return; }
  if (id == 57) { set_ui_mode(UI_CHAIN); return; }
  if (id >= 0 && id < NAM_SLOTS) { sel_slot = id; status_num("slot ", id + 1, " selected"); return; }
  if (id == 8) { open_browser(); return; }
  if (id == 9) { start_clear(sel_slot); return; }
  if (id == 10) { toggle_bypass(sel_slot); return; }
}

static void handle_value(int id)
{
  if (id >= FX_FOCUS_CTL && id < FX_FOCUS_CTL + FX_PEDALS * 4) {
    int p = (id - FX_FOCUS_CTL) / 4, c = (id - FX_FOCUS_CTL) % 4;
    if (c < FX_PEDAL_COUNT[p]) {
      int pid = FX_PEDAL_PARAMS[p][c], k = fx_index(pid);
      sel_fx = p;
      sel_fx_ctl = c;
      set_fx_control(pid, fx_scaled(pid, ui_fx_f[k]));
      ui_fx_f[k] = fx_value_float(pid);
      scpy(status, "FX changed", sizeof status);
    }
    return;
  }
  if (id >= 40 && id < 43) {
    set_band(id - 40, ui_eq_f[id - 40]);
    scpy(status, "EQ changed", sizeof status);
  } else if (id >= 50 && id < 56) {
    set_source_value(id - 50, ui_guitar_f[id - 50]);
    scpy(status, "source changed", sizeof status);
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

  if (cmd == 0x26) {
    start_clear_all();
    return;
  }

  if (cmd == 0x27) {
    panic_fx();
    return;
  }

  if (cmd == 0x28) {
    int preset = n >= 2 ? (int)b[1] : aget(&g_fx[NAM_FX_DELAY_PRESET]) + 1;
    set_delay_preset(preset);
    ed_queue_status();
    return;
  }

  if (cmd == 0x29) {
    int preset = n >= 2 ? (int)b[1] : aget(&g_style) + 1;
    if (preset >= NAM_STYLE_COUNT) preset = NAM_STYLE_CUSTOM;
    select_style_preset(preset);
    return;
  }

  if (cmd == 0x24) {
    char wish[96];
    path_from_bytes(b + 1, n - 1, wish, sizeof wish);
    save_begin(wish[0] ? wish : "nam-machine.json", 1);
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
  if (ui_mode == UI_TONE) {
    set_band(sel_band, ui_eq_f[sel_band] + (float)d * 0.5f);
    status_num("band ", sel_band + 1, " changed");
    return;
  }
  if (ui_mode == UI_SOURCE) {
    float step = (sel_source < 2 || sel_source == 5) ? (float)d : (float)d * 0.05f;
    set_source_value(sel_source, ui_guitar_f[sel_source] + step);
    status_num("source ", sel_source + 1, " changed");
    return;
  }
  if (ui_mode == UI_FX) {
    int pid = FX_PEDAL_PARAMS[sel_fx][sel_fx_ctl], k;
    float step;
    if (pid < 0) return;
    k = fx_index(pid);
    step = FX_STEP[k];
    set_fx_control(pid, fx_scaled(pid, ui_fx_f[k] + (float)d * step));
    ui_fx_f[k] = fx_value_float(pid);
    scpy(status, "FX changed", sizeof status);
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
  } else if (ui_mode == UI_SOURCE) {
    sel_source += d;
    if (sel_source < 0) sel_source = P_GUITAR_N - 1;
    if (sel_source >= P_GUITAR_N) sel_source = 0;
    scpy(status, "source value selected", sizeof status);
  } else if (ui_mode == UI_FX) {
    sel_fx += d;
    if (sel_fx < 0) sel_fx = FX_PEDALS - 1;
    if (sel_fx >= FX_PEDALS) sel_fx = 0;
    sel_fx_ctl = 0;
    scpy(status, FX_PEDAL_NAME[sel_fx], sizeof status);
    scat(status, " selected", sizeof status);
  } else move_sel(d);
}

static void handle_button(const vibe_event *e)
{
  int id = e->id;
  if (id >= VB_F1 && id <= VB_F6) {
    int k = id - VB_F1;
    if (ui_mode == UI_PRESETS) {
      if (k == 0) set_ui_mode(UI_TONE);
      else if (k == 1) step_style_preset(-1);
      else if (k == 2) set_ui_mode(UI_SOURCE);
      else if (k == 3) step_style_preset(1);
      else if (k == 4) set_ui_mode(UI_FX);
      else open_browser();
      return;
    }
    if (ui_mode == UI_TONE) {
      if (k < 3) { sel_band = k; scpy(status, "EQ band selected", sizeof status); }
      else if (k == 3) toggle_eq_on();
      else if (k == 4) set_ui_mode(UI_SOURCE);
      else open_browser();
      return;
    }
    if (ui_mode == UI_SOURCE) {
      if (k < 6) { sel_source = k; scpy(status, "source value selected", sizeof status); }
      else set_ui_mode(UI_CHAIN);
      return;
    }
    if (ui_mode == UI_FX) {
      if (k < FX_PEDALS) {
        sel_fx = k;
        sel_fx_ctl = 0;
        scpy(status, FX_PEDAL_NAME[k], sizeof status);
        scat(status, " selected", sizeof status);
      }
      return;
    }
    if (ui_mode == UI_CHAIN) {
      if (k < NAM_SLOTS) {
        sel_slot = k;
        status_num("slot ", sel_slot + 1, " selected");
      } else if (k == 4) {
        set_ui_mode(UI_TONE);
      } else {
        set_ui_mode(UI_FX);
      }
    }
    return;
  }
  if (ui_mode == UI_PRESETS) {
    switch (id) {
      case VB_K1: set_ui_mode(UI_TONE); break;
      case VB_K2: set_ui_mode(UI_SOURCE); break;
      case VB_K3: case VB_LEFT: step_style_preset(-1); break;
      case VB_K4: case VB_RIGHT: step_style_preset(1); break;
      case VB_K5: open_browser(); break;
      case VB_K6: enable_all(); break;
      case VB_RETURN: if (help) help = 0; break;
      case VB_ENTER: case VB_DATA_PUSH: set_ui_mode(UI_TONE); break;
      case VB_MENU: cycle_page(); break;
      case VB_HOME: help = !help; break;
      case VB_REC: panic_fx(); break;
      case VB_STOP:
        aset(&g_master, 0);
        nam_fx_reset_request();
        scpy(status, "chain stopped", sizeof status);
        ed_queue_status();
        break;
      case VB_PLAY:
        aset(&g_master, 1);
        scpy(status, "chain playing", sizeof status);
        ed_queue_status();
        break;
      default: break;
    }
    return;
  }
  switch (id) {
    case VB_K1:
      if (ui_mode == UI_CHAIN) start_clear(sel_slot);
      else if (ui_mode == UI_FX) {
        sel_fx = sel_fx == 6 ? 7 : 6;
        sel_fx_ctl = 0;
        scpy(status, sel_fx == 7 ? "LESLIE selected" : "BODY selected", sizeof status);
      } else reset_page();
      break;
    case VB_K2:
      if (ui_mode == UI_TONE) toggle_eq_on();
      else if (ui_mode == UI_SOURCE) cycle_source(sel_source);
      else if (ui_mode == UI_FX) set_delay_preset(aget(&g_fx[NAM_FX_DELAY_PRESET]) + 1);
      else toggle_bypass(sel_slot);
      break;
    case VB_K3: nudge(-1); break;
    case VB_K4: nudge(1); break;
    case VB_K5: open_browser(); break;
    case VB_K6:
      if (ui_mode == UI_FX) panic_fx();
      else enable_all();
      break;
    case VB_RETURN:
      if (help) help = 0;
      else if (ui_mode == UI_BROWSER) up();
      else set_ui_mode(UI_PRESETS);
      break;
    case VB_HOME: help = !help; break;
    case VB_LEFT: move_selection(-1); break;
    case VB_MENU: cycle_page(); break;
    case VB_RIGHT: move_selection(1); break;
    case VB_REC:
      if (ui_mode == UI_CHAIN) reset_levels();
      else reset_page();
      break;
    case VB_STOP:
      aset(&g_master, 0);
      nam_fx_reset_request();
      scpy(status, "chain stopped", sizeof status);
      ed_queue_status();
      break;
    case VB_PLAY:
      aset(&g_master, 1);
      scpy(status, "chain playing", sizeof status);
      ed_queue_status();
      break;
    case VB_ENTER:
    case VB_DATA_PUSH:
      if (ui_mode == UI_TONE) toggle_eq_on();
      else if (ui_mode == UI_SOURCE) cycle_source(sel_source);
      else if (ui_mode == UI_FX) toggle_fx(sel_fx);
      else open_sel();
      break;
    default:
      status_num("button ", id + 1, "");
      break;
  }
}

/* ---- built-in source: keys/pads -> Karplus strings -> the NAM chain --------- */

static void queue_note(int note, int down, int vel)
{
  int w = sget(&src_q_w), r = sget(&src_q_r);
  int *slot;
  if (w - r >= SRC_QUEUE) return;
  if (note < 0) note = 0;
  if (note > 127) note = 127;
  if (vel < 0) vel = 0;
  if (vel > 1000) vel = 1000;
  slot = src_q[w % SRC_QUEUE];
  slot[0] = note;
  slot[1] = down ? 1 : 0;
  slot[2] = vel;
  VIBE_RELEASE();
  sset(&src_q_w, w + 1);
}

static void src_drain(void)
{
  int r = sget(&src_q_r), w = sget(&src_q_w);
  while (r != w) {
    int note, down, vel;
    VIBE_ACQUIRE();
    note = src_q[r % SRC_QUEUE][0];
    down = src_q[r % SRC_QUEUE][1];
    vel = src_q[r % SRC_QUEUE][2];
    if (down) nam_guitar_note_on(note, vel);
    else nam_guitar_note_off(note);
    r++;
    VIBE_RELEASE();
    sset(&src_q_r, r);
    w = sget(&src_q_w);
  }
}

void vibe_on_event(const vibe_event *e)
{
  if (!e) return;
  /* Expression pedal: CC4, CC11 and CC1 drive the PEDAL wah voicing. */
  if (e->type == VIBE_EV_MIDI) {
    if ((e->midi[0] & 0xF0) == 0xB0) {
      int cc = e->midi[1] & 127, pos = (int)e->midi[2] & 127;
      if (cc == 4 || cc == 11 || cc == 1) nam_fx_set_pedal(pos * 1000 / 127);
    }
    return;
  }
  if (e->type == VIBE_EV_PEDAL && e->id == VIBE_PEDAL_EXPR) {
    int pos = (int)(e->value * 1000.0f + 0.5f);
    nam_fx_set_pedal(pos);
    return;
  }
  if (e->type == VIBE_EV_NOTE || e->type == VIBE_EV_KEY || e->type == VIBE_EV_PAD) {
    float fv = e->value;
    int base = e->type == VIBE_EV_KEY ? 48 : (e->type == VIBE_EV_PAD ? 36 : 0);
    int note = base + e->id, down = e->down && fv > 0.0f;
    int vel;
    if (!(fv > 0.0f)) fv = 0.0f;
    if (fv > 1.0f) fv = 1.0f;
    vel = (int)(fv * 1000.0f + 0.5f);
    if (note >= 0 && note < 128) {
      if (down && !note_active[note]) {
        note_active[note] = 1;
        __atomic_fetch_add(&g_notes_held, 1, __ATOMIC_RELEASE);
      } else if (!down && note_active[note]) {
        note_active[note] = 0;
        __atomic_fetch_sub(&g_notes_held, 1, __ATOMIC_RELEASE);
      }
    }
    /* AUTO keeps the built-in source for as long as any note is held. */
    queue_note(note, down ? 1 : 0, vel);
    return;
  }
  vf_enable(ui_mode != UI_BROWSER && ui_mode != UI_PRESETS && !help);

  if (e->type == VIBE_EV_EDITOR_DATA) {
    handle_editor_data(vibe_editor_data(), (int)e->value);
    return;
  }

  if (e->type == VIBE_EV_EDITOR) {
    if (e->down && e->id == ED_PICK_FOLDER) {
      if (vibe_media_add(1) == 1) {
        open_browser();
        scpy(status, "choose the media folder you picked", sizeof status);
      } else {
        scpy(status, "folder picker not available", sizeof status);
      }
    } else if (e->down && e->id == ED_SOURCE) {
      int m = aget(&g_input);
      int v = m == INPUT_AUTO ? INPUT_EXTERNAL : (m == INPUT_EXTERNAL ? INPUT_KEYS : INPUT_AUTO);
      aset(&g_input, v);
      if (v != INPUT_KEYS) vibe_request(VIBE_REQ_AUDIO_INPUT);
      vibe_param_set(P_INPUT, (float)v);
      scpy(status, v == INPUT_AUTO ? "input: AUTO" : (v == INPUT_EXTERNAL ? "input: EXTERNAL" : "input: KEYS"), sizeof status);
      ed_queue_status();
    } else if (e->down && e->id == ED_PANIC) {
      panic_fx();
    } else if (e->down && e->id == ED_DELAY_PRESET) {
      set_delay_preset(aget(&g_fx[NAM_FX_DELAY_PRESET]) + 1);
      ed_queue_status();
    } else if (e->down && e->id == ED_STYLE_PRESET) {
      int preset = aget(&g_style) + 1;
      if (preset >= NAM_STYLE_COUNT) preset = NAM_STYLE_CUSTOM;
      select_style_preset(preset);
    }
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
    } else if (ui_mode == UI_PRESETS) {
      if (e->id == VE_A) cycle_page();
      else if (e->id == VE_DATA) step_style_preset(d);
    } else if (e->id == VE_A) {
      cycle_page();
    } else if (ui_mode == UI_SOURCE) {
      if (e->id == VE_1 || e->id == VE_DATA) {
        float step = (sel_source < 2 || sel_source == 5) ? (float)d : (float)d * 0.05f;
        set_source_value(sel_source, ui_guitar_f[sel_source] + step);
        scpy(status, "source changed", sizeof status);
      } else if (e->id == VE_2) cycle_source(0);
      else if (e->id == VE_3) cycle_source(1);
      else move_selection(d);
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
      if (e->id == VE_B) {
        toggle_fx(sel_fx);
      } else if (e->id >= VE_1 && e->id <= VE_4) {
        int c = e->id - VE_1;
        if (c < FX_PEDAL_COUNT[sel_fx]) {
          int pid = FX_PEDAL_PARAMS[sel_fx][c], k = fx_index(pid);
          if (pid < 0) return;
          sel_fx_ctl = c;
          set_fx_control(pid, fx_scaled(pid, ui_fx_f[k] + (float)d * FX_STEP[k]));
          ui_fx_f[k] = fx_value_float(pid);
          scpy(status, "FX changed", sizeof status);
        }
      } else if (e->id == VE_DATA) {
        int pid = FX_PEDAL_PARAMS[sel_fx][sel_fx_ctl], k;
        if (pid < 0) return;
        k = fx_index(pid);
        set_fx_control(pid, fx_scaled(pid, ui_fx_f[k] + (float)d * FX_STEP[k]));
        ui_fx_f[k] = fx_value_float(pid);
        scpy(status, "FX changed", sizeof status);
      } else move_selection(d);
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

static float fx_soft_knee(float x)
{
  if (x != x || x > 1.0e12f || x < -1.0e12f) return 0.0f;
  if (x > 0.8f) return 0.8f + 0.2f * vd_tanh((x - 0.8f) * 5.0f);
  if (x < -0.8f) return -0.8f + 0.2f * vd_tanh((x + 0.8f) * 5.0f);
  return x;
}

void vibe_on_audio(const float *in, float *out_l, float *out_r, int frames)
{
  int n = frames > VIBE_MAX_BLOCK ? VIBE_MAX_BLOCK : frames;
  int chain, master, s, i;
  if (n < 0) n = 0;
  chain = aget(&g_dsp_limit);
  master = aget(&g_master);
  if (chain < 0) chain = 0;
  if (chain > NAM_SLOTS) chain = NAM_SLOTS;

  src_drain();
  {
    static int note_hold; /* audio flow only */
    const float *a = vibe_input(0), *b = vibe_input(1);
    int inpeak = 0, mode, use_external;

    /* AUTO follows what the player is doing: notes/pads mean instrument,
     * audio on the sidechain means effect processing. Keys stay selected for
     * the whole time any note is held, then for a short release tail. Only the
     * control flow writes the held-note count; audio just watches it. */
    {
      int held = __atomic_load_n(&g_notes_held, __ATOMIC_ACQUIRE);
      if (held > 0) {
        int h = n > 0 ? (int)(0.75f * sr / (float)n + 0.5f) : 8;
        if (h < 8) h = 8;
        if (h > 2048) h = 2048;
        note_hold = h;
      } else if (note_hold > 0) note_hold--;
    }

    /* Read whichever host input is live; if both are live, average them. */
    for (i = 0; i < n; i++) {
      float v = 0.0f, m;
      int q;
      if (a) v += a[i];
      if (b) v += b[i];
      if (a && b) v *= 0.5f;
      else if (!a && !b && in) v = in[i];
      m = v >= 0.0f ? v : -v;
      q = (int)(m * 1000.0f + 0.5f);
      if (q > 1000) q = 1000;
      if (q > inpeak) inpeak = q;
    }
    {
      int old = aget(&g_in_peak), dec = old - old / 12;
      if (inpeak < dec) inpeak = dec;
      if (inpeak > 1000) inpeak = 1000;
      aset(&g_in_peak, inpeak);
    }

    mode = aget(&g_input);
    if (mode < 0 || mode > INPUT_KEYS) mode = INPUT_AUTO;
    if (mode == INPUT_EXTERNAL) use_external = 1;
    else if (mode == INPUT_KEYS) use_external = 0;
    else use_external = note_hold <= 0 && inpeak > 8;
    aset(&g_input_active, use_external);

    if (use_external) {
      for (i = 0; i < n; i++) {
        float v = 0.0f;
        if (a) v += a[i];
        if (b) v += b[i];
        if (a && b) v *= 0.5f;
        else if (!a && !b && in) v = in[i];
        out_l[i] = v;
        out_r[i] = v;
      }
    } else {
      nam_guitar_params gp;
      nam_guitar_copy(&gp);              /* one snapshot for the whole block */
      for (i = 0; i < n; i++) {
        float v = nam_guitar_next(&gp);
        out_l[i] = v;
        out_r[i] = v;
      }
    }
  }
  for (i = n; i < frames; i++) { out_l[i] = 0.0f; out_r[i] = 0.0f; }

  if (!master) return;

  /* Pedalboard: Gate -> Compressor -> Auto-Wah -> EQ -> four NAM/IR slots. */
  nam_fx_process_pre(out_l, n);
  {
    nam_eq_coeff ec;
    nam_eq_copy(&ec);
    if (ec.on) nam_eq_process(out_l, n, &ec);
  }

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

  /* Delay -> Echo -> Reverb, then the optional stereo Leslie cabinet. */
  nam_fx_process_post(out_l, n);
  nam_fx_process_leslie(out_l, out_r, n);

  /* A hot IR or stacked slots can exceed full scale. Keep each host channel
   * inside -1..1 with a soft knee; below 0.8 the signal is untouched. */
  for (i = 0; i < n; i++) {
    out_l[i] = fx_soft_knee(out_l[i]);
    out_r[i] = fx_soft_knee(out_r[i]);
  }
}

/* ---- drawing ---------------------------------------------------------------- */

#define FX_BAR_STEP 57
#define FX_BAR_W    52

static void draw_softbar(const char *const *labels, int n)
{
  int i, step = n > 7 ? FX_BAR_STEP : 64, w = n > 7 ? FX_BAR_W : 70;
  vg_rect(0, 288, 480, 32, C_PANEL);
  for (i = 0; i < n; i++) {
    int x = 8 + i * step;
    vg_round(x, 292, w, 24, 4, C_PANEL2);
    vg_text(labels[i], x + w / 2, 298, VG_BOLD, C_ACC, VG_CENTER);
  }
}

static void draw_tone(void)
{
  static const char *const BAND[3] = { "BASS", "MIDDLE", "TREBLE" };
  static const char *const BAR[6] = { "BASS", "MID", "TREBLE", "EQ ON", "SLOTS", "MEDIA" };
  static const char *const FREQS[] = { "50", "100", "200", "500", "1k", "2k", "5k", "10k" };
  static const float FHZ[8] = { 50, 100, 200, 500, 1000, 2000, 5000, 10000 };
  char t[24];
  float px = 20.0f, py, hz;
  int i, b, x, y;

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
    db = nam_eq_response(hz);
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

  /* EQ bypass state. F4 and the softbar cell toggle it. */
  {
    int on = aget(&g_eq[P_EQ_ON - P_EQ_FIRST]);
    vg_round(12, 260, 456, 22, 4, on ? C_PANEL2 : C_PANEL);
    vg_circle(24.0f, 271.0f, 3.0f, on ? C_GREEN : C_DIM);
    vg_text("EQ", 36, 265, VG_SMALL, on ? C_FG : C_MUTED, VG_LEFT);
    vg_text(on ? "ON" : "OFF", 464, 265, VG_SMALL, on ? C_GREEN : C_RED, VG_RIGHT);
  }

  draw_softbar(BAR, 6);
  vg_frame(8, 292, 70, 24, 1, C_PANEL2);
  vg_frame(72, 292, 70, 24, 1, C_PANEL2);
  vg_frame(136, 292, 70, 24, 1, C_PANEL2);
  vf_button(43, 200, 292, 70, 24);
  vf_button(44, 264, 292, 70, 24);
  vf_button(45, 328, 292, 70, 24);
  vf_end(C_ACC);
}

static void draw_source(void)
{
  static const char *const BAR[7] = { "TYPE", "PICK", "DAMP", "BRIGHT", "LEVEL", "STYLE", "SLOTS" };
  static const char *const NAME[6] = { "STRING TYPE", "PICK POSITION", "DAMPING", "BRIGHTNESS", "OUTPUT LEVEL", "BASS STYLE" };
  static const char *const *CHOICE[2] = { STRING_TYPES, PICK_POSITIONS };
  char t[24];
  int k, idx, x;
  float v, max;

  vf_begin();
  for (k = 0; k < 6; k++) {
    int y = 52 + k * 36;
    int choice_row = k < 2 || k == 5;
    v = ui_guitar_f[k];
    max = choice_row ? (float)GUITAR_MAX[k] : (k == 4 ? 2.0f : 1.0f);
    vg_round(12, y - 8, 456, 30, 5, k == sel_source ? C_PANEL2 : C_PANEL);
    vg_text(NAME[k], 22, y, VG_SMALL, k == sel_source ? C_ACC : C_FG, VG_LEFT);
    if (choice_row) {
      const char *const *names = k == 5 ? BASS_STYLES : CHOICE[k];
      idx = (int)(v + 0.5f);
      if (idx < 0) idx = 0;
      if (idx > GUITAR_MAX[k]) idx = GUITAR_MAX[k];
      vg_text(names[idx], 258, y, VG_BOLD, k == sel_source ? C_ACC : C_FG, VG_CENTER);
      for (x = 0; x <= GUITAR_MAX[k]; x++)
        vg_circle(408.0f + (float)x * 14.0f, (float)y + 2.0f, 3.0f,
                  x == idx ? C_ACC : C_DIM);
    } else {
      vg_round(220, y + 2, 180, 8, 3, 0x0A0E16);
      vg_rect(220, y + 2, (int)(180.0f * v / max), 8, k == sel_source ? C_ACC : C_BLUE);
      if (k == 4) {
        vg_ftoa(v, 2, t);
        scat(t, "x", sizeof t);
      } else {
        scpy(t, vg_itoa((int)(v * 100.0f + 0.5f), t), sizeof t);
        scat(t, "%", sizeof t);
      }
      vg_text(t, 458, y, VG_SMALL, C_MUTED, VG_RIGHT);
    }
    vf_value(50 + k, 220, y - 9, 180, 24, &ui_guitar_f[k], 0.0f, max,
             choice_row ? 1.0f : 0.001f);
  }
  draw_softbar(BAR, 7);
  for (k = 0; k < 6; k++) {
    int x = 8 + k * 64;
    vg_frame(x, 292, 70, 24, 1, k == sel_source ? C_ACC : C_PANEL2);
    vf_button(50 + k, x, 292, 70, 24);
  }
  vg_frame(392, 292, 70, 24, 1, C_PANEL2);
  vf_button(57, 392, 292, 70, 24);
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

static void draw_fx(void)
{
  static const char *const BAR[FX_PEDALS] = {
    "GATE", "COMP", "WAH", "DELAY", "REV", "ECHO", "BODY", "LES"
  };
  char t[24];
  int p, c, x, y, w, n, on, id, k;
  float v, norm;

  vf_begin();
  vg_text("BODY > GATE > COMP > WAH > EQ > NAM/IR > DELAY > ECHO > REVERB > LESLIE", 16, 39,
          VG_SMALL, C_MUTED, VG_LEFT);

  /* Four pedals per row. Every pedal is a coloured panel with its own
   * footswitch; DATA walks the four knobs of the selected one. */
  for (p = 0; p < FX_PEDALS; p++) {
    x = 12 + (p % 4) * 116;
    y = p < 4 ? 50 : 132;
    w = 108;
    n = fx_on_index(p);
    on = n >= 0 && aget(&g_fx[n]) ? 1 : 0;
    vg_round(x, y, w, 76, 6, p == sel_fx ? 0x24314A : C_PANEL);
    vg_frame(x, y, w, 76, p == sel_fx ? 2 : 1, FX_PEDAL_COLOR[p]);
    vg_rect(x + 8, y + 12, w - 16, 2, FX_PEDAL_COLOR[p]);
    vg_text(FX_PEDAL_NAME[p], x + w / 2, y + 18, VG_BOLD,
            p == sel_fx ? FX_PEDAL_COLOR[p] : C_FG, VG_CENTER);
    for (c = 0; c < FX_PEDAL_COUNT[p]; c++) {
      int kx = x + 28 + c * ((w - 56) / (FX_PEDAL_COUNT[p] > 1 ? FX_PEDAL_COUNT[p] - 1 : 1));
      vg_circle((float)kx, (float)(y + 38), 6.0f, C_PANEL2);
      vg_circle((float)kx, (float)(y + 38), 3.0f, FX_PEDAL_COLOR[p]);
    }
    vg_circle((float)(x + w / 2), (float)(y + 58), 9.0f,
              on ? FX_PEDAL_COLOR[p] : 0x303B4E);
    vg_circle((float)(x + w / 2), (float)(y + 58), 4.0f, on ? C_FG : C_DIM);
    vg_text(on ? "ON" : "OFF", x + w / 2, y + 71, VG_SMALL,
            on ? C_GREEN : C_DIM, VG_CENTER);
    vf_button(FX_FOCUS_SWITCH + p, x, y, w, 76);   /* footswitch: toggle this pedal */
  }

  vg_round(12, 214, 456, 68, 6, C_PANEL);
  vg_text(FX_PEDAL_NAME[sel_fx], 22, 220, VG_SMALL, FX_PEDAL_COLOR[sel_fx], VG_LEFT);
  vg_round(400, 214, 68, 18, 4, C_PANEL2);
  vg_text("PANIC", 434, 217, VG_SMALL, C_RED, VG_CENTER);
  vf_button(FX_FOCUS_PANIC, 400, 214, 68, 18);
  for (c = 0; c < FX_PEDAL_COUNT[sel_fx]; c++) {
    id = FX_PEDAL_PARAMS[sel_fx][c];
    if (id < 0) continue;
    k = fx_index(id);
    x = 70 + c * 96;
    y = 242;
    v = fx_value_float(id);
    if (PARAMS[id].max > PARAMS[id].min)
      norm = (v - PARAMS[id].min) / (PARAMS[id].max - PARAMS[id].min);
    else norm = 0.0f;
    if (norm < 0.0f) norm = 0.0f;
    if (norm > 1.0f) norm = 1.0f;
    vg_circle((float)x, (float)y, 14.0f, C_PANEL2);
    vg_frame(x - 14, y - 14, 28, 28, 2,
             c == sel_fx_ctl ? FX_PEDAL_COLOR[sel_fx] : C_PANEL2);
    vg_line((float)x, (float)y,
            (float)(x + 10.0f * (2.0f * norm - 1.0f)),
            (float)(y - 10.0f * (1.0f - norm)), 2.0f, FX_PEDAL_COLOR[sel_fx]);
    vg_text(FX_PEDAL_CTL_NAME[sel_fx][c], x, 262, VG_SMALL, C_MUTED, VG_CENTER);

    t[0] = 0;
    if (id == P_DELAY_PRESET) {
      int q = (int)(v + 0.5f);
      if (q < 0) q = 0;
      if (q > 2) q = 2;
      scpy(t, DELAY_PRESETS[q], sizeof t);
    } else if (id == P_ECHO_MODE) {
      int q = (int)(v + 0.5f);
      if (q < 0) q = 0;
      if (q > 1) q = 1;
      scpy(t, ECHO_MODES[q], sizeof t);
    } else if (id == P_BODY_TYPE) {
      int q = (int)(v + 0.5f);
      if (q < 0) q = 0;
      if (q > NAM_BODY_ACOUSTIC) q = NAM_BODY_ACOUSTIC;
      scpy(t, BODY_TYPES[q], sizeof t);
    } else if (id == P_WAH_MODE) {
      int q = (int)(v + 0.5f);
      if (q < 0) q = 0;
      if (q > 5) q = 5;
      scpy(t, WAH_MODES[q], sizeof t);
    } else if (id == P_WAH_VOICING) {
      int q = (int)(v + 0.5f);
      if (q < 0) q = 0;
      if (q > 2) q = 2;
      scpy(t, WAH_VOICINGS[q], sizeof t);
    } else if (id == P_WAH_SHAPE) {
      int q = (int)(v + 0.5f);
      if (q < 0) q = 0;
      if (q > 3) q = 3;
      scpy(t, WAH_SHAPES[q], sizeof t);
    } else if (id == P_LESLIE_SPEED) {
      int q = (int)(v + 0.5f);
      if (q < 0) q = 0;
      if (q > 3) q = 3;
      scpy(t, LESLIE_SPEEDS[q], sizeof t);
    } else if (id == P_LOW_CPU) {
      scpy(t, v >= 0.5f ? "ON" : "OFF", sizeof t);
    } else if (FX_SCALE[k] == 1000) {
      vg_ftoa(v, 2, t);
      if (PARAMS[id].unit[0]) scat(t, PARAMS[id].unit, sizeof t);
    } else {
      vg_ftoa(v, FX_SCALE[k] == 10 ? 1 : 0, t);
      if (PARAMS[id].unit[0]) scat(t, PARAMS[id].unit, sizeof t);
    }
    vg_text(t, x, 276, VG_SMALL, c == sel_fx_ctl ? C_FG : C_MUTED, VG_CENTER);
    vf_value(FX_FOCUS_CTL + sel_fx * 4 + c, x - 18, y - 18, 36, 36,
             &ui_fx_f[k], PARAMS[id].min, PARAMS[id].max, FX_STEP[k]);
  }

  draw_softbar(BAR, FX_PEDALS);
  for (p = 0; p < FX_PEDALS; p++) {
    x = 8 + p * FX_BAR_STEP;
    vg_frame(x, 292, FX_BAR_W, 24, 1, p == sel_fx ? FX_PEDAL_COLOR[p] : C_PANEL2);
    vf_button(FX_FOCUS_PEDAL + p, x, 292, FX_BAR_W, 24);
  }
  vf_end(C_ACC);
}

static void draw_presets(int slot)
{
  static const char *const BAR[6] = { "TONE", "PREV", "SOURCE", "NEXT", "FX", "MEDIA" };
  char t[24], n[8];
  int i, col, row, x, y, on;

  vg_text(STYLE_NAMES[slot], 16, 50, VG_BIG, C_ACC, VG_LEFT);
  scpy(t, "PRESET ", sizeof t);
  scat(t, vg_itoa(slot + 1, n), sizeof t);
  scat(t, " / ", sizeof t);
  scat(t, vg_itoa(NAM_STYLE_COUNT, n), sizeof t);
  vg_text(t, 464, 52, VG_SMALL, C_MUTED, VG_RIGHT);
  vg_text("DATA: PRESET   ENTER: TONE   RETURN: PRESETS", 16, 74,
          VG_SMALL, C_MUTED, VG_LEFT);

  for (i = 0; i < NAM_STYLE_COUNT; i++) {
    col = i / 10;
    row = i % 10;
    x = col ? 248 : 16;
    y = 90 + row * 17;
    on = i == slot;
    vg_round(x, y, 216, 15, 3, on ? C_ACC : C_PANEL);
    vg_itoa(i + 1, n);
    vg_text(n, x + 6, y + 1, VG_SMALL, on ? C_BG : C_MUTED, VG_LEFT);
    vg_text(STYLE_NAMES[i], x + 32, y + 1, VG_SMALL, on ? C_BG : C_FG, VG_LEFT);
  }
  draw_softbar(BAR, 6);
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
  vf_enable(ui_mode != UI_BROWSER && ui_mode != UI_PRESETS && !help);
  vibe_link_page(help ? "CONTROLS" : ui_mode == UI_BROWSER ? "MEDIA" :
                 ui_mode == UI_PRESETS ? "PRESETS" :
                 ui_mode == UI_TONE ? "TONE" :
                 ui_mode == UI_SOURCE ? "STRINGS" :
                 ui_mode == UI_FX ? "FX PEDALS" : "NAM MACHINE");
  for (int i = 0; i < NAM_SLOTS; i++) ui_levels[i] = (float)aget(&g_level[i]) * 0.001f;
  ui_chain_f = (float)aget(&g_chain);

  if (help) { vf_enable(0); vg_controls("NAM MACHINE", HELP, sizeof HELP / sizeof HELP[0] / 2); return; }

  vg_clear(C_BG);
  vg_text("NAM MACHINE", 16, 8, VG_BIG, C_ACC, VG_LEFT);
  vg_ftoa(sr, 0, t);
  scat(t, " Hz", sizeof t);
  vg_text(t, 464, 14, VG_SMALL, C_MUTED, VG_RIGHT);
  vg_rect(0, 36, 480, 1, 0x28344A);

  for (int b = 0; b < 3; b++)
    ui_eq_f[b] = (float)aget(&g_eq[b]) * 0.1f;
  for (int k = 0; k < P_GUITAR_N; k++)
    ui_guitar_f[k] = (float)aget(&g_guitar[k]) / ((k < 2 || k == 5) ? 1.0f : 1000.0f);
  for (int k = 0; k < NAM_RIG_COUNT; k++)
    ui_fx_f[k] = (float)aget(&g_fx[k]) / (float)FX_SCALE[k];
  for (int k = 0; k < P_PICKUP_N; k++)
    ui_pickup_f[k] = (float)aget(&g_pickup[k]) / (k == 0 ? 1.0f : 1000.0f);

  if (ui_mode == UI_PRESETS) {
    int slot = aget(&g_style);
    if (slot < 0) slot = 0;
    if (slot >= NAM_STYLE_COUNT) slot = NAM_STYLE_COUNT - 1;
    vg_text("STYLE PRESETS", 16, 39, VG_SMALL, C_MUTED, VG_LEFT);
    vg_text("DATA = BROWSE  ENTER = TONE", 464, 39, VG_SMALL, C_MUTED, VG_RIGHT);
    draw_presets(slot);
    vg_text(status, 16, 270, VG_SMALL, C_MUTED, VG_LEFT);
    vibe_link_encoder(VE_DATA, "PRESET", vg_itoa(slot + 1, t));
    vibe_link_encoder(VE_A, "PAGE", "PRESETS");
  } else if (ui_mode == UI_TONE) {
    int eq_on = aget(&g_eq[P_EQ_ON - P_EQ_FIRST]);
    vg_text("TONE / EQ", 16, 39, VG_SMALL, C_MUTED, VG_LEFT);
    vg_text(eq_on ? "EQ ON" : "EQ OFF", 464, 39, VG_SMALL,
            eq_on ? C_GREEN : C_RED, VG_RIGHT);
    draw_tone();
    vg_text(status, 16, 278, VG_SMALL, C_MUTED, VG_LEFT);
    vibe_link_encoder(VE_1, "BASS", vg_ftoa(ui_eq_f[0], 1, t));
    vibe_link_encoder(VE_2, "MID", vg_ftoa(ui_eq_f[1], 1, t));
    vibe_link_encoder(VE_3, "TREBLE", vg_ftoa(ui_eq_f[2], 1, t));
    vibe_link_encoder(VE_A, "PAGE", "TONE");
  } else if (ui_mode == UI_SOURCE) {
    static const char *const LABEL[5] = { "TYPE", "PICK", "DAMP", "BRIGHT", "LEVEL" };
    vg_text("BUILT-IN STRINGS", 16, 39, VG_SMALL, C_MUTED, VG_LEFT);
    if ((int)ui_guitar_f[0] == NAM_GUITAR_TYPE_BASS ||
        (int)ui_guitar_f[0] == NAM_GUITAR_TYPE_UPRIGHT) {
      scpy(t2, (int)ui_guitar_f[0] == NAM_GUITAR_TYPE_UPRIGHT ? "UPRIGHT / " : "BASS / ", sizeof t2);
      scat(t2, BASS_STYLES[(int)ui_guitar_f[5]], sizeof t2);
      vg_text(t2, 464, 39, VG_SMALL, C_ACC, VG_RIGHT);
    } else {
      vg_text(STRING_TYPES[(int)ui_guitar_f[0]], 464, 39, VG_SMALL, C_ACC, VG_RIGHT);
    }
    draw_source();
    vg_text(status, 16, 278, VG_SMALL, C_MUTED, VG_LEFT);
    for (int k = 0; k < 3; k++)
      vibe_link_encoder(VE_1 + k, LABEL[k], k < 2 ?
                        (k == 0 ? STRING_TYPES[(int)ui_guitar_f[0]] : PICK_POSITIONS[(int)ui_guitar_f[1]]) :
                        vg_ftoa(ui_guitar_f[k], 2, t));
    vibe_link_encoder(VE_A, "PAGE", "SOURCE");
  } else if (ui_mode == UI_FX) {
    vg_text("PEDALBOARD", 16, 39, VG_SMALL, C_MUTED, VG_LEFT);
    vg_text("K6 = PANIC", 464, 39, VG_SMALL, C_RED, VG_RIGHT);
    draw_fx();
    vg_text(status, 16, 282, VG_SMALL, C_MUTED, VG_LEFT);
    for (int c = 0; c < 4; c++) {
      if (c < FX_PEDAL_COUNT[sel_fx]) {
        int pid = FX_PEDAL_PARAMS[sel_fx][c], k;
        if (pid < 0) continue;
        k = fx_index(pid);
        if (pid == P_DELAY_PRESET) {
          int q = (int)(ui_fx_f[k] + 0.5f);
          if (q < 0) q = 0;
          if (q > 2) q = 2;
          scpy(t, DELAY_PRESETS[q], sizeof t);
        } else if (pid == P_ECHO_MODE) {
          int q = (int)(ui_fx_f[k] + 0.5f);
          if (q < 0) q = 0;
          if (q > 1) q = 1;
          scpy(t, ECHO_MODES[q], sizeof t);
        } else if (pid == P_BODY_TYPE) {
          int q = (int)(ui_fx_f[k] + 0.5f);
          if (q < 0) q = 0;
          if (q > NAM_BODY_ACOUSTIC) q = NAM_BODY_ACOUSTIC;
          scpy(t, BODY_TYPES[q], sizeof t);
        } else if (pid == P_WAH_MODE) {
          int q = (int)(ui_fx_f[k] + 0.5f);
          if (q < 0) q = 0;
          if (q > 5) q = 5;
          scpy(t, WAH_MODES[q], sizeof t);
        } else if (pid == P_WAH_VOICING) {
          int q = (int)(ui_fx_f[k] + 0.5f);
          if (q < 0) q = 0;
          if (q > 2) q = 2;
          scpy(t, WAH_VOICINGS[q], sizeof t);
        } else if (pid == P_WAH_SHAPE) {
          int q = (int)(ui_fx_f[k] + 0.5f);
          if (q < 0) q = 0;
          if (q > 3) q = 3;
          scpy(t, WAH_SHAPES[q], sizeof t);
        } else if (pid == P_LESLIE_SPEED) {
          int q = (int)(ui_fx_f[k] + 0.5f);
          if (q < 0) q = 0;
          if (q > 3) q = 3;
          scpy(t, LESLIE_SPEEDS[q], sizeof t);
        } else if (pid == P_LOW_CPU) {
          scpy(t, ui_fx_f[k] >= 0.5f ? "ON" : "OFF", sizeof t);
        } else {
          vg_ftoa(ui_fx_f[k], 2, t);
        }
        vibe_link_encoder(VE_1 + c, FX_PEDAL_CTL_NAME[sel_fx][c], t);
      } else {
        vibe_link_encoder(VE_1 + c, "", "");
      }
    }
    vibe_link_encoder(VE_A, "PAGE", "FX");
  } else if (ui_mode == UI_CHAIN) {
    int limit = aget(&g_dsp_limit);
    vg_text("4 SERIAL SLOTS", 16, 39, VG_SMALL, C_MUTED, VG_LEFT);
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
  aset(&g_input, INPUT_AUTO);            /* auto-detect keys vs host audio input */
  aset(&g_input_active, 0);
  aset(&g_notes_held, 0);
  for (int i = 0; i < 128; i++) note_active[i] = 0;
  aset(&g_in_peak, 0);
  src_q_w = src_q_r = 0;
  nam_guitar_init(sr);   /* starts with every voice silent; no reset to consume */
  ui_chain_f = (float)NAM_SLOTS;
  for (int id = P_EQ_FIRST; id <= P_EQ_LAST; id++)
    aset(&g_eq[id - P_EQ_FIRST], param_scaled(id, PARAMS[id].def));
  nam_eq_init(sr);
  eq_sync();
  /* Publish every source/rig setting before the first snapshot is taken; the
   * Body Resonator lives in the guitar snapshot, so FX defaults come first. */
  nam_fx_init(sr);
  nam_rig_defaults(fx_defaults);
  for (int k = 0; k < NAM_RIG_COUNT; k++) aset(&g_fx[k], fx_defaults[k]);
  fx_sync();
  for (int id = P_GUITAR_FIRST; id <= P_GUITAR_LAST; id++)
    aset(&g_guitar[id - P_GUITAR_FIRST],
         guitar_scaled(id, PARAMS[id].def));
  for (int id = P_PICKUP_FIRST; id <= P_PICKUP_LAST; id++)
    aset(&g_pickup[id - P_PICKUP_FIRST], pickup_scaled(id, PARAMS[id].def));
  aset(&g_pickup_voice, (int)(PARAMS[P_PICKUP_VOICE].def + 0.5f));
  aset(&g_style, (int)(PARAMS[P_STYLE].def + 0.5f));
  for (int id = P_SLAP_FIRST; id <= P_SLAP_LAST; id++)
    aset(&g_slap[id - P_SLAP_FIRST], slap_scaled(id, PARAMS[id].def));
  guitar_sync();
  sel_slot = 0;
  sel_entry = entry_top = 0;
  sel_band = 0;
  sel_source = 0;
  sel_fx = sel_fx_ctl = 0;
  help = 0;
  load_state = L_IDLE;
  load_kind = LK_MODEL;
  clear_all_next = NAM_SLOTS;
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
  scpy(status, "ready - DATA picks a preset, MENU cycles PRESETS / TONE / SOURCE / SLOTS / FX / MEDIA", sizeof status);

  vibe_notes(VIBE_NOTES | VIBE_NOTES_PADS);
  vibe_params(PARAMS, sizeof PARAMS / sizeof PARAMS[0]);
  for (int i = 0; i < P_COUNT; i++) PARAM_GROUPS[i] = "PARAMETERS";
  PARAM_GROUPS[P_INPUT] = "INPUT";
  for (int i = P_GUITAR_FIRST; i <= P_GUITAR_LAST; i++) PARAM_GROUPS[i] = "INSTRUMENT";
  PARAM_GROUPS[P_GATE_ON] = PARAM_GROUPS[P_GATE_THRESHOLD] = "GATE · FX";
  PARAM_GROUPS[P_COMP_ON] = PARAM_GROUPS[P_COMP_THRESHOLD] = PARAM_GROUPS[P_COMP_RATIO] = "COMP · FX";
  PARAM_GROUPS[P_WAH_ON] = PARAM_GROUPS[P_WAH_SENSITIVITY] = PARAM_GROUPS[P_WAH_DEPTH] = "WAH · FX";
  PARAM_GROUPS[P_DELAY_ON] = PARAM_GROUPS[P_DELAY_MIX] = PARAM_GROUPS[P_DELAY_FEEDBACK] =
    PARAM_GROUPS[P_DELAY_TIME] = PARAM_GROUPS[P_DELAY_PRESET] = "DELAY · FX";
  PARAM_GROUPS[P_REVERB_ON] = PARAM_GROUPS[P_REVERB_ROOM] = PARAM_GROUPS[P_REVERB_DAMP] =
    PARAM_GROUPS[P_REVERB_MIX] = "REVERB · FX";
  PARAM_GROUPS[P_ECHO_ON] = PARAM_GROUPS[P_ECHO_MODE] = PARAM_GROUPS[P_ECHO_TIME] =
    PARAM_GROUPS[P_ECHO_FEEDBACK] = PARAM_GROUPS[P_ECHO_MIX] = "ECHO · FX";
  PARAM_GROUPS[P_BODY_ON] = PARAM_GROUPS[P_BODY_TYPE] =
    PARAM_GROUPS[P_BODY_MIX] = "BODY · FX";
  for (int i = P_WAH_MODE; i <= P_WAH_MIX; i++) PARAM_GROUPS[i] = "WAH · WAH";
  for (int i = P_LESLIE_ON; i <= P_LESLIE_DRIVE; i++) PARAM_GROUPS[i] = "LESLIE · LESLIE";
  PARAM_GROUPS[P_LOW_CPU] = "FX · FX";
  for (int i = P_TREMOLO_ON; i <= P_TREMOLO_SHAPE; i++) PARAM_GROUPS[i] = "TREMOLO · FX";
  for (int i = P_CHORUS_ON; i <= P_CHORUS_DEPTH; i++) PARAM_GROUPS[i] = "CHORUS · FX";
  for (int i = P_FLANGER_ON; i <= P_FLANGER_DEPTH; i++) PARAM_GROUPS[i] = "FLANGER · FX";
  for (int i = P_OCTAVE_ON; i <= P_OCTAVE_MIX; i++) PARAM_GROUPS[i] = "OCTAVER · FX";
  PARAM_GROUPS[P_PICKUP_MODE] = PARAM_GROUPS[P_PICKUP_TONE] =
    PARAM_GROUPS[P_PICKUP_HUMBUCKER] = "PICKUP · PICKUP";
  PARAM_GROUPS[P_PICKUP_VOICE] = "PICKUP · PICKUP";
  PARAM_GROUPS[P_STYLE] = "STYLE · STYLE";
  for (int i = P_SLAP_FIRST; i <= P_SLAP_LAST; i++) PARAM_GROUPS[i] = "SLAP · SLAP";
  vibe_param_groups(PARAM_GROUPS);
  vibe_editor_accent(C_ACC);
  vibe_editor_cards(EDITOR_CARDS, sizeof EDITOR_CARDS / sizeof EDITOR_CARDS[0]);
  vibe_editor_tab_color("GATE", C_GATE);
  vibe_editor_tab_color("COMP", C_COMP);
  vibe_editor_tab_color("WAH", C_WAH);
  vibe_editor_tab_color("DELAY", C_DELAY);
  vibe_editor_tab_color("REVERB", C_REVERB);
  vibe_editor_tab_color("ECHO", C_ECHO);
  vibe_editor_tab_color("BODY", C_BODY);
  vibe_editor_tab_color("LESLIE", C_LESLIE);
  vibe_editor_tab_color("PICKUP", C_PICKUP);
  vibe_editor_tab_color("STYLE", C_STYLE);
  vibe_editor_tab_color("SLAP", C_SLAP);
  vibe_editor_control(P_INPUT, VIBE_CTL_MENU);
  vibe_editor_control(P_STRING_TYPE, VIBE_CTL_MENU);
  vibe_editor_control(P_PICK_POSITION, VIBE_CTL_MENU);
  vibe_editor_control(P_DAMPING, VIBE_CTL_SLIDER);
  vibe_editor_control(P_BRIGHTNESS, VIBE_CTL_SLIDER);
  vibe_editor_control(P_BASS_STYLE, VIBE_CTL_MENU);
  for (int k = 0; k < FX_EFFECTS; k++) vibe_editor_control(FX_ON_PARAM[k], VIBE_CTL_TOGGLE);
  vibe_editor_control(P_GATE_THRESHOLD, VIBE_CTL_SLIDER);
  vibe_editor_control(P_COMP_THRESHOLD, VIBE_CTL_SLIDER);
  vibe_editor_control(P_COMP_RATIO, VIBE_CTL_SLIDER);
  vibe_editor_control(P_WAH_SENSITIVITY, VIBE_CTL_SLIDER);
  vibe_editor_control(P_WAH_DEPTH, VIBE_CTL_SLIDER);
  vibe_editor_control(P_WAH_MODE, VIBE_CTL_MENU);
  vibe_editor_control(P_WAH_VOICING, VIBE_CTL_MENU);
  vibe_editor_control(P_WAH_SHAPE, VIBE_CTL_MENU);
  vibe_editor_control(P_WAH_SPEED, VIBE_CTL_SLIDER);
  vibe_editor_control(P_WAH_RES, VIBE_CTL_SLIDER);
  vibe_editor_control(P_WAH_LOW, VIBE_CTL_SLIDER);
  vibe_editor_control(P_WAH_HIGH, VIBE_CTL_SLIDER);
  vibe_editor_control(P_WAH_ATTACK, VIBE_CTL_SLIDER);
  vibe_editor_control(P_WAH_RELEASE, VIBE_CTL_SLIDER);
  vibe_editor_control(P_WAH_HOLD, VIBE_CTL_SLIDER);
  vibe_editor_control(P_WAH_DRIVE, VIBE_CTL_SLIDER);
  vibe_editor_control(P_WAH_MIX, VIBE_CTL_SLIDER);
  vibe_editor_control(P_LESLIE_SPEED, VIBE_CTL_MENU);
  vibe_editor_control(P_LESLIE_RAMP, VIBE_CTL_SLIDER);
  vibe_editor_control(P_LESLIE_BALANCE, VIBE_CTL_SLIDER);
  vibe_editor_control(P_LESLIE_DEPTH, VIBE_CTL_SLIDER);
  vibe_editor_control(P_LESLIE_DRIVE, VIBE_CTL_SLIDER);
  vibe_editor_control(P_LOW_CPU, VIBE_CTL_TOGGLE);
  vibe_editor_control(P_TREMOLO_DEPTH, VIBE_CTL_SLIDER);
  vibe_editor_control(P_TREMOLO_RATE, VIBE_CTL_SLIDER);
  vibe_editor_control(P_TREMOLO_SHAPE, VIBE_CTL_MENU);
  vibe_editor_control(P_CHORUS_MIX, VIBE_CTL_SLIDER);
  vibe_editor_control(P_CHORUS_RATE, VIBE_CTL_SLIDER);
  vibe_editor_control(P_CHORUS_DEPTH, VIBE_CTL_SLIDER);
  vibe_editor_control(P_FLANGER_MIX, VIBE_CTL_SLIDER);
  vibe_editor_control(P_FLANGER_RATE, VIBE_CTL_SLIDER);
  vibe_editor_control(P_FLANGER_DEPTH, VIBE_CTL_SLIDER);
  vibe_editor_control(P_OCTAVE_SUB, VIBE_CTL_SLIDER);
  vibe_editor_control(P_OCTAVE_UP, VIBE_CTL_SLIDER);
  vibe_editor_control(P_OCTAVE_MIX, VIBE_CTL_SLIDER);
  vibe_editor_control(P_DELAY_MIX, VIBE_CTL_SLIDER);
  vibe_editor_control(P_DELAY_FEEDBACK, VIBE_CTL_SLIDER);
  vibe_editor_control(P_DELAY_TIME, VIBE_CTL_SLIDER);
  vibe_editor_control(P_DELAY_PRESET, VIBE_CTL_MENU);
  vibe_editor_control(P_REVERB_ROOM, VIBE_CTL_SLIDER);
  vibe_editor_control(P_REVERB_DAMP, VIBE_CTL_SLIDER);
  vibe_editor_control(P_REVERB_MIX, VIBE_CTL_SLIDER);
  vibe_editor_control(P_ECHO_MODE, VIBE_CTL_MENU);
  vibe_editor_control(P_ECHO_TIME, VIBE_CTL_SLIDER);
  vibe_editor_control(P_ECHO_FEEDBACK, VIBE_CTL_SLIDER);
  vibe_editor_control(P_ECHO_MIX, VIBE_CTL_SLIDER);
  vibe_editor_control(P_BODY_TYPE, VIBE_CTL_MENU);
  vibe_editor_control(P_BODY_MIX, VIBE_CTL_SLIDER);
  vibe_editor_control(P_PICKUP_MODE, VIBE_CTL_MENU);
  vibe_editor_control(P_PICKUP_VOICE, VIBE_CTL_MENU);
  vibe_editor_control(P_PICKUP_TONE, VIBE_CTL_SLIDER);
  vibe_editor_control(P_PICKUP_HUMBUCKER, VIBE_CTL_TOGGLE);
  vibe_editor_control(P_STYLE, VIBE_CTL_MENU);
  vibe_editor_control(P_SLAP_ON, VIBE_CTL_TOGGLE);
  vibe_editor_control(P_SLAP_PROBABILITY, VIBE_CTL_SLIDER);
  vibe_editor_control(P_SLAP_LEVEL, VIBE_CTL_SLIDER);
  vibe_editor_control(P_SLAP_TONE, VIBE_CTL_MENU);
  vibe_editor_button("PARAMETERS", "PICK FOLDER", ED_PICK_FOLDER);
  vibe_editor_button("INPUT", "SOURCE", ED_SOURCE);
  vibe_editor_button("FX", "PANIC", ED_PANIC);
  vibe_editor_button("FX", "DELAY PRESET", ED_DELAY_PRESET);
  vibe_editor_button("STYLE", "NEXT STYLE", ED_STYLE_PRESET);
  set_ui_mode(UI_PRESETS);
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
