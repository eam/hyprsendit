/* The Wayland overlay picker: a fullscreen layer-shell surface per monitor that
 * dims the screen, highlights the window under the cursor, and returns the
 * address of the one clicked. */
#ifndef HYPRSENDIT_PICKER_H
#define HYPRSENDIT_PICKER_H

#include <stddef.h>

#include "hypr.h"

#define PICK_OK 0        /* a window was chosen; *out_addr is set */
#define PICK_CANCELLED 1 /* user pressed Escape / right-clicked / clicked empty */
#define PICK_ERROR -1    /* Wayland setup failed; see picker_last_error() */

int picker_pick(Window *wins, size_t n, unsigned long long *out_addr);

const char *picker_last_error(void);

#endif
