#include "nam_model.h"
#include "nam_json.h"
#include "vibe_dsp.h"

/* Static-memory NAM loader/runtime.  The weight order follows
 * NeuralAmpModelerCore (wavenet/model.cpp, conv1d.cpp, dsp.cpp, linear.cpp).
 * Unsupported architectures/features are rejected instead of approximated. */

#define NAM_MAX_TMP (NAM_MAX_CHANNELS * 2)

static void zmem(void *p, int n)
{
  unsigned char *q = (unsigned char *)p;
  while (n-- > 0) *q++ = 0;
}

static int scpy(char *d, const char *s, int max)
{
  int n = 0;
  if (!d || max <= 0) return 0;
  if (!s) { d[0] = 0; return 0; }
  while (s[n] && n < max - 1) { d[n] = s[n]; n++; }
  d[n] = 0;
  return n;
}

static int smember(const char *obj, const char *key)
{
  const char *v = obj ? nj_member(obj, key) : 0;
  return v && !nj_is_null(v) ? 1 : 0;
}

static int gi(const char *obj, const char *key, int def, int *present)
{
  const char *v = obj ? nj_member(obj, key) : 0;
  int ok = 0, r;
  if (present) *present = 0;
  if (!v || nj_is_null(v)) return def;
  r = nj_int(v, &ok);
  if (!ok) return def;
  if (present) *present = 1;
  return r;
}

static float gf(const char *obj, const char *key, float def, int *present)
{
  const char *v = obj ? nj_member(obj, key) : 0;
  int ok = 0;
  float r;
  if (present) *present = 0;
  if (!v || nj_is_null(v)) return def;
  r = nj_num(v, &ok);
  if (!ok) return def;
  if (present) *present = 1;
  return r;
}

static int gb(const char *obj, const char *key, int def, int *present)
{
  const char *v = obj ? nj_member(obj, key) : 0;
  int ok = 0;
  if (present) *present = 0;
  if (!v || nj_is_null(v)) return def;
  def = nj_bool(v, def, &ok);
  if (present && ok) *present = 1;
  return def;
}

static int gstr(const char *obj, const char *key, char *dst, int max)
{
  const char *v = obj ? nj_member(obj, key) : 0;
  if (!v || !nj_is_string(v)) { dst[0] = 0; return 0; }
  if (nj_str(v, dst, max) < 0) { dst[0] = 0; return 0; }
  return 1;
}


/* ---- small local string helpers (no libc) ---------------------------------- */

static int seq(const char *a, const char *b)
{
  if (!a || !b) return 0;
  while (*a && *b) { if (*a != *b) return 0; a++; b++; }
  return *a == *b;
}

static void set_act(nam_act *a, int type)
{
  zmem(a, sizeof(*a));
  a->type = (uint8_t)type;
}

static int parse_act(const char *v, nam_act *a)
{
  char s[40], t[40];
  const char *type;
  int ok = 0, i;

  set_act(a, NAM_ACT_IDENTITY);
  if (!v || nj_is_null(v)) return 1;

  if (nj_is_string(v)) {
    if (nj_str(v, s, sizeof s) < 0) return 0;
    type = s;
  } else if (nj_is_object(v)) {
    if (!gstr(v, "type", t, sizeof t)) return 0;
    type = t;
  } else return 0;

  if (seq(type, "Tanh")) set_act(a, NAM_ACT_TANH);
  else if (seq(type, "Hardtanh")) set_act(a, NAM_ACT_HARDTANH);
  else if (seq(type, "Fasttanh")) set_act(a, NAM_ACT_FASTTANH);
  else if (seq(type, "ReLU")) set_act(a, NAM_ACT_RELU);
  else if (seq(type, "LeakyReLU")) { set_act(a, NAM_ACT_LEAKYRELU); a->slope = 0.01f; }
  else if (seq(type, "PReLU")) { set_act(a, NAM_ACT_PRELU); a->slope = 0.25f; }
  else if (seq(type, "Sigmoid")) set_act(a, NAM_ACT_SIGMOID);
  else if (seq(type, "SiLU") || seq(type, "Swish")) set_act(a, NAM_ACT_SILU);
  else if (seq(type, "Hardswish")) set_act(a, NAM_ACT_HARDSWISH);
  else if (seq(type, "LeakyHardTanh")) {
    set_act(a, NAM_ACT_LEAKYHARDTANH);
    a->min = -1.0f; a->max = 1.0f; a->min_slope = 0.01f; a->max_slope = 0.01f;
  }
  else if (seq(type, "Softsign")) set_act(a, NAM_ACT_SOFTSIGN);
  else if (seq(type, "Identity")) set_act(a, NAM_ACT_IDENTITY);
  else return 0;

  if (nj_is_object(v)) {
    if (a->type == NAM_ACT_LEAKYRELU || a->type == NAM_ACT_PRELU) {
      const char *slopes = nj_member(v, "negative_slopes");
      if (slopes && !nj_is_null(slopes)) {
        if (!nj_is_array(slopes)) return 0;
        a->nslopes = nj_float_array(slopes, a->slopes, NAM_MAX_CHANNELS);
        if (a->nslopes < 1) return 0;
      } else {
        a->slope = gf(v, "negative_slope", a->slope, &ok);
        (void)ok;
      }
    } else if (a->type == NAM_ACT_LEAKYHARDTANH) {
      a->min = gf(v, "min_val", a->min, 0);
      a->max = gf(v, "max_val", a->max, 0);
      a->min_slope = gf(v, "min_slope", a->min_slope, 0);
      a->max_slope = gf(v, "max_slope", a->max_slope, 0);
    }
  }
  (void)i;
  return 1;
}

/* Same curve as vd_tanh(), inlined: WaveNet calls it once per layer/sample. */
static inline float model_tanh(float x)
{
  float x2;
  if (x > 3.0f) return 1.0f;
  if (x < -3.0f) return -1.0f;
  x2 = x * x;
  return x * (27.0f + x2) / (27.0f + 9.0f * x2);
}

static float apply_act(const nam_act *a, float x, int ch)
{
  float ax, x2;
  switch (a->type) {
    case NAM_ACT_TANH: return model_tanh(x);
    case NAM_ACT_HARDTANH: return vd_clamp(x, -1.0f, 1.0f);
    case NAM_ACT_FASTTANH:
      ax = vd_absf(x); x2 = x * x;
      return (x * (2.45550750702956f + 2.45550750702956f * ax +
                   (0.893229853513558f + 0.821226666969744f * ax) * x2)) /
             (2.44506634652299f + (2.44506634652299f + x2) * vd_absf(x + 0.814642734961073f * x * ax));
    case NAM_ACT_RELU: return x > 0.0f ? x : 0.0f;
    case NAM_ACT_LEAKYRELU: return x > 0.0f ? x : a->slope * x;
    case NAM_ACT_PRELU: {
      float s = a->nslopes > 0 ? a->slopes[ch < a->nslopes ? ch : a->nslopes - 1] : a->slope;
      return x > 0.0f ? x : s * x;
    }
    case NAM_ACT_SIGMOID: return 1.0f / (1.0f + vd_exp2(-x * 1.4426950408889634f));
    case NAM_ACT_SILU: return x / (1.0f + vd_exp2(-x * 1.4426950408889634f));
    case NAM_ACT_HARDSWISH: return x * vd_clamp((x + 3.0f) / 6.0f, 0.0f, 1.0f);
    case NAM_ACT_LEAKYHARDTANH:
      if (x < a->min) return (x - a->min) * a->min_slope + a->min;
      if (x > a->max) return (x - a->max) * a->max_slope + a->max;
      return x;
    case NAM_ACT_SOFTSIGN: return x / (1.0f + vd_absf(x));
    default: return x;
  }
}

