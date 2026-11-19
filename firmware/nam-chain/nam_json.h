#ifndef NAM_JSON_H
#define NAM_JSON_H

#include <stdint.h>

/* Allocation-free, bounds-checked JSON reader for .nam model files.
 *
 * Lifecycle:
 *   nam_json j; nj_init(&j, buf, len); if (nj_valid(&j)) { ...use nj_* on
 *   nj_root(&j) and the pointers returned by nj_member/nj_elem... }
 *
 * All returned pointers alias the caller's buffer; nothing is copied except
 * into caller-supplied output buffers. Pointer-level helpers are intended for
 * documents accepted by nj_valid (see the note at the top of nam_json.c).
 */
typedef struct { const char *p; const char *end; int ok; } nam_json;

void nj_init(nam_json *j, const char *buf, int len);
const char *nj_root(const nam_json *j);              /* pointer to first non-space byte of the document, or 0 */
int nj_valid(const nam_json *j);                     /* 1 if document parsed as one complete value */

const char *nj_member(const char *obj, const char *name); /* obj = pointer at '{'; returns pointer at value or 0 */
const char *nj_elem(const char *arr, int index);          /* arr = pointer at '['; returns pointer at value or 0 */
int nj_len(const char *arr);                              /* array length, -1 if not an array/invalid */

int nj_is_object(const char *v);
int nj_is_array(const char *v);
int nj_is_string(const char *v);
int nj_is_number(const char *v);
int nj_is_bool(const char *v);
int nj_is_null(const char *v);

int nj_str(const char *v, char *dst, int max);        /* copy decoded UTF-8 string, always NUL-terminate; returns length or -1 */
float nj_num(const char *v, int *ok);                 /* parse float; sets *ok (if ok != 0) */
int nj_int(const char *v, int *ok);                   /* parse int (truncates float toward zero); sets *ok */
int nj_bool(const char *v, int def, int *ok);         /* parse true/false, def if null/missing; sets *ok */
int nj_float_array(const char *arr, float *dst, int max); /* parse array of numbers into dst; returns count or -1 */

#endif
