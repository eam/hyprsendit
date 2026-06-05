#include "json.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *p;
    const char *end;
    const char *err;
} parser;

static jval *parse_value(parser *ps);

static void skip_ws(parser *ps) {
    while (ps->p < ps->end) {
        char c = *ps->p;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            ps->p++;
        else
            break;
    }
}

static jval *new_val(jtype t) {
    jval *v = calloc(1, sizeof(*v));
    if (v)
        v->type = t;
    return v;
}

/* Encode a Unicode code point as UTF-8 into buf (must hold >=4 bytes); returns len. */
static int utf8_encode(unsigned cp, char *buf) {
    if (cp < 0x80) {
        buf[0] = (char)cp;
        return 1;
    } else if (cp < 0x800) {
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    } else if (cp < 0x10000) {
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    } else {
        buf[0] = (char)(0xF0 | (cp >> 18));
        buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
}

static int hex4(const char *p, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9')
            v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f')
            v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            v |= (unsigned)(c - 'A' + 10);
        else
            return -1;
    }
    *out = v;
    return 0;
}

/* Parse a JSON string (cursor is just past the opening quote). Returns malloc'd
 * NUL-terminated UTF-8; on error returns NULL and sets ps->err. */
static char *parse_string_raw(parser *ps) {
    /* Worst case the decoded string is no longer than the source. */
    size_t cap = 16;
    size_t len = 0;
    char *out = malloc(cap);
    if (!out) {
        ps->err = "out of memory";
        return NULL;
    }
    while (ps->p < ps->end) {
        char c = *ps->p++;
        if (c == '"') {
            out[len] = '\0';
            return out;
        }
        if (len + 4 >= cap) {
            cap *= 2;
            char *tmp = realloc(out, cap);
            if (!tmp) {
                free(out);
                ps->err = "out of memory";
                return NULL;
            }
            out = tmp;
        }
        if (c == '\\') {
            if (ps->p >= ps->end)
                break;
            char e = *ps->p++;
            switch (e) {
            case '"': out[len++] = '"'; break;
            case '\\': out[len++] = '\\'; break;
            case '/': out[len++] = '/'; break;
            case 'b': out[len++] = '\b'; break;
            case 'f': out[len++] = '\f'; break;
            case 'n': out[len++] = '\n'; break;
            case 'r': out[len++] = '\r'; break;
            case 't': out[len++] = '\t'; break;
            case 'u': {
                unsigned cp;
                if (ps->p + 4 > ps->end || hex4(ps->p, &cp) != 0) {
                    free(out);
                    ps->err = "bad \\u escape";
                    return NULL;
                }
                ps->p += 4;
                /* Surrogate pair handling. */
                if (cp >= 0xD800 && cp <= 0xDBFF && ps->p + 6 <= ps->end &&
                    ps->p[0] == '\\' && ps->p[1] == 'u') {
                    unsigned lo;
                    if (hex4(ps->p + 2, &lo) == 0 && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        ps->p += 6;
                    }
                }
                len += (size_t)utf8_encode(cp, out + len);
                break;
            }
            default:
                out[len++] = e;
                break;
            }
        } else {
            out[len++] = c;
        }
    }
    free(out);
    ps->err = "unterminated string";
    return NULL;
}

static jval *parse_string(parser *ps) {
    char *s = parse_string_raw(ps);
    if (!s)
        return NULL;
    jval *v = new_val(J_STR);
    if (!v) {
        free(s);
        ps->err = "out of memory";
        return NULL;
    }
    v->u.str = s;
    return v;
}

static jval *parse_number(parser *ps) {
    char *endp = NULL;
    double d = strtod(ps->p, &endp);
    if (endp == ps->p) {
        ps->err = "bad number";
        return NULL;
    }
    ps->p = endp;
    jval *v = new_val(J_NUM);
    if (!v) {
        ps->err = "out of memory";
        return NULL;
    }
    v->u.num = d;
    return v;
}

static int match_lit(parser *ps, const char *lit) {
    size_t n = strlen(lit);
    if ((size_t)(ps->end - ps->p) >= n && memcmp(ps->p, lit, n) == 0) {
        ps->p += n;
        return 1;
    }
    return 0;
}

static jval *parse_array(parser *ps) {
    jval *v = new_val(J_ARR);
    if (!v) {
        ps->err = "out of memory";
        return NULL;
    }
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == ']') {
        ps->p++;
        return v;
    }
    size_t cap = 0;
    for (;;) {
        jval *item = parse_value(ps);
        if (!item) {
            json_free(v);
            return NULL;
        }
        if (v->u.arr.len == cap) {
            cap = cap ? cap * 2 : 8;
            jval **tmp = realloc(v->u.arr.items, cap * sizeof(*tmp));
            if (!tmp) {
                json_free(item);
                json_free(v);
                ps->err = "out of memory";
                return NULL;
            }
            v->u.arr.items = tmp;
        }
        v->u.arr.items[v->u.arr.len++] = item;
        skip_ws(ps);
        if (ps->p >= ps->end) {
            json_free(v);
            ps->err = "unterminated array";
            return NULL;
        }
        if (*ps->p == ',') {
            ps->p++;
            skip_ws(ps);
            continue;
        }
        if (*ps->p == ']') {
            ps->p++;
            return v;
        }
        json_free(v);
        ps->err = "expected ',' or ']'";
        return NULL;
    }
}

