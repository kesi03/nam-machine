/* SPDX-License-Identifier: Apache-2.0 */
/*
 * nam-machine guitar-rig effects. No heap, no libc, no host calls.
 *
 * Control flow builds a parameter snapshot with nam_fx_prepare(); the audio
 * flow copies it with nam_fx_copy(). All filter/distortion state is audio-only.
 * Toggles and Panic call nam_fx_reset_request() so delay/reverb tails cannot
 * leak through an effect that is being switched off.
 */
#ifndef NAM_EFFECTS_H
#define NAM_EFFECTS_H

#include "vibe.h"
#include "wah_leslie.h"

/* Order matches the DAW parameters appended at index 20. Never reorder. The
 * pickup controls occupy DAW 37-39, so extra rig controls are published after
 * them and use the NAM_RIG_* indices below. */
enum {
  NAM_FX_GATE_ON = 0,
  NAM_FX_GATE_THRESHOLD,
  NAM_FX_COMP_ON,
  NAM_FX_COMP_THRESHOLD,
  NAM_FX_COMP_RATIO,
  NAM_FX_WAH_ON,
  NAM_FX_WAH_SENSITIVITY,
  NAM_FX_WAH_DEPTH,
  NAM_FX_DELAY_ON,
  NAM_FX_DELAY_MIX,
  NAM_FX_DELAY_FEEDBACK,
  NAM_FX_DELAY_TIME,
  NAM_FX_DELAY_PRESET,
  NAM_FX_REVERB_ON,
  NAM_FX_REVERB_ROOM,
  NAM_FX_REVERB_DAMP,
  NAM_FX_REVERB_MIX,
  NAM_FX_COUNT
};

/* Appended rig controls. Echo sits after the four NAM/IR slots and before
 * Reverb; the Body Resonator colours the Karplus string before pickup and NAM.
 * The first 25 entries are frozen for 1.8.x packages: style, pickup voice and
 * slap keep DAW 48-53. Every later control is appended after them. */
#define NAM_RIG_V1_COUNT 25
enum {
  NAM_RIG_ECHO_ON = NAM_FX_COUNT,
  NAM_RIG_ECHO_MODE,      /* 0 = Analogue, 1 = Tape */
  NAM_RIG_ECHO_TIME,
  NAM_RIG_ECHO_FEEDBACK,
  NAM_RIG_ECHO_MIX,
  NAM_RIG_BODY_ON,
  NAM_RIG_BODY_TYPE,      /* guitar.h body enum */
  NAM_RIG_BODY_MIX,
  /* New in 1.9: full wah engine, stereo Leslie and the low-CPU switch. */
  NAM_RIG_WAH_MODE = NAM_RIG_V1_COUNT, /* 0 = Off, 5 = Pedal */
  NAM_RIG_WAH_VOICING,
  NAM_RIG_WAH_SHAPE,
  NAM_RIG_WAH_SPEED,
  NAM_RIG_WAH_RES,
  NAM_RIG_WAH_LOW,
  NAM_RIG_WAH_HIGH,
  NAM_RIG_WAH_ATTACK,
  NAM_RIG_WAH_RELEASE,
  NAM_RIG_WAH_HOLD,
  NAM_RIG_WAH_DRIVE,
  NAM_RIG_WAH_MIX,
  NAM_RIG_LESLIE_ON,
  NAM_RIG_LESLIE_SPEED,   /* 0 = Stop, 1 = Slow, 2 = Medium, 3 = Fast */
  NAM_RIG_LESLIE_RAMP,
  NAM_RIG_LESLIE_BALANCE,
  NAM_RIG_LESLIE_DEPTH,
  NAM_RIG_LESLIE_DRIVE,
  NAM_RIG_LOW_CPU,
  /* New in 1.10: mono modulation effects before Delay / Echo / Reverb. */
  NAM_RIG_TREMOLO_ON,
  NAM_RIG_TREMOLO_DEPTH,
  NAM_RIG_TREMOLO_RATE,
  NAM_RIG_TREMOLO_SHAPE,  /* 0 = Sine, 1 = Triangle, 2 = Square */
  NAM_RIG_CHORUS_ON,
  NAM_RIG_CHORUS_MIX,
  NAM_RIG_CHORUS_RATE,
  NAM_RIG_CHORUS_DEPTH,
  NAM_RIG_FLANGER_ON,
  NAM_RIG_FLANGER_MIX,
  NAM_RIG_FLANGER_RATE,
  NAM_RIG_FLANGER_DEPTH,
  NAM_RIG_OCTAVE_ON,
  NAM_RIG_OCTAVE_SUB,
  NAM_RIG_OCTAVE_UP,
  NAM_RIG_OCTAVE_MIX,
  NAM_RIG_COUNT
};

