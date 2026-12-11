/* Minimal recursive-descent JSON parser + dynamic string buffer. C11. */
#ifndef WAFER_JSON_H
#define WAFER_JSON_H

#include <stddef.h>
#include <stdio.h>

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JType;

typedef struct JVal {
    JType type;
    int boolv;
    double numv;
    char *strv;                 /* J_STR: NUL-terminated, owned */
    struct JVal **items;        /* J_ARR */
    size_t nitems;
    char **keys;                /* J_OBJ */
    struct JVal **vals;
    size_t npairs;
} JVal;

JVal *json_parse(const char *s, size_t len);
void  json_free(JVal *v);

JVal *j_obj_get(const JVal *o, const char *key);
JVal *j_arr_get(const JVal *a, size_t i);
int   j_as_bool(const JVal *v, int def);
double j_as_num(const JVal *v, double def);
const char *j_as_str(const JVal *v, const char *def);

/* Dynamic output buffer */
typedef struct {
    char *buf;
    size_t len, cap;
} JBuf;

void jb_init(JBuf *b);
void jb_free(JBuf *b);
void jb_putc(JBuf *b, char c);
void jb_puts(JBuf *b, const char *s);
void jb_printf(JBuf *b, const char *fmt, ...);
void jb_json_escape(JBuf *b, const char *s);   /* append JSON-quoted string */
void jb_num(JBuf *b, double x);               /* compact double */

#endif
