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
 * Reverb; the Body Resonator colours the Karplus string before pickup and NAM. */
enum {
  NAM_RIG_ECHO_ON = NAM_FX_COUNT,
  NAM_RIG_ECHO_MODE,      /* 0 = Analogue, 1 = Tape */
  NAM_RIG_ECHO_TIME,
  NAM_RIG_ECHO_FEEDBACK,
  NAM_RIG_ECHO_MIX,
  NAM_RIG_BODY_ON,
  NAM_RIG_BODY_TYPE,      /* guitar.h body enum */
  NAM_RIG_BODY_MIX,
  NAM_RIG_COUNT
};

/* Style presets are control-flow only: selecting one writes the guitar, pickup,
 * body and FX parameters below. Custom leaves the current settings untouched. */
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
/* Audio flow only: Gate -> Compressor -> Auto-Wah, in place. */
void nam_fx_process_pre(float *buf, int frames);
/* Audio flow only: Delay -> Echo -> Reverb, in place. */
void nam_fx_process_post(float *buf, int frames);

#endif