/* ---- weight counts / ordered offsets --------------------------------------- */

static int conv1d_count(int in, int out, int kernel, int groups, int bias)
{
  int per_group_in = in / groups, per_group_out = out / groups;
  return groups * per_group_out * per_group_in * kernel + (bias ? out : 0);
}

static int fc_count(int in, int out, int groups, int bias)
{
  int per_group_in = in / groups, per_group_out = out / groups;
  return groups * per_group_out * per_group_in + (bias ? out : 0);
}

static int film_active(const char *layer, const char *key)
{
  const char *v = layer ? nj_member(layer, key) : 0;
  int present = 0;
  if (!v || nj_is_null(v) || (nj_is_bool(v) && !nj_bool(v, 0, 0))) return 0;
  if (nj_is_object(v)) return gb(v, "active", 1, &present);
  return 1;
}

static int take_fc(int *wpos, int in, int out, int groups, int bias, uint32_t *off, uint32_t *boff)
{
  int n = fc_count(in, out, groups, bias);
  if (n < 0 || *wpos + n > NAM_MAX_WEIGHTS) return NAM_ERR_WEIGHTS;
  *off = (uint32_t)*wpos;
  if (boff) *boff = (uint32_t)(*wpos + n - (bias ? out : 0));
  *wpos += n;
  return NAM_OK;
}

static int take_conv(int *wpos, int in, int out, int kernel, int groups, int bias, uint32_t *off, uint32_t *boff)
{
  int n = conv1d_count(in, out, kernel, groups, bias);
  if (n < 0 || *wpos + n > NAM_MAX_WEIGHTS) return NAM_ERR_WEIGHTS;
  *off = (uint32_t)*wpos;
  *boff = (uint32_t)(*wpos + n - (bias ? out : 0));
  *wpos += n;
  return NAM_OK;
}

/* ---- WaveNet config -------------------------------------------------------- */

static int parse_act_array(const char *v, int n, nam_act *dst)
{
  int i;
  if (!v || nj_is_null(v)) return 0;
  if (nj_is_array(v)) {
    if (nj_len(v) != n) return 0;
    for (i = 0; i < n; i++) if (!parse_act(nj_elem(v, i), &dst[i])) return 0;
    return 1;
  }
  if (!parse_act(v, &dst[0])) return 0;
  for (i = 1; i < n; i++) dst[i] = dst[0];
  return 1;
}

static int parse_gating(const char *layer, int nlayers, uint8_t *modes, nam_act *secondary)
{
  char s[32];
  const char *v = layer ? nj_member(layer, "gating_mode") : 0;
  const char *sec = layer ? nj_member(layer, "secondary_activation") : 0;
  int i, present, gated;

  for (i = 0; i < nlayers; i++) modes[i] = NAM_GATE_NONE;

  if (v && !nj_is_null(v)) {
    if (nj_is_array(v)) {
      if (nj_len(v) != nlayers) return 0;
      for (i = 0; i < nlayers; i++) {
        if (nj_str(nj_elem(v, i), s, sizeof s) < 0) return 0;
        if (seq(s, "none")) modes[i] = NAM_GATE_NONE;
        else if (seq(s, "gated")) modes[i] = NAM_GATE_GATED;
        else return 0; /* blended is not supported yet */
      }
    } else {
      if (nj_str(v, s, sizeof s) < 0) return 0;
      if (seq(s, "none")) gated = 0;
      else if (seq(s, "gated")) gated = 1;
      else return 0;
      for (i = 0; i < nlayers; i++) modes[i] = gated ? NAM_GATE_GATED : NAM_GATE_NONE;
    }
  } else {
    gated = gb(layer, "gated", 0, &present);
    if (gated) for (i = 0; i < nlayers; i++) modes[i] = NAM_GATE_GATED;
  }

  for (i = 0; i < nlayers; i++) {
    set_act(&secondary[i], NAM_ACT_SIGMOID);
    if (modes[i] == NAM_GATE_NONE) continue;
    if (sec && !nj_is_null(sec)) {
      const char *sv = nj_is_array(sec) ? nj_elem(sec, i) : sec;
      if (!parse_act(sv, &secondary[i])) return 0;
    }
  }
  return 1;
}

static int parse_layer_head(const char *layer, nam_array_desc *ad)
{
  const char *h = nj_member(layer, "head");
  int present = 0;

  if (h && !nj_is_null(h)) {
    if (!nj_is_object(h)) return 0;
    ad->head_size = (uint16_t)gi(h, "out_channels", 0, &present);
    if (!present || ad->head_size == 0) return 0;
    ad->head_kernel = (uint8_t)gi(h, "kernel_size", 1, &present);
    if (!present || ad->head_kernel == 0) return 0;
    ad->head_dilation = (uint8_t)gi(h, "head_dilation", 1, 0);
    if (ad->head_dilation == 0) return 0;
    ad->head_bias = (uint8_t)(gb(h, "bias", 0, 0) ? 1 : 0);
  } else {
    ad->head_size = (uint16_t)gi(layer, "head_size", 0, &present);
    if (!present || ad->head_size == 0) return 0;
    ad->head_kernel = 1;
    ad->head_dilation = 1;
    ad->head_bias = (uint8_t)(gb(layer, "head_bias", 0, 0) ? 1 : 0);
  }
  return 1;
}

static int parse_post_head(const char *config, nam_desc *d, int *wpos)
{
  const char *h = nj_member(config, "head");
  nam_head_desc *hd = &d->head;
  int present = 0, i, in, out, k, r;

  if (!h || nj_is_null(h)) { d->with_head = 0; return NAM_OK; }
  if (!nj_is_object(h)) return NAM_ERR_CONFIG;
  d->with_head = 1;

  in = d->arrays[d->narrays - 1].head_size;
  if (smember(h, "in_channels")) {
    int legacy = gi(h, "in_channels", 0, &present);
    if (present && legacy != in) return NAM_ERR_CONFIG;
  }
  hd->channels = (uint8_t)gi(h, "channels", 0, &present);
  if (!present || hd->channels == 0 || hd->channels > NAM_MAX_CHANNELS) return NAM_ERR_CONFIG;
  hd->out_ch = (uint8_t)gi(h, "out_channels", 0, &present);
  if (!present || hd->out_ch == 0 || hd->out_ch > NAM_MAX_CHANNELS) return NAM_ERR_CONFIG;

  {
    const char *ks = nj_member(h, "kernel_sizes");
    int n = nj_is_array(ks) ? nj_len(ks) : 0;
    if (n < 1 || n > NAM_MAX_HEAD_KERNELS) return NAM_ERR_CONFIG;
    hd->n = (uint8_t)n;
    for (i = 0; i < n; i++) {
      int ok = 0;
      k = nj_int(nj_elem(ks, i), &ok);
      if (!ok || k < 1 || k > 64) return NAM_ERR_CONFIG;
      hd->kernels[i] = (uint16_t)k;
    }
  }
  if (!parse_act(nj_member(h, "activation"), &hd->act)) return NAM_ERR_CONFIG;

  in = d->arrays[d->narrays - 1].head_size;
  for (i = 0; i < hd->n; i++) {
    out = (i + 1 == hd->n) ? hd->out_ch : hd->channels;
    r = take_conv(wpos, in, out, hd->kernels[i], 1, 1, &hd->w[i], &hd->b[i]);
    if (r != NAM_OK) return r;
    in = out;
  }
  d->out_ch = (uint8_t)hd->out_ch;
  return NAM_OK;
}

