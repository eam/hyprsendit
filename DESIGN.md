#### hyprsendit

A tool to let me click on a window and send it to another hyprland desktop (or maybe other stuff too)


#### usage:

    hyprsendit [options] [workspace]

      -w, --workspace WS   target workspace selector (6, special:magic, name:mail, +1)
      -a, --address 0x..   skip the picker; move this window handle
      -f, --follow         switch to the target workspace after moving (default: silent)
      -l, --list           list pickable windows and exit
      -p, --print          pick a window and print its address; don't move
      -h, --help

On run, the screen dims and the window under the cursor is highlighted; left-click
sends it, right-click / Esc cancels. `--address` bypasses the picker for scripting.


---

## Architecture

The hard part is "click a window to select it" — see [CLICK.md](CLICK.md) for the
full investigation. Summary of the decisions that shaped the code:

- **Picking is geometry hit-test under an overlay.** No standard Wayland protocol
  exposes window geometry, and there's no "window under cursor" query, so we own a
  fullscreen layer-shell surface (like `slurp`) to legitimately receive the click,
  then hit-test the click point against window rectangles. This is the only path
  that gives the real xprop UX (highlight any window, consume the click, pick even
  unfocused windows).
- **Geometry comes from Hyprland IPC**, read directly from `.socket.sock` (no
  `hyprctl` subprocess). `ext-foreign-toplevel-list` carries identity but no coords,
  so pure-Wayland hit-testing is impossible; the socket is the only geometry source.
- **The move is Hyprland-specific** (`movetoworkspace[silent]`) — no portable
  protocol moves a window between workspaces — so full compositor portability was
  never on the table. The seam (below) isolates Hyprland to the IPC layer anyway.

### Seams

Three small interfaces keep the Hyprland-specific parts contained
(`src/hypr.h` declares the model; the picker only ever deals in rectangles):

- **window source** — enumerate on-screen windows + geometry (Hyprland IPC).
- **mover** — perform the move (Hyprland IPC).
- **picker** — overlay UI → a chosen window address (pure Wayland + a window list).

### Module layout

| File | Responsibility |
| --- | --- |
| `src/json.{c,h}`   | Tiny dependency-free JSON parser for the IPC responses. |
| `src/hypr.{c,h}`   | `.socket.sock` client: query clients/monitors, the `Window` model, the move dispatch. |
| `src/picker.{c,h}` | `wlr-layer-shell` overlay, one surface per output; pointer/keyboard; hit-test; highlight render. |
| `src/main.c`       | CLI parsing and orchestration. |

### Key implementation notes

- **On-screen filtering.** The clients JSON `visible` flag is unreliable (true even
  for windows on inactive workspaces). We compute the on-screen set ourselves from
  each monitor's `activeWorkspace` + open `specialWorkspace`.
- **Multi-monitor coordinates.** Each output's logical position comes from
  `xdg-output`; a surface-local click is converted to global coordinates by adding
  that offset, matching Hyprland's global geometry space (no scaling math needed for
  the hit-test; buffers are rendered at output scale).
- **Z-order for overlapping windows.** Hyprland exposes no explicit stacking order.
  Heuristic (`window_more_on_top`): fullscreen above all, then pinned, then floating
  above tiled, then most-recently-focused (`focusHistoryID`) on top. Tiled windows
  don't overlap, so this only matters for floats — the one real weak spot.

### Wire protocol (Hyprland IPC)

    j/clients    -> JSON array of windows
    j/monitors   -> JSON array of monitors (for active/special workspaces)
    /dispatch movetoworkspacesilent <ws>,address:0x<addr>   -> "ok"

This is Hyprland's private, unversioned IPC; the parser reads only required fields
and fails loudly on a shape mismatch rather than guessing.


## Build

    make            # generates protocol bindings via wayland-scanner, then builds ./hyprsendit
    make clean

Requires: a C compiler, `wayland-scanner`, and the `wayland-protocols` +
`wlr-protocols` XML packages (for `wlr-layer-shell` and `xdg-output`). Runtime needs
a compositor implementing `wlr-layer-shell` (Hyprland, sway, …) for the picker, and
Hyprland for the move.
