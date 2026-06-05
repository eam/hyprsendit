# CLICK.md — How do we "click a window to select it"?

This is the one genuinely hard part of `hyprsendit`. Everything downstream (moving
the window to a workspace/monitor/special) is a single `hyprctl dispatch` call that
takes a window selector. The open question is: **how does the user point at the
window they mean?**

This document covers:

1. The relevant Hyprland APIs
2. What's missing / what we actually want
3. How Hyprland routes a normal mouse click to a window
4. The "just read `activewindow` on click" shortcut — does it work?

---

## 1. The relevant APIs

Hyprland exposes two UNIX domain sockets, both under
`$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/`:

| Socket | Purpose |
| --- | --- |
| `.socket.sock` | Request/response — the thing `hyprctl` talks to. Commands and state queries. |
| `.socket2.sock` | Event stream — a line-oriented firehose you read from. Emits `activewindow>>…`, `openwindow>>…`, `workspace>>…`, `focusedmon>>…`, etc. |

`hyprctl` is just a thin client over `.socket.sock`. The pieces we care about:

- **`hyprctl -j clients`** — JSON array of every window. Each entry has the fields
  that make selection possible:
  - `address` — stable hex handle, e.g. `0x55c3...`. This is the window-id you pass
    to dispatchers, and the `--address` pass-through hinted at in `DESIGN.md`.
  - `at: [x, y]` and `size: [w, h]` — global layout-coordinate geometry.
  - `workspace`, `monitor`, `floating`, `mapped`, `hidden`, `focusHistoryID`,
    `fullscreen`, `class`, `title`, `pid`, `xwayland`.
- **`hyprctl cursorpos`** — current pointer position in **global layout
  coordinates** (`X, Y`). Same coordinate space as `clients[].at`. This is the link
  that lets you correlate a click position with a window.
- **`hyprctl -j activewindow`** — the currently *focused* window (one object).
- **`hyprctl dispatch …`** — the action side. The relevant ones all accept a
  `address:0x…` selector so you can act on a window *without focusing it first*:
  - `movetoworkspacesilent <ws>,address:0x…` — move, don't follow.
  - `movetoworkspace <ws>,address:0x…` — move, and switch to that workspace.
  - `special:<name>` is a valid `<ws>` target for both of the above (scratchpad).
  - `movewindow`, `movecurrentworkspacetomonitor`, etc. for the "other stuff too".
- **Binds** — Hyprland can bind mouse buttons, not just keys:
  - Button codes are Linux evdev codes: **`mouse:272` = left, `mouse:273` = right,
    `mouse:274` = middle** (`BTN_LEFT`/`BTN_RIGHT`/`BTN_MIDDLE` from
    `linux/input-event-codes.h`).
  - Bind **flags** matter here: `l` (locked) keeps the bind active even while an
    application has focus; `r` fires on release instead of press.
  - **`submap`** creates a temporary keymap context; **`pass`** forwards an event to
    the underlying app. Together these are how you'd implement a "modal" capture.

### What Hyprland does *not* have

There is **no built-in dispatcher or hyprctl query that means "give me the window
the pointer is over"** and there is **no "pick a window" mode** equivalent to X11's
`xprop`/`xwininfo` (which on X11 grab the pointer and return the window you click).
Wayland has no global equivalent: a client can't ask the compositor "what's under
the cursor" and the compositor doesn't expose it as a one-shot call.

---

## 2. What's missing / what we want