static int parse_wavenet(const char *config, nam_desc *d)
{
  const char *layers = nj_member(config, "layers");
  int nlayers_arrays, a, l, i, present, wpos = 0, r;
  static const char *const film_keys[NAM_FILM_COUNT] = {
    "conv_pre_film", "conv_post_film", "input_mixin_pre_film", "input_mixin_post_film",
    "activation_pre_film", "activation_post_film", "layer1x1_post_film", "head1x1_post_film"
  };

  if (!layers || !nj_is_array(layers)) return NAM_ERR_CONFIG;
  nlayers_arrays = nj_len(layers);
  if (nlayers_arrays < 1 || nlayers_arrays > NAM_MAX_LAYER_ARRAYS) return NAM_ERR_CONFIG;
  d->narrays = (uint8_t)nlayers_arrays;
  d->kind = NAM_KIND_WAVENET;
  d->in_ch = (uint8_t)gi(config, "in_channels", 1, 0);
  if (d->in_ch != 1) return NAM_ERR_ARCH;
  d->head_scale = gf(config, "head_scale", 1.0f, 0);

  for (a = 0; a < nlayers_arrays; a++) {
    const char *lc = nj_elem(layers, a);
    nam_array_desc *ad = &d->arrays[a];
    int dil[NAM_MAX_LAYERS], kernel[NAM_MAX_LAYERS];
    uint8_t gating[NAM_MAX_LAYERS];
    nam_act acts[NAM_MAX_LAYERS], secondary[NAM_MAX_LAYERS];
    int nlay, kernel_single = 0;
    const char *ks, *dils, *acts_json;
    int film_on = 0;

    if (!lc || !nj_is_object(lc)) return NAM_ERR_CONFIG;
    ad->input_size = (uint16_t)gi(lc, "input_size", 0, &present);
    if (!present || ad->input_size == 0 || ad->input_size > NAM_MAX_CHANNELS) return NAM_ERR_CONFIG;
    ad->condition_size = (uint16_t)gi(lc, "condition_size", 1, 0);
    if (ad->condition_size != 1) return NAM_ERR_ARCH; /* no condition DSP support */
    ad->channels = (uint16_t)gi(lc, "channels", 0, &present);
    if (!present || ad->channels == 0 || ad->channels > NAM_MAX_CHANNELS) return NAM_ERR_CONFIG;
    ad->bottleneck = (uint16_t)gi(lc, "bottleneck", ad->channels, 0);
    if (ad->bottleneck == 0 || ad->bottleneck > NAM_MAX_CHANNELS) return NAM_ERR_CONFIG;
    if (!parse_layer_head(lc, ad)) return NAM_ERR_CONFIG;
    ad->head_output_size = ad->bottleneck;

    dils = nj_member(lc, "dilations");
    if (!dils || !nj_is_array(dils)) return NAM_ERR_CONFIG;
    nlay = nj_len(dils);
    if (nlay < 1 || nlay > NAM_MAX_LAYERS) return NAM_ERR_CONFIG;
    ad->nlayers = (uint8_t)nlay;
    for (i = 0; i < nlay; i++) {
      int ok = 0;
      dil[i] = nj_int(nj_elem(dils, i), &ok);
      if (!ok || dil[i] < 1 || dil[i] > 4096) return NAM_ERR_CONFIG;
    }

    ks = nj_member(lc, "kernel_sizes");
    if (ks && !nj_is_null(ks)) {
      if (!nj_is_array(ks) || nj_len(ks) != nlay) return NAM_ERR_CONFIG;
      for (i = 0; i < nlay; i++) {
        int ok = 0;
        kernel[i] = nj_int(nj_elem(ks, i), &ok);
        if (!ok || kernel[i] < 1 || kernel[i] > 64) return NAM_ERR_CONFIG;
      }
    } else {
      kernel_single = gi(lc, "kernel_size", 0, &present);
      if (!present || kernel_single < 1 || kernel_single > 64) return NAM_ERR_CONFIG;
      for (i = 0; i < nlay; i++) kernel[i] = kernel_single;
    }

    acts_json = nj_member(lc, "activation");
    if (!acts_json || !parse_act_array(acts_json, nlay, acts)) return NAM_ERR_CONFIG;
    if (!parse_gating(lc, nlay, gating, secondary)) return NAM_ERR_CONFIG;

    for (i = 0; i < NAM_FILM_COUNT; i++) film_on |= film_active(lc, film_keys[i]);
    if (film_on) return NAM_ERR_ARCH;  /* keep ARCH */

    r = take_fc(&wpos, ad->input_size, ad->channels, 1, 0, &ad->rechannel_w, 0);
    if (r != NAM_OK) return r;

    for (l = 0; l < nlay; l++) {
      nam_layer_desc *ld = &ad->layers[l];
      int groups_in = gi(lc, "groups_input", 1, 0);
      int groups_mix = gi(lc, "groups_input_mixin", 1, 0);
      int layer1x1 = 1, head1x1 = 0, head1x1_out = ad->channels;

      zmem(ld, sizeof(*ld));
      ld->kernel = (uint16_t)kernel[l];
      ld->dilation = (uint16_t)dil[l];
      ld->act = acts[l];
      ld->gating = gating[l];
      ld->secondary = secondary[l];

      {
        const char *l1 = nj_member(lc, "layer1x1");
        if (l1 && !nj_is_null(l1)) {
          if (!nj_is_object(l1)) return NAM_ERR_CONFIG;
          layer1x1 = gb(l1, "active", 1, 0);
          ld->layer1x1_groups = (uint8_t)gi(l1, "groups", 1, 0);
        } else ld->layer1x1_groups = 1;
      }
      {
        const char *h1 = nj_member(lc, "head1x1");
        if (h1 && !nj_is_null(h1)) {
          if (!nj_is_object(h1)) return NAM_ERR_CONFIG;
          head1x1 = gb(h1, "active", 0, 0);
          head1x1_out = gi(h1, "out_channels", ad->channels, 0);
          ld->head1x1_groups = (uint8_t)gi(h1, "groups", 1, 0);
        } else ld->head1x1_groups = 1;
      }
      ld->layer1x1 = (uint8_t)(layer1x1 ? 1 : 0);
      ld->head1x1 = (uint8_t)(head1x1 ? 1 : 0);
      ld->head1x1_out = (uint16_t)head1x1_out;
      if (head1x1 && (ld->head1x1_out == 0 || ld->head1x1_out > NAM_MAX_CHANNELS)) return NAM_ERR_CONFIG;

      if (groups_in < 1 || ad->channels % groups_in) return NAM_ERR_CONFIG;
      if (groups_mix < 1 || ad->condition_size % groups_mix) return NAM_ERR_CONFIG;
      if (!ld->layer1x1_groups || ad->bottleneck % ld->layer1x1_groups) return NAM_ERR_CONFIG;
      if (ld->head1x1 && (!ld->head1x1_groups || ad->bottleneck % ld->head1x1_groups)) return NAM_ERR_CONFIG;
      ld->groups_in = (uint8_t)groups_in;
      ld->groups_mixin = (uint8_t)groups_mix;
      if (ld->head1x1) ad->head_output_size = ld->head1x1_out;
      if (ad->head_output_size > NAM_MAX_CHANNELS) return NAM_ERR_CONFIG;

      r = take_conv(&wpos, ad->channels, ld->gating ? 2 * ad->bottleneck : ad->bottleneck,
                    kernel[l], groups_in, 1, &ld->conv_w, &ld->conv_b);
      if (r != NAM_OK) return r;
      r = take_fc(&wpos, ad->condition_size, ld->gating ? 2 * ad->bottleneck : ad->bottleneck,
                  groups_mix, 0, &ld->mixin_w, 0);
      if (r != NAM_OK) return r;
      if (ld->layer1x1) {
        r = take_fc(&wpos, ad->bottleneck, ad->channels, ld->layer1x1_groups, 1,
                    &ld->layer1x1_w, &ld->layer1x1_b);
        if (r != NAM_OK) return r;
      }
      if (ld->head1x1) {
        r = take_fc(&wpos, ad->bottleneck, ld->head1x1_out, ld->head1x1_groups, 1,
                    &ld->head1x1_w, &ld->head1x1_b);
        if (r != NAM_OK) return r;
      }
    }

    r = take_conv(&wpos, ad->head_output_size, ad->head_size, ad->head_kernel, 1, ad->head_bias,
                  &ad->head_w, &ad->head_b);
    if (r != NAM_OK) return r;
  }

  r = parse_post_head(config, d, &wpos);
  if (r != NAM_OK) return r;
  if (wpos + 1 > NAM_MAX_WEIGHTS) return NAM_ERR_WEIGHTS;
  d->weights = wpos + 1; /* final float is head_scale */
  d->prewarm = 1;
  for (a = 0; a < d->narrays; a++) {
    for (l = 0; l < d->arrays[a].nlayers; l++) {
      const nam_layer_desc *ld = &d->arrays[a].layers[l];
      d->prewarm += (int)ld->dilation * ((int)ld->kernel - 1);
    }
    d->prewarm += (int)d->arrays[a].head_dilation * ((int)d->arrays[a].head_kernel - 1);
  }
  if (d->with_head) {
    for (i = 0; i < d->head.n; i++) d->prewarm += d->head.kernels[i] - 1;
  }
  return NAM_OK;
}