static jval *parse_object(parser *ps) {
    jval *v = new_val(J_OBJ);
    if (!v) {
        ps->err = "out of memory";
        return NULL;
    }
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == '}') {
        ps->p++;
        return v;
    }
    size_t cap = 0;
    for (;;) {
        skip_ws(ps);
        if (ps->p >= ps->end || *ps->p != '"') {
            json_free(v);
            ps->err = "expected object key";
            return NULL;
        }
        ps->p++;
        char *key = parse_string_raw(ps);
        if (!key) {
            json_free(v);
            return NULL;
        }
        skip_ws(ps);
        if (ps->p >= ps->end || *ps->p != ':') {
            free(key);
            json_free(v);
            ps->err = "expected ':'";
            return NULL;
        }
        ps->p++;
        jval *val = parse_value(ps);
        if (!val) {
            free(key);
            json_free(v);
            return NULL;
        }
        if (v->u.obj.len == cap) {
            cap = cap ? cap * 2 : 8;
            struct jmember *tmp = realloc(v->u.obj.members, cap * sizeof(*tmp));
            if (!tmp) {
                free(key);
                json_free(val);
                json_free(v);
                ps->err = "out of memory";
                return NULL;
            }
            v->u.obj.members = tmp;
        }
        v->u.obj.members[v->u.obj.len].key = key;
        v->u.obj.members[v->u.obj.len].val = val;
        v->u.obj.len++;
        skip_ws(ps);
        if (ps->p >= ps->end) {
            json_free(v);
            ps->err = "unterminated object";
            return NULL;
        }
        if (*ps->p == ',') {
            ps->p++;
            continue;
        }
        if (*ps->p == '}') {
            ps->p++;
            return v;
        }
        json_free(v);
        ps->err = "expected ',' or '}'";
        return NULL;
    }
}

static jval *parse_value(parser *ps) {
    skip_ws(ps);
    if (ps->p >= ps->end) {
        ps->err = "unexpected end of input";
        return NULL;
    }
    char c = *ps->p;
    switch (c) {
    case '{':
        ps->p++;
        return parse_object(ps);
    case '[':
        ps->p++;
        return parse_array(ps);
    case '"':
        ps->p++;
        return parse_string(ps);
    case 't':
        if (match_lit(ps, "true")) {
            jval *v = new_val(J_BOOL);
            if (v)
                v->u.boolean = 1;
            else
                ps->err = "out of memory";
            return v;
        }
        break;
    case 'f':
        if (match_lit(ps, "false")) {
            jval *v = new_val(J_BOOL);
            if (v)
                v->u.boolean = 0;
            else
                ps->err = "out of memory";
            return v;
        }
        break;
    case 'n':
        if (match_lit(ps, "null"))
            return new_val(J_NULL);
        break;
    default:
        if (c == '-' || (c >= '0' && c <= '9'))
            return parse_number(ps);
        break;
    }
    ps->err = "unexpected token";
    return NULL;
}

jval *json_parse(const char *text, const char **err) {
    parser ps = {.p = text, .end = text + strlen(text), .err = NULL};
    jval *v = parse_value(&ps);
    if (!v) {
        if (err)
            *err = ps.err ? ps.err : "parse error";
        return NULL;
    }
    if (err)
        *err = NULL;
    return v;
}

void json_free(jval *v) {
    if (!v)
        return;
    switch (v->type) {
    case J_STR:
        free(v->u.str);
        break;
    case J_ARR:
        for (size_t i = 0; i < v->u.arr.len; i++)
            json_free(v->u.arr.items[i]);
        free(v->u.arr.items);
        break;
    case J_OBJ:
        for (size_t i = 0; i < v->u.obj.len; i++) {
            free(v->u.obj.members[i].key);
            json_free(v->u.obj.members[i].val);
        }
        free(v->u.obj.members);
        break;
    default:
        break;
    }
    free(v);
}

jval *json_get(const jval *obj, const char *key) {
    if (!obj || obj->type != J_OBJ)
        return NULL;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.members[i].key, key) == 0)
            return obj->u.obj.members[i].val;
    }
    return NULL;
}

double json_num(const jval *v, double dflt) {
    return (v && v->type == J_NUM) ? v->u.num : dflt;
}

const char *json_str(const jval *v, const char *dflt) {
    return (v && v->type == J_STR) ? v->u.str : dflt;
}

int json_bool(const jval *v, int dflt) {
    if (!v)
        return dflt;
    if (v->type == J_BOOL)
        return v->u.boolean;
    return dflt;
}