What we want is the `xprop` interaction: run the tool, the cursor turns into a
crosshair, the next click anywhere selects *that* window (focused or not, hovered or
not), and the click is consumed (it shouldn't also activate a button inside the app).

What's missing from Hyprland to get that for free:

- No "window under cursor" query. We have to **reconstruct** it from
  `cursorpos` + `clients[].at`/`size` (point-in-rect test), respecting stacking
  order (`focusHistoryID` / z-order) for overlapping floats.
- No first-class "consume the next click and tell me where it landed." We have to
  *synthesize* the capture from binds + submaps, or sidestep it.

So in practice "pick a window" is **glue**, assembled three ways:

| Approach | How | Trade-offs |
| --- | --- | --- |
| **A. Geometry from cursor** | Move/leave cursor, read `hyprctl cursorpos`, intersect against `hyprctl -j clients`. | No real click needed; but *you* must place the cursor, and overlap/stacking resolution is on you. |
| **B. `slurp` region → window** | Shell out to `slurp` (it draws the selector overlay and returns a clicked region), map the region back to a client via geometry. | Gives the nice crosshair UX and consumes the click; adds a dependency; `slurp` returns a *region/point*, not a window, so you still do the point-in-rect mapping. |
| **C. Bind-driven capture** | A `mouse:272` bind with the `l` flag fires a script on the next click; the script reads `cursorpos` (or `activewindow`). Use a `submap` to make it one-shot and `pass`/release-flag to decide if the app also sees the click. | Most "modal" and xprop-like; trickiest to make robust (one-shot teardown, not eating normal clicks). |

For a v1, **A or B** is the pragmatic choice. C is the "feels native" version worth
prototyping once the rest works.

### Approach B in depth — `slurp` as the picker

`slurp` is a Wayland region selector (the thing screenshot tools pipe into `grim`).
The non-obvious feature that makes it a *window* picker — not just a rubber-band
rectangle tool — is that **it can read a list of predefined boxes on stdin and snap
to them, and each box can carry a label that it prints back**. We feed it one box per
window, labelled with the window's `address`, and slurp hands us back the address of
whatever the user clicked. No geometry math on our side.

#### The flags that matter

| Flag | Effect | Why we care |
| --- | --- | --- |
| (stdin) | If stdin isn't a TTY, slurp reads boxes: `"<x>,<y> <w>x<h> [label]"`, one per line. | This is how we inject the window list. |
| `-r` | **Restrict** selection to the predefined boxes (implies reading them). Hovering highlights a whole box; you can only pick a box, not draw a freehand rect. | Turns "draw a rectangle" into "pick a window". |
| `-f <fmt>` | Output format. Specifiers: `%x %y %w %h` (geometry), `%X %Y %W %H` (output-relative), `%o` (output name), **`%l` (label)**. Default is `"%x,%y %wx%h\n"`. | `-f '%l'` makes slurp print *the window address* and nothing else. |
| `-B <color>` | Color of **un**selected predefined boxes. | Make non-hovered windows subtle. |
| `-s <color>` / `-c` / `-b` / `-w` | Selection fill / border color / background / border weight. | Make the hovered window read as "this one". |
| `-d` | Show dimensions while selecting. | Optional eye candy. |
| `-o` | Auto-add a box per **output** (monitor). | A *monitor* picker instead of a window picker — handy for the "send to other stuff" cases. |
| `-p` | Select a single **pixel**, and it **ignores stdin boxes**. So it can *not* return a window label. | **Not what we want here.** `-p` is really Approach A with a slurp-drawn click: you'd get `%x,%y` and do the point-in-rect yourself. |

Key takeaway: **use `-r` + `-f '%l'`, not `-p`.** `-p` and the label trick are mutually
exclusive.

#### The actual pipeline

```bash
# 1. Which workspaces are actually on-screen right now? (one per monitor + any special)
visible=$(hyprctl -j monitors | jq -r '.[].activeWorkspace.id')

# 2. Build "x,y WxH address" for each window the user can actually see and click.
regions=$(hyprctl -j clients | jq -r --argjson vis "$(printf '%s' "$visible" | jq -Rsc 'split("\n")|map(select(length>0)|tonumber)')" '
  .[]
  | select(.mapped and (.hidden | not))
  | select((.workspace.id as $w | $vis | index($w)) or (.workspace.name | startswith("special")))
  | "\(.at[0]),\(.at[1]) \(.size[0])x\(.size[1]) \(.address)"')

# 3. Let the user click a window; slurp prints just the address.
addr=$(printf '%s\n' "$regions" | slurp -r -f '%l') || exit 1   # non-zero = user hit Esc

# 4. Move it. (address: selector means we never had to focus it.)
[ -n "$addr" ] && hyprctl dispatch movetoworkspacesilent "6,address:$addr"
```

That's the whole picker: three queries, one `slurp`, one dispatch.

#### Why the filtering in step 1–2 matters

`hyprctl clients` returns **every** window, including ones on workspaces you're not
looking at. Those still have real `at`/`size` geometry, so if you feed them to slurp
you'd create invisible, un-clickable (or worse, *overlapping-but-hidden*) target boxes.
So we keep only:

- `mapped == true` and `hidden == false` — skip unmapped/hidden surfaces.
- windows whose `workspace.id` is the active workspace of *some* monitor (what's
  on-screen now), plus `special:*` (an open scratchpad overlay is clickable too).

#### Things that bite

1. **Overlapping windows / z-order.** slurp gets a *flat* list of rectangles with no
   stacking information. Where two floats overlap, which box wins on hover/click isn't
   something we control, and the topmost-on-screen window isn't necessarily the one
   slurp picks. Tiled layouts don't overlap, so this only hurts with floating windows.
   Partial mitigation: order the stdin lines by Hyprland's z-order, or shrink each box
   slightly. There's no perfect fix within slurp.
2. **Coordinate space lines up — for free.** slurp works in the compositor's **logical
   global coordinates**, which is the *same* space as `hyprctl cursorpos` and
   `clients[].at`. So unlike the xprop/XWayland case, there's **no scaling or
   multi-monitor offset math** to do. This is the big reason B is more robust than
   wrapping xprop.
3. **Cancellation.** Esc → slurp exits non-zero with empty stdout. Check the exit code
   so you don't dispatch with an empty `address:`.
4. **No windows to pick.** Empty stdin + `-r` gives slurp nothing selectable. Detect
   the empty region list and bail with a message.
5. **It selects native *and* XWayland windows alike** — because slurp is a real Wayland
   client talking to Hyprland, not to XWayland. This is precisely the thing xprop can't
   do.
6. **Dependency.** Adds a runtime dep on `slurp` (+ `jq`). Cheap and ubiquitous on
   Hyprland setups, but it's a dep.

#### Variant: monitor / output picker

For the "send to another monitor" half of the tool, you don't even need the clients
list — `slurp -o -f '%o'` draws a box per output and prints the **output name** you
clicked, which you can feed to `movewindow` / `movecurrentworkspacetomonitor`.

---

## 3. How Hyprland routes a normal mouse click to a window

Worth understanding, because it explains *why* there's no easy hook.

Hyprland is a Wayland compositor (its own backend, `aquamarine`; historically a
bundled wlroots fork). Pointer input flows like this:

1. The kernel delivers a raw pointer event from libinput (motion, button press).
2. Hyprland updates the global cursor position and figures out which **surface** is
   under the cursor — i.e. it does the hit-test against window geometry internally,
   every frame/event. This is exactly the "window under cursor" computation we wish
   were exposed; it lives inside the compositor and isn't published.
3. Hyprland gives that surface **pointer focus** via the Wayland `wl_seat` /
   `wl_pointer` protocol — it sends `enter`/`leave` to surfaces as the cursor crosses
   them, and `button` events to the focused surface.
4. The button press is delivered **to that client only**. The client decides what to
   do with it (click a button, place a caret, etc.).
5. Separately, `input:follow_mouse` policy decides whether pointer focus also drags
   *keyboard* focus along (mode 0 = never, 1 = normal follow, 2 = detached, 3 =
   strict). With the common `follow_mouse = 1`, hovering/clicking a window makes it
   the active (keyboard-focused) window.

The key consequence: **a normal click is consumed by the compositor and routed to a
single client. There is no broadcast and no "the pointer is now over window X" event
on the IPC stream that fires per hover.** Binds are the only sanctioned way to make
the compositor run *our* code in response to a button, and a bound button (unless you
`pass` it) is intercepted *instead of* being delivered to the app.

This is the root reason picking is glue rather than an API call.

---

## 4. What if we just trigger `activewindow` on a click?

This is the tempting shortcut: don't capture anything, just have the user click the
window normally (which focuses it under `follow_mouse`), then read
`hyprctl -j activewindow` and move *that*.

**It works, with caveats — and it's a perfectly good v1.**

Why it works:

- With `follow_mouse = 1` (the default-ish common config), clicking a window makes it
  the focused window, so `activewindow` is exactly the window the user pointed at.
- Zero capture machinery, no `slurp`, no geometry math, no stacking resolution. The
  compositor already did the hit-test for us and recorded the result as "active."

The caveats — each is a real failure mode to decide about:

1. **The click reaches the app.** Because you're not intercepting, the click also
   lands inside the window — it may press a button, move a text caret, deselect
   something, close a menu. `xprop` avoids this by grabbing the pointer; the
   `activewindow` approach does not. Often harmless, occasionally surprising.
2. **`follow_mouse` dependence.** Under `follow_mouse = 0`, a click may not change
   focus the way you expect; under mode 2/3 keyboard vs pointer focus diverge. The
   shortcut quietly assumes a particular focus policy.
3. **Timing / race.** You must sample `activewindow` *after* the focus change settles.
   The clean way is not to poll but to **subscribe to `.socket2.sock` and act on the
   next `activewindow>>…` line** — that's the event that fires precisely when focus
   moves, so you read it instead of guessing a delay.
4. **You can't pick the already-focused window by clicking it** — clicking the active
   window emits no *new* `activewindow` event (focus didn't change). If you key off
   the event stream you'll wait forever; if you poll you'll grab whatever was already
   active, which might be right by luck. Edge case, but it bites.
5. **No unfocusable / special targets.** Clicking can't select something that can't
   take focus (some layer-shell surfaces, locked overlays). Niche for this tool.

### Recommended layering

Pragmatically, support both and let scope grow:

- **v1 (`activewindow` shortcut):** "click a window to focus it, I'll grab the
  focused one." Implement it by reading the next `activewindow` event off
  `.socket2.sock` rather than sleeping-then-polling. Cheapest path to a working tool.
- **`--address 0x…`:** skip picking entirely (scriptable, also your test harness).
- **v2 (true picker):** geometry-from-`cursorpos` (Approach A) or `slurp` (Approach B)
  for an xprop-like crosshair that consumes the click and can target unfocused windows
  without side-effects. Optionally a `mouse:272`+`submap` capture (Approach C) for the
  most native feel.

The good news from §1: whichever picker we pick only needs to produce **one
`address:0x…`**. The move itself never changes.

---

## Sources

- [Hyprland Wiki — IPC](https://wiki.hypr.land/IPC/)
- [Hyprland Wiki — Dispatchers](https://wiki.hypr.land/Configuring/Dispatchers/)
- [Hyprland Wiki — Using hyprctl](https://wiki.hypr.land/Configuring/Advanced-and-Cool/Using-hyprctl/)
- [Hyprland Wiki — Binds (mouse binds, flags, submap, pass)](https://wiki.hypr.land/Configuring/Basics/Binds/)
- [Hyprland Wiki — Window Rules](https://wiki.hypr.land/Configuring/Basics/Window-Rules/)
- [GitHub Discussion #10400 — spawn window at cursor (cursorpos + clients pattern)](https://github.com/hyprwm/Hyprland/discussions/10400)
- [GitHub Discussion #7677 — follow_mouse modes](https://github.com/hyprwm/Hyprland/discussions/7677)
- [GitHub Issue #6720 — expose cursor activity in hyprctl (no built-in window-under-cursor)](https://github.com/hyprwm/Hyprland/issues/6720)
- [slurp(1) man page — flags, format specifiers, stdin boxes](https://man.archlinux.org/man/slurp.1.en)
- [emersion/slurp Issue #58 — input region labels](https://github.com/emersion/slurp/issues/58)
