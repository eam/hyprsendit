/* Hyprland IPC over .socket.sock — no hyprctl subprocess.
 *
 * Wire protocol (verified against a live instance):
 *   "j/<command>"  -> JSON   (e.g. j/clients, j/monitors)
 *   "/dispatch …"  -> "ok"   on success, otherwise an error string
 *
 * This is Hyprland's private, unversioned IPC (see CLICK.md). We parse only the
 * fields we need and fail loudly if the shape is wrong, rather than guessing. */
#define _POSIX_C_SOURCE 200809L

#include "hypr.h"

#include <errno.h>
#include <jansson.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static char g_err[512];

const char *hypr_last_error(void) {
    return g_err;
}

static void set_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof(g_err), fmt, ap);
    va_end(ap);
}

int hypr_init(Hyprland *h) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    const char *his = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!runtime || !*runtime) {
        set_err("XDG_RUNTIME_DIR is not set");
        return -1;
    }
    if (!his || !*his) {
        set_err("HYPRLAND_INSTANCE_SIGNATURE is not set (is Hyprland running?)");
        return -1;
    }
    int n = snprintf(h->socket_path, sizeof(h->socket_path),
                     "%s/hypr/%s/.socket.sock", runtime, his);
    if (n < 0 || (size_t)n >= sizeof(h->socket_path)) {
        set_err("socket path too long");
        return -1;
    }
    return 0;
}

/* Send `msg`, read the whole reply (server closes after writing). Returns a
 * malloc'd NUL-terminated buffer, or NULL on error. */
static char *hypr_request(Hyprland *h, const char *msg) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        set_err("socket(): %s", strerror(errno));
        return NULL;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(h->socket_path) >= sizeof(addr.sun_path)) {
        set_err("socket path too long for sockaddr_un");
        close(fd);
        return NULL;
    }
    strcpy(addr.sun_path, h->socket_path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        set_err("connecting to %s: %s", h->socket_path, strerror(errno));
        close(fd);
        return NULL;
    }
    size_t mlen = strlen(msg);
    size_t off = 0;
    while (off < mlen) {
        ssize_t w = write(fd, msg + off, mlen - off);
        if (w < 0) {
            set_err("write(): %s", strerror(errno));
            close(fd);
            return NULL;
        }
        off += (size_t)w;
    }
    size_t cap = 8192, len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        set_err("out of memory");
        close(fd);
        return NULL;
    }
    for (;;) {
        if (len + 4096 > cap) {
            cap *= 2;
            char *tmp = realloc(buf, cap);
            if (!tmp) {
                set_err("out of memory");
                free(buf);
                close(fd);
                return NULL;
            }
            buf = tmp;
        }
        ssize_t r = read(fd, buf + len, cap - len - 1);
        if (r < 0) {
            set_err("read(): %s", strerror(errno));
            free(buf);
            close(fd);
            return NULL;
        }
        if (r == 0)
            break;
        len += (size_t)r;
    }
    buf[len] = '\0';
    close(fd);
    return buf;
}

/* Send a JSON command and parse the reply. Returns a new reference the caller
 * must json_decref, or NULL on error. */
static json_t *hypr_request_json(Hyprland *h, const char *cmd) {
    char *raw = hypr_request(h, cmd);
    if (!raw)
        return NULL;
    json_error_t jerr;
    json_t *root = json_loads(raw, 0, &jerr);
    free(raw);
    if (!root) {
        set_err("parsing `%s`: %s (line %d)", cmd, jerr.text, jerr.line);
        return NULL;
    }
    return root;
}

/* ---- small accessors over borrowed json_t values ---------------------- */

static double num_of(json_t *v, double dflt) {
    return json_is_number(v) ? json_number_value(v) : dflt;
}
static const char *str_of(json_t *v, const char *dflt) {
    return json_is_string(v) ? json_string_value(v) : dflt;
}
static int bool_of(json_t *v, int dflt) {
    return json_is_boolean(v) ? json_is_true(v) : dflt;
}

static unsigned long long parse_addr(const char *s) {
    if (!s)
        return 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s += 2;
    return strtoull(s, NULL, 16);
}

/* Build the set of workspace ids currently shown on some monitor. The clients
 * JSON `visible` flag is unreliable (true even off-screen), so we compute this
 * from each monitor's active + special workspace. */
static int visible_ws_ids(Hyprland *h, int **out_ids, size_t *out_n) {
    json_t *mons = hypr_request_json(h, "j/monitors");
    if (!mons)
        return -1;
    if (!json_is_array(mons)) {
        set_err("j/monitors: expected array");
        json_decref(mons);
        return -1;
    }
    size_t cap = json_array_size(mons) * 2 + 1;
    int *ids = malloc(cap * sizeof(int));
    size_t n = 0;
    if (!ids) {
        set_err("out of memory");
        json_decref(mons);
        return -1;
    }
    size_t i;
    json_t *m;
    json_array_foreach(mons, i, m) {
        int aid = (int)num_of(json_object_get(json_object_get(m, "activeWorkspace"), "id"), -1);
        int sid = (int)num_of(json_object_get(json_object_get(m, "specialWorkspace"), "id"), 0);
        if (aid != -1)
            ids[n++] = aid;
        if (sid != 0)
            ids[n++] = sid;
    }
    json_decref(mons);
    *out_ids = ids;
    *out_n = n;
    return 0;
}