/* ---- Linear config --------------------------------------------------------- */

static int parse_linear(const char *config, nam_desc *d)
{
  int present_rf = 0, present_bias = 0;
  int rf = gi(config, "receptive_field", 0, &present_rf);
  int bias = gb(config, "bias", 0, &present_bias);
  int in = gi(config, "in_channels", 1, 0);
  int out = gi(config, "out_channels", 1, 0);

  if (!present_rf || !present_bias || rf < 1 || rf > NAM_MAX_IR_TAPS) return NAM_ERR_CONFIG;
  if (in != 1 || out != 1) return NAM_ERR_ARCH;
  d->kind = NAM_KIND_LINEAR;
  d->in_ch = 1;
  d->out_ch = 1;
  d->bias = (uint8_t)(bias ? 1 : 0);
  d->weights = rf + (bias ? 1 : 0);
  d->prewarm = rf;
  return NAM_OK;
}

/* ---- public bank/parser API ------------------------------------------------ */

void nam_bank_init(nam_bank *b, const char *name)
{
  zmem(b, sizeof(*b));
  scpy(b->d.name, name ? name : "", NAM_MAX_NAME);
  b->pool_cur = b->pool;
  b->pool_end = b->pool + NAM_BANK_POOL_FLOATS;
}

int nam_parse_nam(nam_bank *b, const char *json, int len, float host_sr)
{
  nam_json j;
  const char *root, *config, *weights;
  char s[32], name[NAM_MAX_NAME];
  int ok = 0, count, i, r, present = 0;
  float model_sr;

  if (!b || !json || len <= 0) return NAM_ERR_JSON;
  nj_init(&j, json, len);
  if (!nj_valid(&j)) return NAM_ERR_JSON;
  root = nj_root(&j);
  if (!root || !nj_is_object(root)) return NAM_ERR_JSON;

  model_sr = gf(root, "sample_rate", 0.0f, &present);
  if (!present || model_sr <= 0.0f) model_sr = host_sr;  /* old NAMs without a rate */

  if (smember(root, "metadata")) {
    const char *meta = nj_member(root, "metadata");
    if (meta && nj_is_object(meta) && gstr(meta, "name", name, sizeof name) && name[0]) {
      scpy(b->d.name, name, NAM_MAX_NAME);
    }
  }

  if (!gstr(root, "architecture", s, sizeof s)) return NAM_ERR_ARCH;
  config = nj_member(root, "config");
  weights = nj_member(root, "weights");
  if (!config || !nj_is_object(config) || !weights || !nj_is_array(weights)) return NAM_ERR_CONFIG;

  if (seq(s, "WaveNet")) r = parse_wavenet(config, &b->d);
  else if (seq(s, "Linear")) r = parse_linear(config, &b->d);
  else return NAM_ERR_ARCH;
  if (r != NAM_OK) return r;

  count = nj_float_array(weights, b->weights, NAM_MAX_WEIGHTS);
  if (count != b->d.weights) return NAM_ERR_WEIGHTS;
  b->d.sr = model_sr;                    /* the model runs at its own rate */
  b->host_sr = host_sr;                  /* nam_process() converts to/from it */

  if (b->d.kind == NAM_KIND_WAVENET) {
    b->d.head_scale = b->weights[count - 1];
  } else {
    /* NAM IR coefficients are oldest-to-newest; our FIR state uses newest-first. */
    int rf = count - (b->d.bias ? 1 : 0);
    for (i = 0; i < rf / 2; i++) {
      float t = b->weights[i];
      b->weights[i] = b->weights[rf - 1 - i];
      b->weights[rf - 1 - i] = t;
    }
    b->ir_len = rf;
    b->ir_bias = b->d.bias ? b->weights[rf] : 0.0f;
    for (i = 0; i < rf; i++) b->ir[i] = b->weights[i];
  }
  (void)ok;
  return NAM_OK;
}

static uint32_t rd_le(const uint8_t *p, int n)
{
  uint32_t v = 0;
  int i;
  for (i = 0; i < n; i++) v |= (uint32_t)p[i] << (8 * i);
  return v;
}

static int fourcc(const uint8_t *p, const char *s)
{
  int i;
  for (i = 0; i < 4; i++) if (p[i] != (uint8_t)s[i]) return 0;
  return 1;
}

