/* Minimal JSON parser — just enough for Hyprland's `j/clients` / `j/monitors`.
 * No external dependencies. Builds a small DOM you query by key/index. */
#ifndef HYPRSENDIT_JSON_H
#define HYPRSENDIT_JSON_H

#include <stddef.h>

typedef enum {
    J_NULL,
    J_BOOL,
    J_NUM,
    J_STR,
    J_ARR,
    J_OBJ
} jtype;

typedef struct jval jval;

struct jmember {
    char *key;
    jval *val;
};

struct jval {
    jtype type;
    union {
        int boolean;
        double num;
        char *str; /* NUL-terminated, owned */
        struct {
            jval **items;
            size_t len;
        } arr;
        struct {
            struct jmember *members;
            size_t len;
        } obj;
    } u;
};

/* Parse NUL-terminated JSON text. Returns NULL on error; if `err` is non-NULL it
 * receives a static error description. Caller frees the result with json_free. */
jval *json_parse(const char *text, const char **err);
void json_free(jval *v);

/* Object lookup by key (NULL if absent or not an object). */
jval *json_get(const jval *obj, const char *key);

/* Typed accessors with defaults; tolerant of missing/wrong-typed nodes. */
double json_num(const jval *v, double dflt);
const char *json_str(const jval *v, const char *dflt);
int json_bool(const jval *v, int dflt);

#endif
