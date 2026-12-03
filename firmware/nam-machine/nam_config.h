#ifndef NAM_CONFIG_H
#define NAM_CONFIG_H

#include "vibe.h"
#include "nam_model.h"
#include "effects.h"
#include "guitar.h"

/* Presence bits. A style is applied before config values, so an omitted key
 * must be skipped when a style patch supplied a default for it. Custom has no
 * patch, so its omitted keys keep the historical parser defaults. */
enum {
  NAM_CFG_G_TYPE = 1u << 0, NAM_CFG_G_PICK = 1u << 1,
  NAM_CFG_G_STYLE = 1u << 2, NAM_CFG_G_DAMPING = 1u << 3,
  NAM_CFG_G_BRIGHTNESS = 1u << 4, NAM_CFG_G_LEVEL = 1u << 5,
  NAM_CFG_G_PICKUP = 1u << 6, NAM_CFG_G_VOICE = 1u << 7,
  NAM_CFG_G_TONE = 1u << 8, NAM_CFG_G_HUMBUCKER = 1u << 9,
  NAM_CFG_G_BODY_ON = 1u << 10, NAM_CFG_G_BODY_TYPE = 1u << 11,
  NAM_CFG_G_BODY_MIX = 1u << 12
};
/* Instrument presets may supply a character EQ, so explicit config EQ keys
 * must be distinguishable from the parser's neutral defaults. */
enum {
  NAM_CFG_EQ_BASS = 1u << 0, NAM_CFG_EQ_MID = 1u << 1,
  NAM_CFG_EQ_TREBLE = 1u << 2, NAM_CFG_EQ_ON = 1u << 3
};
#define NAM_CFG_FX_BIT(i) (1ULL << (i))  /* NAM_RIG_* index, 0..59 */
enum {
  NAM_CFG_SLAP_ON = 1u << 0, NAM_CFG_SLAP_PROBABILITY = 1u << 1,
  NAM_CFG_SLAP_LEVEL = 1u << 2, NAM_CFG_SLAP_TONE = 1u << 3
};

/* A whole four-slot chain, parsed without allocation from a JSON file on
 * host media (or uploaded as bytes by the Editor page). Paths are relative to
 * the config file's folder unless they start with a media source key. */
typedef struct {
  char name[64];
  char file[NAM_SLOTS][VIBE_MEDIA_PATH];
  float level[NAM_SLOTS];
  unsigned char on[NAM_SLOTS];
  int chain;
  int slots;
  /* Optional pre-chain EQ. Missing keys keep the defaults set by cfg_init(),
   * so old config files keep working; their removed nested fx keys are ignored. */
  float eq[3];          /* bass, mid, treble in dB */
  int eq_on;
  unsigned int has_eq;  /* NAM_CFG_EQ_* presence bits */
  /* Flat fx object, in the fixed effects.h order and DAW parameter units.
   * 0..24 are 1.8.x (Echo/Body/style/slap); 25..43 are the 1.9 wah, Leslie
   * and low-CPU controls; 44..59 are the 1.10 modulation and octaver controls. */
  int fx[NAM_RIG_COUNT];
  /* Style preset name/index; Custom (0) leaves the rig as stored. */
  int style;
  /* Optional built-in guitar settings. Missing keys keep the same defaults. */
  int guitar_type;      /* guitar.h instrument enum (4 = upright bass) */
  int guitar_pick;      /* 0 bridge, 1 middle, 2 neck (pluck position) */
  int guitar_style;     /* guitar.h bass style enum (2 = slap, 3 = upright) */
  float guitar_damping, guitar_brightness, guitar_level;
  /* Optional output pickup taps/voice, before the NAM/IR chain. */
  int guitar_pickup;         /* guitar.h pickup mode enum */
  int guitar_voice;          /* guitar.h resonant pickup voice enum */
  float guitar_pickup_tone;  /* 0..1 */
  int guitar_humbucker;
  /* Aliases in the guitar object for the Body Resonator rig controls. */
  int body_on, body_type;
  float body_mix;            /* 0..1 */
  /* Upright body knock, in DAW units: on 0/1, probability/level thousandths. */
  int slap_on, slap_probability, slap_level, slap_tone;
  unsigned int has_guitar, has_slap;
  uint64_t has_fx;              /* one presence bit per NAM_RIG_* index */
} nam_chain_cfg;

/* 0 = ok, -1 = invalid config. */
int nam_cfg_parse(const char *buf, int len, nam_chain_cfg *cfg);

#endif
