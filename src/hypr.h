/* Hyprland IPC client and the window model the picker consumes. */
#ifndef HYPRSENDIT_HYPR_H
#define HYPRSENDIT_HYPR_H

#include <stddef.h>

/* A window as the picker sees it: a global-coordinate rectangle plus the metadata
 * we need to resolve overlap z-order and to act on it. */
typedef struct {
    unsigned long long address; /* Hyprland handle; the dispatcher selector */
    int x, y, w, h;             /* global layout coordinates */
    int workspace_id;
    int floating;
    int pinned;
    long long fullscreen; /* 0 = none */
    int focus_history_id; /* 0 = most recently focused (closer to top) */
    char klass[128];
    char title[256];
} Window;

typedef struct {
    char socket_path[512];
} Hyprland;

/* Resolve the IPC socket from the environment. Returns 0 on success. */
int hypr_init(Hyprland *h);

/* On-screen, clickable windows with geometry. Caller frees *out with free(). */
int hypr_visible_windows(Hyprland *h, Window **out, size_t *n);

/* Find one window by address. Sets *found to 0/1. */
int hypr_window_by_address(Hyprland *h, unsigned long long addr, Window *out, int *found);

/* Move a window. `ws` is a Hyprland workspace selector ("6", "special:foo",
 * "name:bar"). follow!=0 uses movetoworkspace (switch to it); else silent. */
int hypr_move(Hyprland *h, unsigned long long addr, const char *ws, int follow);

/* True iff the rectangle contains the global point. */
int window_contains(const Window *win, double gx, double gy);

/* >0 if a sits above b in the heuristic z-order (see CLICK.md). */
int window_more_on_top(const Window *a, const Window *b);

/* Last error message from a failed hypr_* call. */
const char *hypr_last_error(void);

#endif
