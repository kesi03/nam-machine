#include "nam_json.h"

/* Bounds policy
 * -------------
 * nj_init/nj_valid carry an explicit [p, end) range and fully validate raw
 * (possibly truncated) input without ever reading past end.
 *
 * The pointer-level API has no length parameter, so its helpers rely on JSON
 * tokens being self-delimiting: a string ends at its closing quote, a number
 * at its first non-number byte, a container at its matching bracket, and a
 * literal at a fixed word plus a delimiter. They are intended to be used on a
 * document accepted by nj_valid(), where every such terminator is present in
 * the buffer. A NUL byte plus a fixed scan budget are kept as extra guards for
 * partially truncated input. No heap, libc, mutable globals, or static
 * buffers are used; recursion is bounded by NJ_DEPTH.
 */

#define NJ_DEPTH     64
#define NJ_SCAN_CAP  8388608   /* 8 MiB guard for unvalidated pointer scans */
#define NJ_KEY_MAX   128       /* stack buffer for decoded member names */
#define NJ_EXP_CAP   100000
#define NJ_COUNT_CAP 100000000

typedef struct {
  const char *p;
  const char *end;   /* 0 = unknown; stop at NUL / scan cap */
  const char *start;
  int budget;
} nj_ctx;

typedef struct {
  char *dst;
  int pos;
  int max;           /* highest writable index (size - 1) */
} nj_out;

static int nj_value(nj_ctx *s, int depth);
static int nj_object(nj_ctx *s, int depth);
static int nj_array(nj_ctx *s, int depth);

static void nj_bound(nj_ctx *s, const char *p, const char *end) {
  s->p = p;
  s->end = end;
  s->start = p;
  s->budget = 0;
}

static void nj_unbound(nj_ctx *s, const char *p) {
  s->p = p;
  s->end = 0;
  s->start = p;
  s->budget = NJ_SCAN_CAP;
}

static int nj_more(const nj_ctx *s) {
  if (s->end) return s->p < s->end;
  return (*s->p != '\0') && ((int)(s->p - s->start) < s->budget);
}

