#ifndef NAM_MODEL_H
#define NAM_MODEL_H

#include "vibe.h"

/* Static-memory limits. They are compile-time on purpose: Vibe firmware has no heap. */
#define NAM_SLOTS             4
#define NAM_BANKS             2
#define NAM_MAX_FILE         (1024 * 1024)
#define NAM_MAX_WEIGHTS      32768
#define NAM_MAX_LAYER_ARRAYS 4
#define NAM_MAX_LAYERS       12
#define NAM_MAX_CHANNELS     32
#define NAM_MAX_HEAD_SIZE    16
#define NAM_MAX_HEAD_KERNELS 4
#define NAM_MAX_FILMS        256
#define NAM_MAX_FCS          320
#define NAM_MAX_CONVS        72
#define NAM_BANK_POOL_FLOATS (192 * 1024)  /* 768 KiB per bank */
#define NAM_MAX_IR_TAPS      2048
#define NAM_MAX_NAME         64

enum {
  NAM_KIND_EMPTY = 0,
  NAM_KIND_WAVENET,
  NAM_KIND_LINEAR
};

enum {
  NAM_OK = 0,
  NAM_ERR_JSON = -1,
  NAM_ERR_ARCH = -2,
  NAM_ERR_CONFIG = -3,
  NAM_ERR_WEIGHTS = -4,
  NAM_ERR_MEMORY = -5,
  NAM_ERR_WAV = -6,
  NAM_ERR_RATE = -7
};

enum {
  NAM_ACT_TANH = 0,
  NAM_ACT_HARDTANH,
  NAM_ACT_FASTTANH,
  NAM_ACT_RELU,
  NAM_ACT_LEAKYRELU,
  NAM_ACT_PRELU,
  NAM_ACT_SIGMOID,
  NAM_ACT_SILU,
  NAM_ACT_HARDSWISH,
  NAM_ACT_LEAKYHARDTANH,
  NAM_ACT_SOFTSIGN,
  NAM_ACT_IDENTITY
};

enum { NAM_GATE_NONE = 0, NAM_GATE_GATED, NAM_GATE_BLENDED };

enum {
  NAM_FILM_CONV_PRE = 0,
  NAM_FILM_CONV_POST,
  NAM_FILM_MIXIN_PRE,
  NAM_FILM_MIXIN_POST,
  NAM_FILM_ACT_PRE,
  NAM_FILM_ACT_POST,
  NAM_FILM_LAYER1X1_POST,
  NAM_FILM_HEAD1X1_POST,
  NAM_FILM_COUNT
};

typedef struct {
  uint8_t type;
  float slope;
  float slopes[NAM_MAX_CHANNELS];
  int nslopes;
  float min, max, min_slope, max_slope;
} nam_act;

typedef struct {
  uint8_t active, shift, groups;
} nam_film_cfg;

typedef struct {
  uint16_t kernel, dilation;
  uint8_t gating, groups_in, groups_mixin;
  uint8_t layer1x1, head1x1, layer1x1_groups, head1x1_groups;
  uint16_t head1x1_out;
  nam_act act, secondary;
  nam_film_cfg film[NAM_FILM_COUNT];
  uint32_t conv_w, conv_b;
  uint32_t mixin_w;
  uint32_t layer1x1_w, layer1x1_b;
  uint32_t head1x1_w, head1x1_b;
  uint32_t film_w[NAM_FILM_COUNT], film_b[NAM_FILM_COUNT];
} nam_layer_desc;

typedef struct {
  uint16_t input_size, condition_size, head_size, head_output_size;
  uint16_t channels, bottleneck;
  uint8_t head_kernel, head_dilation, head_bias;
  uint8_t nlayers;
  uint32_t rechannel_w;
  uint32_t head_w, head_b;
  nam_layer_desc layers[NAM_MAX_LAYERS];
} nam_array_desc;

typedef struct {
  uint8_t in_ch, out_ch, channels, n;
  uint16_t kernels[NAM_MAX_HEAD_KERNELS];
  uint32_t w[NAM_MAX_HEAD_KERNELS], b[NAM_MAX_HEAD_KERNELS];
  nam_act act;
} nam_head_desc;

typedef struct {
  uint8_t kind;
  char name[NAM_MAX_NAME];
  float sr, head_scale;
  uint8_t in_ch, out_ch, narrays, with_head, bias;
  nam_array_desc arrays[NAM_MAX_LAYER_ARRAYS];
  nam_head_desc head;
  int weights, prewarm;
} nam_desc;

typedef struct {
  float *hist, *cw, *out;
  uint16_t in, out_ch, kernel, dilation, lookback, groups;
  uint8_t depthwise, bias;
  uint32_t w, b;
  int write_pos;
} nam_conv_rt;

typedef struct {
  float *out;
  uint16_t in, out_ch, groups;
  uint8_t depthwise, bias;
  uint32_t w, b;
} nam_fc_rt;

typedef struct {
  nam_fc_rt fc;
  float *out;
  uint8_t shift, dim;
} nam_film_rt;

typedef struct {
  int conv, mixin, layer1x1, head1x1;
  int film[NAM_FILM_COUNT];
  float *z, *next, *head;
} nam_layer_rt;

typedef struct {
  nam_desc d;
  float weights[NAM_MAX_WEIGHTS];

  float pool[NAM_BANK_POOL_FLOATS];
  float *pool_cur, *pool_end;
  nam_conv_rt convs[NAM_MAX_CONVS];
  int nconv;
  nam_fc_rt fcs[NAM_MAX_FCS];
  int nfcs;
  nam_film_rt films[NAM_MAX_FILMS];
  int nfilms;
  nam_layer_rt layer_rt[NAM_MAX_LAYER_ARRAYS][NAM_MAX_LAYERS];
  int rechannel[NAM_MAX_LAYER_ARRAYS], head_conv[NAM_MAX_LAYER_ARRAYS];
  int head_chain[NAM_MAX_HEAD_KERNELS];

  float *cond_in, *cond_out, *head_acc, *w1, *w2, *w3;
  float *layer_buf[2];

  float ir[NAM_MAX_IR_TAPS];
  /* Mirrored ring: the same sample is written at pos and pos + ir_len so the
   * FIR can read a contiguous, newest-first window without a modulo per tap. */
  float ir_hist[2 * NAM_MAX_IR_TAPS];
  int ir_len, ir_pos;
  float ir_bias;

  /* Sample-rate conversion for models trained at a rate other than the host's.
   * The model runs at d.sr; the host timeline is host_sr. rs_pos is the model
   * index of the current host sample, rs_k the next model sample to produce. */
  float host_sr;
  float rs_pos, rs_h, rs_xprev;
  float rs_y[8];
  int rs_k, rs_ready;
} nam_bank;

/* Called with one loaded bank; no host calls, safe from vibe_on_audio. */
void nam_process(nam_bank *b, float *buf, int frames);
void nam_reset_state(nam_bank *b);
int  nam_prewarm(nam_bank *b, int host_sr);
/* Estimated DSP load in weighted MACs per sample. Used by the audio guard. */
int  nam_cost(const nam_bank *b);

/* Builders and finalizers used by the media loader. */
void nam_bank_init(nam_bank *b, const char *name);
int  nam_parse_nam(nam_bank *b, const char *json, int len, float host_sr);
int  nam_parse_wav_ir(nam_bank *b, const uint8_t *wav, int len, float host_sr);
int  nam_layout_wavenet(nam_bank *b);
int  nam_alloc_runtime(nam_bank *b);
int  nam_layout_linear(nam_bank *b, int taps, float sr);

#endif