/* Style presets are control-flow only: selecting one writes the guitar, pickup,
 * body and FX parameters below. Custom leaves the current settings untouched.
 * Indices 0-8 are the legacy styles and never touch EQ. The instrument-first
 * presets from 9 onwards also set a character EQ; none of them replace the four
 * NAM/IR slots or the full Wah / Leslie / Low CPU controls. */
enum {
  NAM_STYLE_CUSTOM = 0,
  NAM_STYLE_CLEAN,
  NAM_STYLE_BLUES,
  NAM_STYLE_ROCK,
  NAM_STYLE_JAZZ,
  NAM_STYLE_FUNK,
  NAM_STYLE_COUNTRY,
  NAM_STYLE_METAL,
  NAM_STYLE_ACOUSTIC,
  NAM_STYLE_JAZZ_DOUBLE_BASS,
  NAM_STYLE_ROCKABILLY_DOUBLE_BASS,
  NAM_STYLE_MEMPHIS_ELECTRIC_BASS,
  NAM_STYLE_MOTOWN_ELECTRIC_BASS,
  NAM_STYLE_ROCK_BASS,
  NAM_STYLE_FUNK_BASS,
  NAM_STYLE_ACOUSTIC_GUITAR,
  NAM_STYLE_ELECTRIC_GUITAR,
  NAM_STYLE_JAZZ_SOLO_OCTAVE,
  NAM_STYLE_DOUBLE_BASS_OCTAVE,
  NAM_STYLE_COUNT
};

/* Fixed-point values in the same units used by the DAW parameters:
 *   on/preset: integer; thresholds/delay time: tenths of a dB / ms;
 *   everything else: thousandths. */
typedef struct {
  int gate_on, gate_threshold;
  int comp_on, comp_threshold, comp_ratio;
  int wah_on, wah_sensitivity, wah_depth;
  int delay_on, delay_mix, delay_feedback, delay_time, delay_preset;
  int reverb_on, reverb_room, reverb_damp, reverb_mix;
  int echo_on, echo_mode, echo_time, echo_feedback, echo_mix;
  int body_on, body_type, body_mix;
  int tremolo_on, tremolo_depth, tremolo_rate, tremolo_shape;
  int chorus_on, chorus_mix, chorus_rate, chorus_depth;
  int flanger_on, flanger_mix, flanger_rate, flanger_depth;
  int octave_on, octave_sub, octave_up, octave_mix;
  /* Nested engine controls: all fourteen rig values are copied in. */
  nmwl_params full;
} nam_fx_params;

/* Control flow, once at startup. */
void nam_fx_init(float sample_rate);
/* Control flow: fill v[NAM_FX_COUNT] with the original FX defaults. */
void nam_fx_defaults(int *v);
/* Control flow: fill v[NAM_RIG_COUNT] with every rig default. */
void nam_rig_defaults(int *v);
/* Control flow: publish a new parameter snapshot. */
void nam_fx_prepare(const nam_fx_params *p);
/* Either flow: take a consistent copy of the published snapshot. */
void nam_fx_copy(nam_fx_params *dst);
/* Control flow: clear time-based state on the next audio block. */
void nam_fx_reset_request(void);
/* Control flow: clear only the mono modulation/octaver lines. */
void nam_fx_mod_reset_request(void);
/* Control flow: expression pedal for PEDAL wah (CC4 / CC11 / CC1). */
void nam_fx_set_pedal(int pos1000);
/* Audio flow only: Gate -> Compressor -> full Auto-Wah, in place. */
void nam_fx_process_pre(float *buf, int frames);
/* Audio flow only: Delay -> Echo -> Reverb, in place. */
void nam_fx_process_post(float *buf, int frames);
/* Audio flow only: stereo Leslie, after Reverb and before the soft knee. */
void nam_fx_process_leslie(float *left, float *right, int frames);

#endif