static float wav_sample(const uint8_t *p, int fmt, int bits)
{
  uint32_t raw = rd_le(p, bits / 8);
  if (fmt == 3 && bits == 32) {
    float f;
    unsigned char *q = (unsigned char *)&f;
    q[0] = p[0]; q[1] = p[1]; q[2] = p[2]; q[3] = p[3];
    return f;
  }
  if (bits == 16) return (float)((int16_t)raw) / 32768.0f;
  if (bits == 24) {
    int32_t v = (int32_t)raw;
    if (v & 0x800000) v |= (int32_t)0xFF000000;
    return (float)v / 8388608.0f;
  }
  return (float)((int32_t)raw) / 2147483648.0f;
}

int nam_parse_wav_ir(nam_bank *b, const uint8_t *wav, int len, float host_sr)
{
  uint64_t pos, end, data_pos = 0;
  uint32_t fmt = 0, channels = 0, rate = 0, bits = 0, align = 0, data_size = 0;
  int have_fmt = 0, have_data = 0, i, n, out;
  double ratio;

  if (!b || !wav || len < 12 || !fourcc(wav, "RIFF") || !fourcc(wav + 8, "WAVE")) return NAM_ERR_WAV;
  end = (uint64_t)rd_le(wav + 4, 4) + 8u;
  if (end < 12) return NAM_ERR_WAV;
  /* Some exports declare a RIFF size one byte larger than the file when the
   * final data chunk has an odd length and the pad byte is omitted. Clamp to
   * the bytes we actually have instead of rejecting the file. */
  if (end > (uint64_t)len) end = (uint64_t)len;

  pos = 12;
  while (pos + 8 <= end) {
    uint32_t size = rd_le(wav + pos + 4, 4);
    uint64_t body = pos + 8, padded = (uint64_t)size + (size & 1u);
    if (size > end - body) return NAM_ERR_WAV;
    if (padded > end - body) padded = end - body;
    if (fourcc(wav + pos, "fmt ")) {
      if (have_fmt || size < 16) return NAM_ERR_WAV;
      fmt = rd_le(wav + body, 2);
      channels = rd_le(wav + body + 2, 2);
      rate = rd_le(wav + body + 4, 4);
      align = rd_le(wav + body + 12, 2);
      bits = rd_le(wav + body + 14, 2);
      if (fmt == 0xFFFE && size >= 40) {
        fmt = rd_le(wav + body + 24, 4);
        bits = rd_le(wav + body + 18, 2);
      }
      if (channels != 1 || rate == 0 || align != channels * (bits / 8)) return NAM_ERR_WAV;
      if (!((fmt == 1 && (bits == 16 || bits == 24 || bits == 32)) || (fmt == 3 && bits == 32)))
        return NAM_ERR_WAV;
      have_fmt = 1;
    } else if (fourcc(wav + pos, "data")) {
      if (!have_fmt || have_data) return NAM_ERR_WAV;
      data_pos = body;
      data_size = size;
      have_data = 1;
    }
    pos = body + padded;
  }
  if (!have_data || data_size == 0 || data_size % align) return NAM_ERR_WAV;

  n = (int)(data_size / align);
  ratio = (double)host_sr / (double)rate;
  out = (int)((double)n * ratio + 0.5);
  if (out < 1) out = 1;
  if (out > NAM_MAX_IR_TAPS) out = NAM_MAX_IR_TAPS;
  for (i = 0; i < out; i++) {
    double pos = (double)i * (double)rate / (double)host_sr;
    int s0 = (int)pos, s1;
    float frac = (float)(pos - (double)s0), v0, v1;
    if (s0 >= n) s0 = n - 1;
    s1 = s0 + 1;
    if (s1 >= n) s1 = s0;
    v0 = wav_sample(wav + data_pos + (uint64_t)s0 * align, (int)fmt, (int)bits);
    v1 = wav_sample(wav + data_pos + (uint64_t)s1 * align, (int)fmt, (int)bits);
    b->ir[i] = v0 + (v1 - v0) * frac;
  }
  /* Many cabinet IRs begin with inaudible silence. Dropping that lead-in
   * removes avoidable latency without changing the tone. */
  {
    float peak = 0.0f;
    int skip = 0, keep;
    for (i = 0; i < out; i++) {
      float a = b->ir[i] >= 0.0f ? b->ir[i] : -b->ir[i];
      if (a > peak) peak = a;
    }
    if (peak > 1.0e-6f) {
      while (skip < out) {
        float a = b->ir[skip] >= 0.0f ? b->ir[skip] : -b->ir[skip];
        if (a > peak * 0.01f) break;
        skip++;
      }
      if (skip > 0 && skip < out) {
        keep = out - skip;
        for (i = 0; i < keep; i++) b->ir[i] = b->ir[skip + i];
        out = keep;
      }
    }
  }
  for (i = 0; i < out / 2; i++) {
    float t = b->ir[i];
    b->ir[i] = b->ir[out - 1 - i];
    b->ir[out - 1 - i] = t;
  }

  b->d.kind = NAM_KIND_LINEAR;
  b->d.in_ch = 1;
  b->d.out_ch = 1;
  b->d.sr = host_sr;                     /* IRs are resampled once, here */
  b->host_sr = host_sr;
  b->d.bias = 0;
  b->d.weights = 0;
  b->d.prewarm = out;
  b->ir_len = out;
  b->ir_bias = 0.0f;
  return NAM_OK;
}

/* ---- static runtime layout ------------------------------------------------- */

static float *pool_alloc(nam_bank *b, int n)
{
  float *p;
  if (n < 0 || b->pool_cur + n > b->pool_end) return 0;
  p = b->pool_cur;
  b->pool_cur += n;
  return p;
}

static int add_conv(nam_bank *b, int in, int out, int kernel, int dilation, int groups,
                    int bias, uint32_t woff, uint32_t boff, int *idx)
{
  nam_conv_rt *c;
  int storage;
  if (b->nconv >= NAM_MAX_CONVS) return NAM_ERR_MEMORY;
  if (in <= 0 || out <= 0 || kernel <= 0 || dilation <= 0 || groups <= 0) return NAM_ERR_CONFIG;
  if (in % groups || out % groups) return NAM_ERR_CONFIG;
  c = &b->convs[b->nconv++];
  c->in = (uint16_t)in;
  c->out_ch = (uint16_t)out;
  c->kernel = (uint16_t)kernel;
  c->dilation = (uint16_t)dilation;
  c->groups = (uint16_t)groups;
  c->lookback = (uint16_t)((kernel - 1) * dilation);
  c->depthwise = (uint8_t)(groups == in && in == out ? 1 : 0);
  c->bias = (uint8_t)(bias ? 1 : 0);
  c->w = woff;
  c->b = boff;
  /* One block plus the lookback. nam_process() copies the tail back to the
   * head after each block, so conv_run() never needs a modulo on every tap. */
  storage = c->lookback + VIBE_MAX_BLOCK;
  c->hist = pool_alloc(b, in * storage);
  if (!c->hist) return NAM_ERR_MEMORY;
  /* Repack weights kernel-first so the inner loop reads contiguous memory.
   * NAM stores them as [group][out][in][kernel]. */
  {
    int op = out / groups, ip = in / groups;
    int n = groups * op * ip * kernel;
    int g, o, i, k;
    c->cw = pool_alloc(b, n);
    if (!c->cw) return NAM_ERR_MEMORY;
    for (g = 0; g < groups; g++) {
      for (o = 0; o < op; o++) {
        for (i = 0; i < ip; i++) {
          for (k = 0; k < kernel; k++) {
            c->cw[((k * groups + g) * op + o) * ip + i] =
              b->weights[woff + ((g * op + o) * ip + i) * kernel + k];
          }
        }
      }
    }
  }
  c->write_pos = c->lookback;
  *idx = b->nconv - 1;
  return NAM_OK;
}

