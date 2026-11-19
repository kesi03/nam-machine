#ifndef NAM_CONFIG_H
#define NAM_CONFIG_H

#include "vibe.h"
#include "nam_model.h"

/* A whole eight-slot chain, parsed without allocation from a JSON file on
 * host media (or uploaded as bytes by the Editor page). Paths are relative to
 * the config file's folder unless they start with a media source key. */
typedef struct {
  char name[64];
  char file[NAM_SLOTS][VIBE_MEDIA_PATH];
  float level[NAM_SLOTS];
  unsigned char on[NAM_SLOTS];
  int chain;
  int slots;
  /* Optional post-chain tone / effects. Missing keys keep the defaults set
   * by cfg_init(), so old config files keep working unchanged. */
  float eq[3];          /* bass, mid, treble in dB */
  float gate;           /* dB threshold, -80 = off */
  float comp;
  float delay_mix, delay_ms, delay_fb;
  float mod_type, mod_rate, mod_depth, mod_mix;
  float reverb_mix, reverb_room;
  int fx_on;
} nam_chain_cfg;

/* 0 = ok, -1 = invalid config. */
int nam_cfg_parse(const char *buf, int len, nam_chain_cfg *cfg);

#endif