static int id_in(const int *ids, size_t n, int id) {
    for (size_t i = 0; i < n; i++)
        if (ids[i] == id)
            return 1;
    return 0;
}

static void fill_window(Window *w, json_t *c) {
    memset(w, 0, sizeof(*w));
    w->address = parse_addr(str_of(json_object_get(c, "address"), "0"));
    json_t *at = json_object_get(c, "at");
    json_t *size = json_object_get(c, "size");
    if (json_is_array(at) && json_array_size(at) >= 2) {
        w->x = (int)num_of(json_array_get(at, 0), 0);
        w->y = (int)num_of(json_array_get(at, 1), 0);
    }
    if (json_is_array(size) && json_array_size(size) >= 2) {
        w->w = (int)num_of(json_array_get(size, 0), 0);
        w->h = (int)num_of(json_array_get(size, 1), 0);
    }
    w->workspace_id = (int)num_of(json_object_get(json_object_get(c, "workspace"), "id"), 0);
    w->floating = bool_of(json_object_get(c, "floating"), 0);
    w->pinned = bool_of(json_object_get(c, "pinned"), 0);
    w->fullscreen = (long long)num_of(json_object_get(c, "fullscreen"), 0);
    w->focus_history_id = (int)num_of(json_object_get(c, "focusHistoryID"), 1 << 20);
    snprintf(w->klass, sizeof(w->klass), "%s", str_of(json_object_get(c, "class"), ""));
    snprintf(w->title, sizeof(w->title), "%s", str_of(json_object_get(c, "title"), ""));
}

int hypr_visible_windows(Hyprland *h, Window **out, size_t *n) {
    int *ids = NULL;
    size_t nids = 0;
    if (visible_ws_ids(h, &ids, &nids) != 0)
        return -1;

    json_t *clients = hypr_request_json(h, "j/clients");
    if (!clients) {
        free(ids);
        return -1;
    }
    if (!json_is_array(clients)) {
        set_err("j/clients: expected array");
        json_decref(clients);
        free(ids);
        return -1;
    }

    size_t total = json_array_size(clients);
    Window *wins = malloc((total ? total : 1) * sizeof(Window));
    if (!wins) {
        set_err("out of memory");
        json_decref(clients);
        free(ids);
        return -1;
    }
    size_t count = 0, i;
    json_t *c;
    json_array_foreach(clients, i, c) {
        if (!bool_of(json_object_get(c, "mapped"), 0))
            continue;
        if (bool_of(json_object_get(c, "hidden"), 0))
            continue;
        int ws = (int)num_of(json_object_get(json_object_get(c, "workspace"), "id"), 0);
        if (!id_in(ids, nids, ws))
            continue;
        Window w;
        fill_window(&w, c);
        if (w.w <= 0 || w.h <= 0)
            continue;
        wins[count++] = w;
    }
    json_decref(clients);
    free(ids);
    *out = wins;
    *n = count;
    return 0;
}

int hypr_window_by_address(Hyprland *h, unsigned long long addr, Window *out, int *found) {
    *found = 0;
    json_t *clients = hypr_request_json(h, "j/clients");
    if (!clients)
        return -1;
    if (!json_is_array(clients)) {
        set_err("j/clients: expected array");
        json_decref(clients);
        return -1;
    }
    size_t i;
    json_t *c;
    json_array_foreach(clients, i, c) {
        if (parse_addr(str_of(json_object_get(c, "address"), "0")) == addr) {
            fill_window(out, c);
            *found = 1;
            break;
        }
    }
    json_decref(clients);
    return 0;
}

int hypr_move(Hyprland *h, unsigned long long addr, const char *ws, int follow) {
    const char *disp = follow ? "movetoworkspace" : "movetoworkspacesilent";
    char msg[256];
    snprintf(msg, sizeof(msg), "/dispatch %s %s,address:0x%llx", disp, ws, addr);
    char *reply = hypr_request(h, msg);
    if (!reply)
        return -1;
    size_t len = strlen(reply);
    while (len && (reply[len - 1] == '\n' || reply[len - 1] == ' '))
        reply[--len] = '\0';
    int ok = strcmp(reply, "ok") == 0;
    if (!ok)
        set_err("Hyprland rejected move: %s", reply);
    free(reply);
    return ok ? 0 : -1;
}

int window_contains(const Window *w, double gx, double gy) {
    return gx >= w->x && gy >= w->y && gx < w->x + w->w && gy < w->y + w->h;
}

int window_more_on_top(const Window *a, const Window *b) {
    int af = a->fullscreen > 0, bf = b->fullscreen > 0;
    if (af != bf)
        return af - bf;
    if (a->pinned != b->pinned)
        return a->pinned - b->pinned;
    if (a->floating != b->floating)
        return a->floating - b->floating;
    /* smaller focusHistoryID == more recently focused == higher in the stack */
    return b->focus_history_id - a->focus_history_id;
}
