/* SPDX-License-Identifier: Apache-2.0 */
/*
 * nam-machine built-in source. A picked-string, finger-style bass or slap
 * upright exciter feeds a small Karplus-Strong delay line per string. Electric
 * Bass layers three slightly detuned unisons; the other instruments use two.
 * Upright notes can also trigger a short wooden body knock (fingerboard slap), and the
 * upright voice is coloured as a body / fingerboard microphone rather than a
 * magnetic pickup. The output is read through three virtual pickup taps along
 * that same delay line, before the signal reaches the NAM/IR chain. No heap,
 * no libc, no host calls.
 *
 * Control flow publishes a parameter snapshot with nam_guitar_prepare(). Audio
 * owns the strings: copy the snapshot once per audio block and pass it to
 * note_on()/next(). The queue in main.c hands notes to the audio flow.
 */
#ifndef NAM_GUITAR_H
#define NAM_GUITAR_H

#include "vibe.h"

/* Instrument types 0-3 keep their original DAW indices. Upright Bass is
 * appended as 4: a short, woody, 50s rockabilly-style double bass. */
enum {
  NAM_GUITAR_TYPE_GUITAR = 0,
  NAM_GUITAR_TYPE_BASS,
  NAM_GUITAR_TYPE_12_STRING,
  NAM_GUITAR_TYPE_MANDOLIN,
  NAM_GUITAR_TYPE_UPRIGHT,
  NAM_GUITAR_TYPE_COUNT
};

/* Bass/Upright playing styles. Slap works on both normal Bass and Upright;
 * Upright is the softer finger-style double bass voice. */
enum {
  NAM_BASS_STYLE_THUMB = 0,
  NAM_BASS_STYLE_FINGERS,
  NAM_BASS_STYLE_SLAP,
  NAM_BASS_STYLE_UPRIGHT,
  NAM_BASS_STYLE_COUNT
};

/* Body resonance modes. Four band-pass modes colour the mixed string before
 * pickup tone/humbucker and the NAM/IR chain. */
enum {
  NAM_BODY_ELECTRIC = 0,
  NAM_BODY_SEMI_HOLLOW,
  NAM_BODY_ACOUSTIC,
  NAM_BODY_TYPE_COUNT
};

/* Output pickup blends, applied to taps read from the Karplus delay line.
 * The first five are the classic Strat switch; All 3 sums every tap. */
enum {
  NAM_PICKUP_BRIDGE = 0,
  NAM_PICKUP_BRIDGE_MIDDLE,
  NAM_PICKUP_MIDDLE,
  NAM_PICKUP_MIDDLE_NECK,
  NAM_PICKUP_NECK,
  NAM_PICKUP_ALL,
  NAM_PICKUP_MODE_COUNT
};

/* Resonant pickup voices: a band-pass peak plus a fixed cable low-pass after
 * the body resonator and before the adjustable tone control. */
enum {
  NAM_PICKUP_VOICE_SINGLE = 0,
  NAM_PICKUP_VOICE_P90,
  NAM_PICKUP_VOICE_HUMBUCKER,
  NAM_PICKUP_VOICE_HOT,
  NAM_PICKUP_VOICE_COUNT
};

/* Upright Bass body-knock colour. Warm is broad and low, Woody balances the
 * string with the 180 Hz knock, Tight is a short 350 Hz fingerboard tick. */
enum {
  NAM_SLAP_TONE_WARM = 0,
  NAM_SLAP_TONE_WOODY,
  NAM_SLAP_TONE_TIGHT,
  NAM_SLAP_TONE_COUNT
};

/* type: instrument enum above
 * pick: 0 bridge, 1 middle, 2 neck (where the string is plucked)
 * style: bass playing style enum above
 * pickup: output pickup mode enum above
 * voice: resonant pickup voice enum above
 * humbucker: 0 single coil, 1 darker dual-coil blend on the selected taps
 * body_on: 0/1; body_type: body enum above; body_mix: thousandths
 * slap_on: 0/1; slap_probability/slap_level: thousandths; slap_tone: enum above
 * damping/brightness/level/tone: thousandths (level 0..2000) */
typedef struct {
  int type, pick, damping, brightness, level, style;
  int pickup, voice, tone, humbucker;
  int body_on, body_type, body_mix;
  int slap_on, slap_probability, slap_level, slap_tone;
} nam_guitar_params;

/* Control flow, once at startup. */
void nam_guitar_init(float sample_rate);
/* Control flow: publish a consistent parameter snapshot. */
void nam_guitar_prepare(const nam_guitar_params *p);
/* Either flow: take a consistent copy of the published snapshot. */
void nam_guitar_copy(nam_guitar_params *dst);
/* Audio flow only; p is one snapshot copied for the whole block. */
void nam_guitar_note_on(int note, int vel);
void nam_guitar_note_off(int note);
float nam_guitar_next(const nam_guitar_params *p);
/* Control flow: ask the audio flow to silence all strings. */
void nam_guitar_reset(void);

#endif