static int add_fc(nam_bank *b, int in, int out, int groups, int bias, uint32_t woff, uint32_t boff, int *idx)
{
  nam_fc_rt *f;
  if (b->nfcs >= NAM_MAX_FCS) return NAM_ERR_MEMORY;
  if (in <= 0 || out <= 0 || groups <= 0 || in % groups || out % groups) return NAM_ERR_CONFIG;
  f = &b->fcs[b->nfcs++];
  f->in = (uint16_t)in;
  f->out_ch = (uint16_t)out;
  f->groups = (uint16_t)groups;
  f->depthwise = (uint8_t)(groups == in && in == out ? 1 : 0);
  f->bias = (uint8_t)(bias ? 1 : 0);
  f->w = woff;
  f->b = boff;
  *idx = b->nfcs - 1;
  return NAM_OK;
}

int nam_layout_wavenet(nam_bank *b) { return nam_alloc_runtime(b); }

int nam_layout_linear(nam_bank *b, int taps, float sr)
{
  (void)b; (void)taps; (void)sr;
  return NAM_OK;
}

int nam_alloc_runtime(nam_bank *b)
{
  nam_desc *d;
  int a, l, i, r, out, in, max_head = 1;

  if (!b) return NAM_ERR_CONFIG;
  d = &b->d;
  b->pool_cur = b->pool;
  b->nconv = 0;
  b->nfcs = 0;
  b->nfilms = 0;

  if (d->kind == NAM_KIND_LINEAR) return NAM_OK;
  if (d->kind != NAM_KIND_WAVENET) return NAM_ERR_ARCH;

  for (a = 0; a < d->narrays; a++) {
    nam_array_desc *ad = &d->arrays[a];
    r = add_fc(b, ad->input_size, ad->channels, 1, 0, ad->rechannel_w, 0, &b->rechannel[a]);
    if (r != NAM_OK) return r;
    for (l = 0; l < ad->nlayers; l++) {
      nam_layer_desc *ld = &ad->layers[l];
      nam_layer_rt *lr = &b->layer_rt[a][l];
      out = ld->gating ? 2 * ad->bottleneck : ad->bottleneck;
      r = add_conv(b, ad->channels, out, ld->kernel, ld->dilation, ld->groups_in, 1,
                   ld->conv_w, ld->conv_b, &lr->conv);
      if (r != NAM_OK) return r;
      r = add_fc(b, ad->condition_size, out, ld->groups_mixin, 0, ld->mixin_w, 0, &lr->mixin);
      if (r != NAM_OK) return r;
      lr->z = pool_alloc(b, out > NAM_MAX_TMP ? out : NAM_MAX_TMP);
      lr->next = pool_alloc(b, ad->channels);
      if (!lr->z || !lr->next) return NAM_ERR_MEMORY;
      lr->head = 0;
      lr->layer1x1 = lr->head1x1 = -1;
      if (ld->layer1x1) {
        r = add_fc(b, ad->bottleneck, ad->channels, ld->layer1x1_groups, 1,
                   ld->layer1x1_w, ld->layer1x1_b, &lr->layer1x1);
        if (r != NAM_OK) return r;
      }
      if (ld->head1x1) {
        r = add_fc(b, ad->bottleneck, ld->head1x1_out, ld->head1x1_groups, 1,
                   ld->head1x1_w, ld->head1x1_b, &lr->head1x1);
        if (r != NAM_OK) return r;
      }
      for (i = 0; i < NAM_FILM_COUNT; i++) lr->film[i] = -1;
    }
    r = add_conv(b, ad->head_output_size, ad->head_size, ad->head_kernel, ad->head_dilation,
                 1, ad->head_bias, ad->head_w, ad->head_b, &b->head_conv[a]);
    if (r != NAM_OK) return r;
    b->layer_buf[a] = pool_alloc(b, ad->channels);
    if (!b->layer_buf[a]) return NAM_ERR_MEMORY;
    if (ad->head_output_size > max_head) max_head = ad->head_output_size;
  }

  if (d->with_head) {
    in = d->arrays[d->narrays - 1].head_size;
    for (i = 0; i < d->head.n; i++) {
      out = (i + 1 == d->head.n) ? d->head.out_ch : d->head.channels;
      r = add_conv(b, in, out, d->head.kernels[i], 1, 1, 1, d->head.w[i], d->head.b[i], &b->head_chain[i]);
      if (r != NAM_OK) return r;
      in = out;
    }
  }

  b->head_acc = pool_alloc(b, max_head > NAM_MAX_CHANNELS ? max_head : NAM_MAX_CHANNELS);
  b->w1 = pool_alloc(b, NAM_MAX_TMP);
  b->w2 = pool_alloc(b, NAM_MAX_TMP);
  b->w3 = pool_alloc(b, NAM_MAX_TMP);
  if (!b->head_acc || !b->w1 || !b->w2 || !b->w3) return NAM_ERR_MEMORY;
  return NAM_OK;
}

void nam_reset_state(nam_bank *b)
{
  int i, c, storage;
  if (!b) return;
  for (c = 0; c < b->nconv; c++) {
    nam_conv_rt *cv = &b->convs[c];
    storage = cv->lookback + VIBE_MAX_BLOCK;
    zmem(cv->hist, cv->in * storage);
    cv->write_pos = cv->lookback;
  }
  for (i = 0; i < NAM_MAX_LAYER_ARRAYS; i++) {
    int l;
    if (b->layer_buf[i]) zmem(b->layer_buf[i], b->d.arrays[i].channels);
    for (l = 0; l < NAM_MAX_LAYERS; l++) {
      nam_layer_rt *lr = &b->layer_rt[i][l];
      if (lr->z) zmem(lr->z, NAM_MAX_TMP);
      if (lr->next) zmem(lr->next, NAM_MAX_CHANNELS);
    }
  }
  if (b->head_acc) zmem(b->head_acc, NAM_MAX_CHANNELS);
  if (b->w1) zmem(b->w1, NAM_MAX_TMP);
  if (b->w2) zmem(b->w2, NAM_MAX_TMP);
  if (b->w3) zmem(b->w3, NAM_MAX_TMP);
  zmem(b->ir_hist, 2 * NAM_MAX_IR_TAPS);
  b->ir_pos = 0;
  zmem(b->rs_y, 8);
  b->rs_pos = 0.0f;
  b->rs_h = 0.0f;
  b->rs_xprev = 0.0f;
  b->rs_k = 0;
  b->rs_ready = 0;
}

/* ---- DSP ------------------------------------------------------------------- */