static int nj_space(int c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static int nj_digit(int c) {
  return c >= '0' && c <= '9';
}

/* A byte that may legally follow a complete scalar token. */
static int nj_delim(int c) {
  return nj_space(c) || c == ',' || c == ']' || c == '}' || c == '\0';
}

static void nj_ws(nj_ctx *s) {
  while (nj_more(s) && nj_space((unsigned char)*s->p)) s->p++;
}

static int nj_hexval(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static void nj_emit(nj_out *o, int c) {
  if (!o) return;
  if (o->pos < o->max) o->dst[o->pos] = (char)c;
  o->pos++;
}

static void nj_finish(nj_out *o) {
  int k;
  if (!o) return;
  k = o->pos;
  if (k > o->max) k = o->max;
  o->dst[k] = '\0';
}

static void nj_utf8(nj_out *o, int cp) {
  if (cp < 0x80) {
    nj_emit(o, cp);
  } else if (cp < 0x800) {
    nj_emit(o, 0xC0 | (cp >> 6));
    nj_emit(o, 0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    nj_emit(o, 0xE0 | (cp >> 12));
    nj_emit(o, 0x80 | ((cp >> 6) & 0x3F));
    nj_emit(o, 0x80 | (cp & 0x3F));
  } else {
    nj_emit(o, 0xF0 | (cp >> 18));
    nj_emit(o, 0x80 | ((cp >> 12) & 0x3F));
    nj_emit(o, 0x80 | ((cp >> 6) & 0x3F));
    nj_emit(o, 0x80 | (cp & 0x3F));
  }
}

static int nj_hex4(nj_ctx *s, int *cp) {
  int i, v = 0, d;
  for (i = 0; i < 4; i++) {
    if (!nj_more(s)) return 0;
    d = nj_hexval((unsigned char)*s->p);
    if (d < 0) return 0;
    v = v * 16 + d;
    s->p++;
  }
  *cp = v;
  return 1;
}

/* Consume one JSON string; optional output receives decoded UTF-8. */
static int nj_string(nj_ctx *s, nj_out *o) {
  if (!nj_more(s) || *s->p != '"') return 0;
  s->p++;
  while (nj_more(s)) {
    int c = (unsigned char)*s->p++;
    if (c == '"') {
      nj_finish(o);
      return 1;
    }
    if (c < 0x20) return 0;                 /* raw control characters are invalid */
    if (c != '\\') {
      nj_emit(o, c);
      continue;
    }
    if (!nj_more(s)) return 0;
    c = (unsigned char)*s->p++;
    switch (c) {
      case '"':  nj_emit(o, '"');  break;
      case '\\': nj_emit(o, '\\'); break;
      case '/':  nj_emit(o, '/');  break;
      case 'b':  nj_emit(o, 8);    break;
      case 'f':  nj_emit(o, 12);   break;
      case 'n':  nj_emit(o, 10);   break;
      case 'r':  nj_emit(o, 13);   break;
      case 't':  nj_emit(o, 9);    break;
      case 'u': {
        int cp, lo = -1;
        if (!nj_hex4(s, &cp)) return 0;
        if (cp >= 0xD800 && cp <= 0xDBFF) {
          const char *save = s->p;
          if (nj_more(s) && *s->p == '\\') {
            s->p++;
            if (nj_more(s) && *s->p == 'u') {
              s->p++;
              if (nj_hex4(s, &lo) && (lo < 0xDC00 || lo > 0xDFFF)) lo = -1;
            } else {
              lo = -1;
            }
          }
          if (lo >= 0) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          else s->p = save;                 /* lone high surrogate */
        }
        if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
        nj_utf8(o, cp);
        break;
      }
      default: return 0;
    }
  }
  return 0;                                 /* unterminated */
}

/* Strict JSON number: -?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)? */
static int nj_number(nj_ctx *s) {
  if (!nj_more(s)) return 0;
  if (*s->p == '-') {
    s->p++;
    if (!nj_more(s)) return 0;
  }
  if (*s->p == '0') {
    s->p++;
  } else if (*s->p >= '1' && *s->p <= '9') {
    while (nj_more(s) && nj_digit((unsigned char)*s->p)) s->p++;
  } else {
    return 0;
  }
  if (nj_more(s) && *s->p == '.') {
    s->p++;
    if (!nj_more(s) || !nj_digit((unsigned char)*s->p)) return 0;
    while (nj_more(s) && nj_digit((unsigned char)*s->p)) s->p++;
  }
  if (nj_more(s) && (*s->p == 'e' || *s->p == 'E')) {
    s->p++;
    if (nj_more(s) && (*s->p == '+' || *s->p == '-')) s->p++;
    if (!nj_more(s) || !nj_digit((unsigned char)*s->p)) return 0;
    while (nj_more(s) && nj_digit((unsigned char)*s->p)) s->p++;
  }
  return 1;
}

static int nj_literal(nj_ctx *s, const char *word) {
  while (*word) {
    if (!nj_more(s) || *s->p != *word) return 0;
    s->p++;
    word++;
  }
  if (nj_more(s) && !nj_delim((unsigned char)*s->p)) return 0;
  return 1;
}

static int nj_value(nj_ctx *s, int depth) {
  if (depth > NJ_DEPTH) return 0;
  nj_ws(s);
  if (!nj_more(s)) return 0;
  switch (*s->p) {
    case '{': return nj_object(s, depth + 1);
    case '[': return nj_array(s, depth + 1);
    case '"': return nj_string(s, 0);
    case 't': return nj_literal(s, "true");
    case 'f': return nj_literal(s, "false");
    case 'n': return nj_literal(s, "null");
    default:  return nj_number(s);
  }
}

static int nj_object(nj_ctx *s, int depth) {
  if (depth > NJ_DEPTH || !nj_more(s) || *s->p != '{') return 0;
  s->p++;
  nj_ws(s);
  if (nj_more(s) && *s->p == '}') {
    s->p++;
    return 1;
  }
  for (;;) {
    if (!nj_more(s) || *s->p != '"') return 0;
    if (!nj_string(s, 0)) return 0;
    nj_ws(s);
    if (!nj_more(s) || *s->p != ':') return 0;
    s->p++;
    if (!nj_value(s, depth)) return 0;
    nj_ws(s);
    if (!nj_more(s)) return 0;
    if (*s->p == '}') {
      s->p++;
      return 1;
    }
    if (*s->p != ',') return 0;
    s->p++;
    nj_ws(s);
  }
}

static int nj_array(nj_ctx *s, int depth) {
  if (depth > NJ_DEPTH || !nj_more(s) || *s->p != '[') return 0;
  s->p++;
  nj_ws(s);
  if (nj_more(s) && *s->p == ']') {
    s->p++;
    return 1;
  }
  for (;;) {
    if (!nj_value(s, depth)) return 0;
    nj_ws(s);
    if (!nj_more(s)) return 0;
    if (*s->p == ']') {
      s->p++;
      return 1;
    }
    if (*s->p != ',') return 0;
    s->p++;
    nj_ws(s);
  }
}

static int nj_ceq(const char *a, const char *b) {
  while (*a && *b) {
    if (*a != *b) return 0;
    a++;
    b++;
  }
  return *a == *b;
}

static int nj_word(const char *v, const char *w) {
  if (!v) return 0;
  while (*w) {
    if (*v != *w) return 0;
    v++;
    w++;
  }
  return *v == '\0' || nj_delim((unsigned char)*v) != 0;
}

void nj_init(nam_json *j, const char *buf, int len) {
  if (!j) return;
  j->p = 0;
  j->end = 0;
  j->ok = 0;
  if (!buf || len <= 0) return;
  j->p = buf;
  j->end = buf + len;
  j->ok = 1;
  while (j->p < j->end && nj_space((unsigned char)*j->p)) j->p++;
}

const char *nj_root(const nam_json *j) {
  if (!j || !j->p || !j->end || j->p >= j->end) return 0;
  return j->p;
}

int nj_valid(const nam_json *j) {
  nj_ctx s;
  if (!j || !j->p || !j->end || j->end < j->p) return 0;
  nj_bound(&s, j->p, j->end);
  if (!nj_value(&s, 0)) return 0;
  nj_ws(&s);
  return s.p == s.end;
}

const char *nj_member(const char *obj, const char *name) {
  nj_ctx s;
  if (!obj || !name) return 0;
  nj_unbound(&s, obj);
  nj_ws(&s);
  if (!nj_more(&s) || *s.p != '{') return 0;
  s.p++;
  nj_ws(&s);
  if (nj_more(&s) && *s.p == '}') return 0;
  for (;;) {
    char key[NJ_KEY_MAX];
    nj_out o;
    const char *v;
    if (!nj_more(&s) || *s.p != '"') return 0;
    o.dst = key;
    o.pos = 0;
    o.max = NJ_KEY_MAX - 1;
    if (!nj_string(&s, &o)) return 0;
    nj_ws(&s);
    if (!nj_more(&s) || *s.p != ':') return 0;
    s.p++;
    nj_ws(&s);
    v = s.p;
    if (o.pos <= o.max && nj_ceq(key, name)) return v;
    if (!nj_value(&s, 0)) return 0;
    nj_ws(&s);
    if (!nj_more(&s)) return 0;
    if (*s.p == '}') return 0;
    if (*s.p != ',') return 0;
    s.p++;
    nj_ws(&s);
  }
}

const char *nj_elem(const char *arr, int index) {
  nj_ctx s;
  int i = 0;
  if (!arr || index < 0) return 0;
  nj_unbound(&s, arr);
  nj_ws(&s);
  if (!nj_more(&s) || *s.p != '[') return 0;
  s.p++;
  nj_ws(&s);
  if (nj_more(&s) && *s.p == ']') return 0;
  for (;;) {
    const char *v;
    if (!nj_more(&s) || *s.p == ']') return 0;
    v = s.p;
    if (i == index) return v;
    if (!nj_value(&s, 0)) return 0;
    i++;
    nj_ws(&s);
    if (!nj_more(&s)) return 0;
    if (*s.p == ']') return 0;
    if (*s.p != ',') return 0;
    s.p++;
    nj_ws(&s);
  }
}

int nj_len(const char *arr) {
  nj_ctx s;
  int n = 0;
  if (!arr) return -1;
  nj_unbound(&s, arr);
  nj_ws(&s);
  if (!nj_more(&s) || *s.p != '[') return -1;
  s.p++;
  nj_ws(&s);
  if (nj_more(&s) && *s.p == ']') return 0;
  for (;;) {
    if (!nj_more(&s) || *s.p == ']') return -1;
    if (!nj_value(&s, 0)) return -1;
    n++;
    if (n >= NJ_COUNT_CAP) return -1;
    nj_ws(&s);
    if (!nj_more(&s)) return -1;
    if (*s.p == ']') return n;
    if (*s.p != ',') return -1;
    s.p++;
    nj_ws(&s);
  }
}

int nj_is_object(const char *v) {
  nj_ctx s;
  if (!v || *v != '{') return 0;
  nj_unbound(&s, v);
  return nj_object(&s, 1);
}

int nj_is_array(const char *v) {
  nj_ctx s;
  if (!v || *v != '[') return 0;
  nj_unbound(&s, v);
  return nj_array(&s, 1);
}

int nj_is_string(const char *v) {
  nj_ctx s;
  if (!v || *v != '"') return 0;
  nj_unbound(&s, v);
  return nj_string(&s, 0);
}

int nj_is_number(const char *v) {
  nj_ctx s;
  if (!v) return 0;
  nj_unbound(&s, v);
  if (!nj_number(&s)) return 0;
  return !nj_more(&s) || nj_delim((unsigned char)*s.p) != 0;
}

int nj_is_bool(const char *v) {
  return nj_word(v, "true") || nj_word(v, "false");
}

int nj_is_null(const char *v) {
  return nj_word(v, "null");
}

int nj_str(const char *v, char *dst, int max) {
  nj_ctx s;
  nj_out o;
  if (!v || !dst || max < 1 || *v != '"') return -1;
  nj_unbound(&s, v);
  o.dst = dst;
  o.pos = 0;
  o.max = max - 1;
  if (!nj_string(&s, &o)) return -1;
  return o.pos;
}

float nj_num(const char *v, int *ok) {
  nj_ctx s;
  float val = 0.0f;
  int neg = 0, exp10 = 0;
  if (ok) *ok = 0;
  if (!v) return 0.0f;
  nj_unbound(&s, v);
  if (nj_more(&s) && *s.p == '-') {
    neg = 1;
    s.p++;
  }
  if (!nj_more(&s)) return 0.0f;
  if (*s.p == '0') {
    s.p++;
  } else if (*s.p >= '1' && *s.p <= '9') {
    while (nj_more(&s) && nj_digit((unsigned char)*s.p)) {
      val = val * 10.0f + (float)(*s.p - '0');
      s.p++;
    }
  } else {
    return 0.0f;
  }
  if (nj_more(&s) && *s.p == '.') {
    s.p++;
    if (!nj_more(&s) || !nj_digit((unsigned char)*s.p)) return 0.0f;
    while (nj_more(&s) && nj_digit((unsigned char)*s.p)) {
      val = val * 10.0f + (float)(*s.p - '0');
      s.p++;
      if (exp10 > -NJ_EXP_CAP) exp10--;
    }
  }
  if (nj_more(&s) && (*s.p == 'e' || *s.p == 'E')) {
    int esign = 1, e = 0;
    s.p++;
    if (nj_more(&s) && (*s.p == '+' || *s.p == '-')) {
      if (*s.p == '-') esign = -1;
      s.p++;
    }
    if (!nj_more(&s) || !nj_digit((unsigned char)*s.p)) return 0.0f;
    while (nj_more(&s) && nj_digit((unsigned char)*s.p)) {
      if (e < NJ_EXP_CAP) e = e * 10 + (*s.p - '0');
      s.p++;
    }
    exp10 += esign * e;
  }
  if (exp10 > 400) exp10 = 400;
  if (exp10 < -400) exp10 = -400;
  while (exp10 > 0) {
    val *= 10.0f;
    exp10--;
  }
  while (exp10 < 0) {
    val /= 10.0f;
    exp10++;
  }
  if (ok) *ok = 1;
  return neg ? -val : val;
}

int nj_int(const char *v, int *ok) {
  int iok;
  float f;
  if (ok) *ok = 0;
  f = nj_num(v, &iok);
  if (ok) *ok = iok;
  if (!iok) return 0;
  if (f >= 2147483647.0f) return 2147483647;
  if (f <= -2147483648.0f) return (-2147483647 - 1);
  return (int)f;
}

int nj_bool(const char *v, int def, int *ok) {
  if (ok) *ok = 0;
  if (!v) return def;
  if (nj_word(v, "true")) {
    if (ok) *ok = 1;
    return 1;
  }
  if (nj_word(v, "false")) {
    if (ok) *ok = 1;
    return 0;
  }
  if (nj_word(v, "null")) {
    if (ok) *ok = 1;
    return def;
  }
  return def;
}

int nj_float_array(const char *arr, float *dst, int max) {
  nj_ctx s;
  int n = 0;
  if (!arr || !dst || max < 0) return -1;
  nj_unbound(&s, arr);
  nj_ws(&s);
  if (!nj_more(&s) || *s.p != '[') return -1;
  s.p++;
  nj_ws(&s);
  if (nj_more(&s) && *s.p == ']') {
    s.p++;
    return 0;
  }
  for (;;) {
    nj_ctx t;
    int iok;
    float f;
    if (!nj_more(&s) || *s.p == ']') return -1;
    f = nj_num(s.p, &iok);
    if (!iok) return -1;
    t = s;
    if (!nj_number(&t)) return -1;
    s = t;
    if (n >= max) return -1;
    dst[n] = f;
    n++;
    nj_ws(&s);
    if (!nj_more(&s)) return -1;
    if (*s.p == ']') {
      s.p++;
      return n;
    }
    if (*s.p != ',') return -1;
    s.p++;
    nj_ws(&s);
  }
}
