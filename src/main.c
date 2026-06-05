/* hyprsendit — click a window to send it to another Hyprland workspace.
 *
 * Flow: query on-screen windows from Hyprland IPC -> show the Wayland overlay
 * picker -> resolve the click to a window address -> dispatch the move. The
 * picker can be bypassed with --address for scripting, and --list / --print are
 * provided for testing without committing a move. */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hypr.h"
#include "picker.h"

static void usage(FILE *f, const char *prog) {
    fprintf(f,
            "Usage: %s [options] [workspace]\n"
            "\n"
            "Send a window to another Hyprland workspace by clicking it.\n"
            "\n"
            "Options:\n"
            "  -w, --workspace WS   target workspace selector (e.g. 6,\n"
            "                       special:magic, name:mail, +1). May also be\n"
            "                       given as a positional argument.\n"
            "  -a, --address 0x..   skip the picker; move this window handle\n"
            "  -f, --follow         switch to the target workspace after moving\n"
            "                       (default: move silently, stay put)\n"
            "  -l, --list           list pickable windows and exit\n"
            "  -p, --print          pick a window and print its address; don't move\n"
            "  -h, --help           show this help\n"
            "\n"
            "Picker controls: left-click selects, right-click / Esc cancels.\n",
            prog);
}

static int parse_address(const char *s, unsigned long long *out) {
    const char *p = s;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
        p += 2;
    if (!*p)
        return -1;
    char *end = NULL;
    unsigned long long v = strtoull(p, &end, 16);
    if (end == p || *end != '\0')
        return -1;
    *out = v;
    return 0;
}

int main(int argc, char **argv) {
    const char *prog = argv[0];
    const char *workspace = NULL;
    const char *addr_str = NULL;
    int follow = 0, do_list = 0, do_print = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage(stdout, prog);
            return 0;
        } else if (!strcmp(a, "-f") || !strcmp(a, "--follow")) {
            follow = 1;
        } else if (!strcmp(a, "-l") || !strcmp(a, "--list")) {
            do_list = 1;
        } else if (!strcmp(a, "-p") || !strcmp(a, "--print")) {
            do_print = 1;
        } else if (!strcmp(a, "-w") || !strcmp(a, "--workspace")) {
            if (++i >= argc) {
                fprintf(stderr, "%s: %s needs an argument\n", prog, a);
                return 2;
            }
            workspace = argv[i];
        } else if (!strcmp(a, "-a") || !strcmp(a, "--address")) {
            if (++i >= argc) {
                fprintf(stderr, "%s: %s needs an argument\n", prog, a);
                return 2;
            }
            addr_str = argv[i];
        } else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "%s: unknown option %s\n", prog, a);
            usage(stderr, prog);
            return 2;
        } else {
            if (workspace) {
                fprintf(stderr, "%s: unexpected argument %s\n", prog, a);
                return 2;
            }
            workspace = a;
        }
    }

    Hyprland h;
    if (hypr_init(&h) != 0) {
        fprintf(stderr, "%s: %s\n", prog, hypr_last_error());
        return 1;
    }

    if (do_list) {
        Window *wins = NULL;
        size_t n = 0;
        if (hypr_visible_windows(&h, &wins, &n) != 0) {
            fprintf(stderr, "%s: %s\n", prog, hypr_last_error());
            return 1;
        }
        for (size_t i = 0; i < n; i++) {
            Window *w = &wins[i];
            printf("0x%llx  ws%-3d %s%-4d [%dx%d @ %d,%d] %-20s %s\n", w->address,
                   w->workspace_id, w->floating ? "float" : "tile", w->focus_history_id,
                   w->w, w->h, w->x, w->y, w->klass, w->title);
        }
        free(wins);
        return 0;
    }

    /* A target workspace is required unless we're only printing the pick. */
    if (!workspace && !do_print) {
        fprintf(stderr, "%s: no target workspace given\n\n", prog);
        usage(stderr, prog);
        return 2;
    }

    unsigned long long addr = 0;
    if (addr_str) {
        if (parse_address(addr_str, &addr) != 0) {
            fprintf(stderr, "%s: invalid address '%s'\n", prog, addr_str);
            return 2;
        }
        int found = 0;
        Window w;
        if (hypr_window_by_address(&h, addr, &w, &found) != 0) {
            fprintf(stderr, "%s: %s\n", prog, hypr_last_error());
            return 1;
        }
        if (!found) {
            fprintf(stderr, "%s: no window with address 0x%llx\n", prog, addr);
            return 1;
        }
    } else {
        Window *wins = NULL;
        size_t n = 0;
        if (hypr_visible_windows(&h, &wins, &n) != 0) {
            fprintf(stderr, "%s: %s\n", prog, hypr_last_error());
            return 1;
        }
        if (n == 0) {
            fprintf(stderr, "%s: no pickable windows on screen\n", prog);
            free(wins);
            return 1;
        }
        int rc = picker_pick(wins, n, &addr);
        free(wins);
        if (rc == PICK_ERROR) {
            fprintf(stderr, "%s: %s\n", prog, picker_last_error());
            return 1;
        }
        if (rc == PICK_CANCELLED) {
            fprintf(stderr, "%s: cancelled\n", prog);
            return 1;
        }
    }

    if (do_print) {
        printf("0x%llx\n", addr);
        return 0;
    }

    if (hypr_move(&h, addr, workspace, follow) != 0) {
        fprintf(stderr, "%s: %s\n", prog, hypr_last_error());
        return 1;
    }
    printf("moved 0x%llx -> %s%s\n", addr, workspace, follow ? " (followed)" : "");
    return 0;
}