static void conv_run(nam_bank *b, const nam_conv_rt *c, const float *in, float *out)
{
  const float *w = b->weights;
  float *hist = c->hist;
  int in_ch = c->in, out_ch = c->out_ch, kernel = c->kernel;
  int groups = c->groups, op = out_ch / groups, ip = in_ch / groups;
  int storage = c->lookback + VIBE_MAX_BLOCK;
  int wp = c->write_pos, g, o, k, i, age, hp, base;
  int hpv[64];  /* tap positions depend only on k, not on the channel */
  float acc;

  for (i = 0; i < in_ch; i++) hist[wp * in_ch + i] = in[i];
  for (k = 0; k < kernel; k++) {
    age = c->dilation * (kernel - 1 - k);
    hp = wp - age;
    if (hp < 0) hp += storage;
    hpv[k] = hp;
  }

  if (groups == 1 && kernel == 1) {
    const float *ww = c->cw;
    base = wp * in_ch;
    for (o = 0; o < out_ch; o++, ww += ip) {
      acc = c->bias ? w[c->b + o] : 0.0f;
      for (i = 0; i < ip; i++) acc += ww[i] * hist[base + i];
      out[o] = acc;
    }
  } else if (c->depthwise) {
    for (g = 0; g < groups; g++) {
      const float *ww = c->cw + g;
      acc = c->bias ? w[c->b + g] : 0.0f;
      for (k = 0; k < kernel; k++, ww += groups)
        acc += ww[0] * hist[hpv[k] * in_ch + g];
      out[g] = acc;
    }
  } else if (groups == 1) {
    const int out_ip = out_ch * ip;
    for (o = 0; o < out_ch; o++) {
      acc = c->bias ? w[c->b + o] : 0.0f;
      for (k = 0, base = o * ip; k < kernel; k++, base += out_ip) {
        const float *ww = c->cw + base;
        int hb = hpv[k] * in_ch;
        for (i = 0; i < ip; i++) acc += ww[i] * hist[hb + i];
      }
      out[o] = acc;
    }
  } else {
    for (g = 0; g < groups; g++) {
      for (o = 0; o < op; o++) {
        acc = c->bias ? w[c->b + g * op + o] : 0.0f;
        for (k = 0; k < kernel; k++) {
          const float *ww = c->cw + ((k * groups + g) * op + o) * ip;
          base = hpv[k] * in_ch + g * ip;
          for (i = 0; i < ip; i++) acc += ww[i] * hist[base + i];
        }
        out[g * op + o] = acc;
      }
    }
  }

  /* nam_process() ends each block with nam_end_block(), which resets wp to
   * lookback. No modulo here: within a block wp stays below storage. */
  wp++;
  ((nam_conv_rt *)c)->write_pos = wp;
}

static void fc_run(nam_bank *b, const nam_fc_rt *f, const float *in, float *out)
{
  const float *w = b->weights;
  int groups = f->groups, op = f->out_ch / groups, ip = f->in / groups;
  int g, o, i, widx;
  float acc;

  if (groups == 1 && ip == 1) {
    const float *ww = w + f->w;
    const float x = in[0];
    for (o = 0; o < f->out_ch; o++) {
      acc = f->bias ? w[f->b + o] : 0.0f;
      out[o] = acc + ww[o] * x;
    }
    return;
  }
  if (groups == 1) {
    const float *ww = w + f->w;
    for (o = 0; o < f->out_ch; o++, ww += ip) {
      acc = f->bias ? w[f->b + o] : 0.0f;
      for (i = 0; i < ip; i++) acc += ww[i] * in[i];
      out[o] = acc;
    }
    return;
  }
  for (g = 0; g < groups; g++) {
    for (o = 0; o < op; o++) {
      acc = f->bias ? w[f->b + g * op + o] : 0.0f;
      widx = f->w + (g * op + o) * ip;
      for (i = 0; i < ip; i++) acc += w[widx + i] * in[g * ip + i];
      out[g * op + o] = acc;
    }
  }
}

static void wavenet_sample(nam_bank *b, float x, float *dst)
{
  nam_desc *d = &b->d;
  int a, l, i, ch, head_rows, conv_rows, prev_head_rows = 0;
  const float *in;

  for (a = 0; a < d->narrays; a++) {
    nam_array_desc *ad = &d->arrays[a];
    head_rows = ad->head_output_size;

    /* head_acc starts as the previous array's head outputs (post rechannel). */
    for (i = 0; i < head_rows; i++) {
      b->head_acc[i] = i < prev_head_rows ? b->w2[i] : 0.0f;
    }
    fc_run(b, &b->fcs[b->rechannel[a]], a == 0 ? &x : b->layer_buf[a - 1], b->w3);

    for (l = 0; l < ad->nlayers; l++) {
      nam_layer_desc *ld = &ad->layers[l];
      nam_layer_rt *lr = &b->layer_rt[a][l];
      conv_rows = ld->gating ? 2 * ad->bottleneck : ad->bottleneck;
      in = l == 0 ? b->w3 : b->layer_rt[a][l - 1].next;

      conv_run(b, &b->convs[lr->conv], in, lr->z);
      fc_run(b, &b->fcs[lr->mixin], &x, b->w1);
      for (i = 0; i < conv_rows; i++) lr->z[i] += b->w1[i];

      if (ld->gating) {
        for (i = 0; i < ad->bottleneck; i++) {
          lr->z[i] = apply_act(&ld->act, lr->z[i], i) * apply_act(&ld->secondary, lr->z[ad->bottleneck + i], i);
        }
      } else {
        for (i = 0; i < ad->bottleneck; i++) lr->z[i] = apply_act(&ld->act, lr->z[i], i);
      }

      if (lr->layer1x1 >= 0) {
        fc_run(b, &b->fcs[lr->layer1x1], lr->z, b->w2);
        for (ch = 0; ch < ad->channels; ch++) lr->next[ch] = in[ch] + b->w2[ch];
      } else {
        for (ch = 0; ch < ad->channels; ch++) lr->next[ch] = in[ch];
      }

      if (lr->head1x1 >= 0) {
        fc_run(b, &b->fcs[lr->head1x1], lr->z, b->cond_out);
        for (i = 0; i < ad->head_output_size; i++) b->head_acc[i] += b->cond_out[i];
      } else {
        for (i = 0; i < ad->head_output_size; i++) b->head_acc[i] += lr->z[i];
      }
    }

    for (ch = 0; ch < ad->channels; ch++) b->layer_buf[a][ch] = b->layer_rt[a][ad->nlayers - 1].next[ch];
    conv_run(b, &b->convs[b->head_conv[a]], b->head_acc, b->w2);
    for (i = 0; i < ad->head_size; i++) b->head_acc[i] = b->w2[i];
    prev_head_rows = ad->head_size;
  }

  if (d->with_head) {
    float *cur = b->w1, *next = b->w2, *tmp;
    int last_head = d->arrays[d->narrays - 1].head_size;
    for (i = 0; i < last_head; i++) cur[i] = b->head_acc[i] * d->head_scale;
    for (i = 0; i < d->head.n; i++) {
      int cin = i == 0 ? last_head : d->head.channels;
      for (ch = 0; ch < cin; ch++) cur[ch] = apply_act(&d->head.act, cur[ch], ch);
      conv_run(b, &b->convs[b->head_chain[i]], cur, next);
      tmp = cur; cur = next; next = tmp;
    }
    *dst = cur[0];
  } else {
    *dst = d->head_scale * b->head_acc[0];
  }
}

static void linear_sample(nam_bank *b, float x, float *dst)
{
  int len = b->ir_len, i, p = b->ir_pos;
  const float *h;
  float acc = b->ir_bias;
  if (len <= 0) { *dst = x; return; }
  b->ir_hist[p] = x;
  b->ir_hist[p + len] = x; /* mirror: one contiguous newest-first window */
  h = b->ir_hist + p + len;
  for (i = 0; i < len; i++) acc += b->ir[i] * h[-i];
  p++;
  if (p >= len) p = 0;
  b->ir_pos = p;
  *dst = acc;
}

