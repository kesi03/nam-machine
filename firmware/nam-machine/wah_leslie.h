/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Full auto-wah and stereo Leslie for NAM MACHINE.
 *
 * The wah voicings and rotary geometry follow the clean-room DSP in wah-wah
 * (which credits the bar-fly dual-rotor model). All state is static and
 * audio-only; control changes are published through a seqlock snapshot.
 * No heap, no libc and no host calls from the audio path.
 */
#ifndef NAM_WAH_LESLIE_H
#define NAM_WAH_LESLIE_H

#include "vibe.h"

/* Values are thousandths, except on/off and mode/choice integers. */
typedef struct {
  int low_cpu;
  /* Existing wah_on, wah_sensitivity and wah_depth are supplied here too. */
  int wah_on, wah_sensitivity, wah_depth;
  int wah_mode, wah_voicing, wah_shape;
  int wah_speed, wah_res, wah_low, wah_high;
  int wah_attack, wah_release, wah_hold, wah_drive, wah_mix;
  /* Leslie speed: 0 = stop, 1 = slow, 2 = medium, 3 = fast. */
  int les_on, les_speed, les_ramp, les_balance, les_depth, les_drive;
} nmwl_params;

/* Control flow. */
void nmwl_init(float sample_rate);
void nmwl_prepare(const nmwl_params *p);
void nmwl_reset_request(void);
/* CC4 / CC11 / CC1 expression pedal, 0..1000. */
void nmwl_set_pedal(int pos1000);

/* Audio flow only. */
void nmwl_process_wah(float *buf, int frames);
void nmwl_process_leslie(float *left, float *right, int frames);

#endif
