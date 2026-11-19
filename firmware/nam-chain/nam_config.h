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
} nam_chain_cfg;

/* 0 = ok, -1 = invalid config. */
int nam_cfg_parse(const char *buf, int len, nam_chain_cfg *cfg);

#endif