/* Copy the newest lookback samples back to the start of each conv history so
 * the next block has a contiguous, branch-free delay line. */
static void nam_end_block(nam_bank *b)
{
  nam_conv_rt *cv;
  int c, row, ch, look, wp, src;
  for (c = 0; c < b->nconv; c++) {
    cv = &b->convs[c];
    look = cv->lookback;
    wp = cv->write_pos;
    if (look > 0) {
      src = wp - look;
      if (src < 0) src = 0;
      for (row = 0; row < look; row++) {
        const float *from = cv->hist + (src + row) * cv->in;
        float *to = cv->hist + row * cv->in;
        for (ch = 0; ch < cv->in; ch++) to[ch] = from[ch];
      }
    }
    cv->write_pos = look;
  }
}

/* Run the model at its own rate while the host consumes samples at host_sr.
 * Model input is interpolated from the last two host samples; model output is
 * interpolated back onto the host timeline. A ratio near 1 needs no extra
 * buffer beyond eight recent model outputs. */
static void nam_process_resampled(nam_bank *b, float *buf, int frames)
{
  float ratio = b->d.sr / b->host_sr, xprev, x;
  int i, since_end = 0;
  if (!b->rs_ready) {
    zmem(b->rs_y, 8);
    b->rs_pos = 0.0f;
    b->rs_h = 0.0f;
    b->rs_xprev = 0.0f;
    b->rs_k = 0;
    b->rs_ready = 1;
  }
  xprev = b->rs_xprev;
  for (i = 0; i < frames; i++) {
    float *p = buf + i;
    int need, f;
    float frac, y0, y1;
    x = *p;
    need = (int)b->rs_pos + 1;
    while (b->rs_k <= need) {
      float h = (float)b->rs_k / ratio;
      float t = h - (b->rs_h - 1.0f), xm, y;
      if (t < 0.0f) t = 0.0f;
      if (t > 1.0f) t = 1.0f;
      xm = xprev + (x - xprev) * t;
      if (b->d.kind == NAM_KIND_WAVENET) wavenet_sample(b, xm, &y);
      else linear_sample(b, xm, &y);
      b->rs_y[b->rs_k & 7] = y;
      b->rs_k++;
      /* Reset the delay lines only when the 256-frame history window is full,
       * not every 32 model samples: the copy costs more than the resampling. */
      if (++since_end >= VIBE_MAX_BLOCK) { nam_end_block(b); since_end = 0; }
    }
    f = (int)b->rs_pos;
    frac = b->rs_pos - f;
    y0 = b->rs_y[f & 7];
    y1 = b->rs_y[(f + 1) & 7];
    *p = y0 + (y1 - y0) * frac;
    b->rs_pos += ratio;
    b->rs_h += 1.0f;
    xprev = x;
  }
  b->rs_xprev = xprev;
  nam_end_block(b);
}

void nam_process(nam_bank *b, float *buf, int frames)
{
  int i, done;
  if (!b || !buf || frames <= 0) return;
  if (b->d.kind == NAM_KIND_EMPTY) return;
  if (b->host_sr > 0.0f && (b->d.sr > b->host_sr + 1.0f || b->d.sr < b->host_sr - 1.0f)) {
    nam_process_resampled(b, buf, frames);
    return;
  }
  done = 0;
  while (done < frames) {
    int n = frames - done;
    if (n > VIBE_MAX_BLOCK) n = VIBE_MAX_BLOCK;
    for (i = 0; i < n; i++) {
      float *p = buf + done + i;
      if (b->d.kind == NAM_KIND_WAVENET) wavenet_sample(b, *p, p);
      else linear_sample(b, *p, p);
    }
    nam_end_block(b);
    done += n;
  }
}

/* NAM caches the state left by zero prewarming: every convolution history is
 * filled with its last written sample so the first real audio sees a settled
 * delay line instead of a fresh zero one. */
static void nam_cache_prewarm(nam_bank *b)
{
  float sample[NAM_MAX_CHANNELS];
  int c, row, i;
  for (c = 0; c < b->nconv; c++) {
    nam_conv_rt *cv = &b->convs[c];
    int storage = cv->lookback + VIBE_MAX_BLOCK;
    int last = cv->write_pos > 0 ? cv->write_pos - 1 : storage - 1;
    for (i = 0; i < cv->in && i < NAM_MAX_CHANNELS; i++) {
      sample[i] = cv->hist[last * cv->in + i];
    }
    for (row = 0; row < storage; row++) {
      for (i = 0; i < cv->in && i < NAM_MAX_CHANNELS; i++) {
        cv->hist[row * cv->in + i] = sample[i];
      }
    }
    cv->write_pos = cv->lookback;
  }
}

int nam_prewarm(nam_bank *b, int host_sr)
{
  float zeros[VIBE_MAX_BLOCK];
  int left, n;
  (void)host_sr;
  if (!b) return NAM_ERR_CONFIG;
  zmem(zeros, sizeof zeros);
  nam_reset_state(b);
  left = b->d.prewarm;
  while (left > 0) {
    n = left > VIBE_MAX_BLOCK ? VIBE_MAX_BLOCK : left;
    nam_process(b, zeros, n);
    left -= n;
  }
  if (b->d.kind == NAM_KIND_WAVENET) nam_cache_prewarm(b);
  else nam_reset_state(b);
  return NAM_OK;
}

int nam_cost(const nam_bank *b)
{
  const nam_desc *d;
  long c = 0;
  int a, l, i, in, out;

  if (!b) return 0;
  d = &b->d;
  if (d->kind == NAM_KIND_LINEAR) {
    /* An FIR is memory-bound: weight each tap heavier than a WaveNet MAC. */
    c = (long)b->ir_len * 8;
  } else if (d->kind == NAM_KIND_WAVENET) {
    for (a = 0; a < d->narrays; a++) {
      const nam_array_desc *ad = &d->arrays[a];
      c += (long)ad->input_size * ad->channels;
      for (l = 0; l < ad->nlayers; l++) {
        const nam_layer_desc *ld = &ad->layers[l];
        out = ld->gating ? 2 * ad->bottleneck : ad->bottleneck;
        c += (long)ad->channels * out * ld->kernel;
        c += (long)ad->condition_size * out;
        c += out; /* gating / activation / mixin add */
        if (ld->layer1x1) c += (long)ad->bottleneck * ad->channels;
        else c += ad->channels; /* residual add */
        if (ld->head1x1) c += (long)ad->bottleneck * ld->head1x1_out;
        c += ad->head_output_size; /* head accumulator add */
      }
      c += (long)ad->head_output_size * ad->head_size * ad->head_kernel;
      c += ad->head_size;
    }
    if (d->with_head) {
      in = d->arrays[d->narrays - 1].head_size;
      for (i = 0; i < d->head.n; i++) {
        out = (i + 1 == d->head.n) ? d->head.out_ch : d->head.channels;
        c += (long)in * out * d->head.kernels[i] + out;
        in = out;
      }
    }
  }
  if (c > 1000000) c = 1000000;
  return (int)c;
}
