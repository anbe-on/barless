# Launcher prototype

    bind = SUPER, space, exec, barless --launcher          # Hyprland: toggles it
    ... | barless --dmenu -p "Prompt" --width 600         # lines in, chosen line out (exit 1 on Esc)

One search box over: apps (.desktop via GIO), settings (the `["label"]="command"` lines of your
omarchy-menu-alternative, `a/b/` shown as `a › b`), bins (omarchy-* executables, only when you type).
Empty search: recent first, then apps, then settings. Enter runs it, Esc or a click outside closes it,
Up/Down, Ctrl+n/p, Ctrl+j/k, Tab, PageUp/PageDown move. History: ~/.local/state/barless/launcher-history.

Entries that call walker (`omarchy-launch-walker ...`) are skipped; `present_terminal` and `open_in_editor`
are mapped to omarchy-launch-floating-terminal-with-presentation / omarchy-launch-editor.
Pickers (replace Elephant's Lua menus): the menu entries that pointed at `menus:omarchythemes` /
`menus:omarchyBackgroundSelector` (or "Style › Theme" / "Style › Background", added if missing) open a list with an
image preview on the right. Themes: `~/.config/omarchy/themes` + `$OMARCHY_PATH/themes` (default
~/.local/share/omarchy/themes), preview = `<theme>/preview.png`; Enter runs `omarchy-theme-set <name>`.
Backgrounds: `~/.config/omarchy/current/theme/backgrounds` + `~/.config/omarchy/backgrounds/<current theme>`;
Enter runs `omarchy-theme-bg-set '<path>'`. The current one is preselected, Up/Down changes the preview
(debounced, decoded asynchronously), Backspace on an empty search goes back, Esc closes.
Direct keys: `barless --launcher themes` / `barless --launcher backgrounds`.
(`ls ~/.local/share/omarchy/bin | grep theme`) and adjust pick_themes()/pick_bgs() if they differ.

Hyprland: `no_anim` layer rules for `barless-indicator` (already) and `barless-menu` (the --dmenu window).

## Options ([launcher] in config.ini)

    enabled=true            false: `barless --launcher` does nothing; the indicator and card are untouched
    mode=inline             inline: the indicator travels to the middle (one window)
                            separate: the launcher is a short-lived process of its own (`barless --menu`), it can
                            never affect the indicator. No travel animation. Good while testing.
    idle_timeout_s=120      a launcher nobody touches closes itself (the keyboard grab cannot stay stuck)
    placeholder=...         text of the empty search box
    show_kind=true          the "app / setting / command" tag
    hide=libreoffice, foo   entries containing one of these words are left out
    pin=Firefox, Files      these labels come first, in this order
    card=true               the card (clock, calendar, sliders, stats, buttons) on top of the search box,
                            exactly the card
    card_sections=clock,sliders,stats,buttons
    card_hide_when_typing=false   (true: hide the card while you type)
    max_results=100              (most rows listed, 5..200; 100 if the key is not there)
    bar_height_percent=45        (height of the sliding accent bar, % of a row)
    dmenu_width=0                (barless --dmenu is as wide as the card; walker's --width is ignored. Set a number to override)
    runner=true                  (list every program in your PATH once you type 2+ letters; "> cmd args" runs a line as typed)
    calculator=true              (type 2+2*3, (12+3)^2, sqrt(81) ... : Enter copies the result with wl-copy)
    bin_dirs=~/.local/share/omarchy/bin:$PATH   (where programs are listed from; $PATH = all your PATH folders)
    open_speed=1.0               (2 = the whole opening twice as fast, on top of the [dashboard] expand_ms etc.)
    alpha=0.65              background opacity while it is the launcher (replaces [dashboard] card_alpha, e.g. 0.35 on the plain card). 0 = same as the card
    [launcher:entry:name]   your own entry: label=..., cmd=...  (hide=true to switch it off)

The card inside the launcher uses the same [dashboard] settings and [button:...] groups as the normal card.
A button closes the launcher after it ran, except one whose command contains `--launcher`.
The panel opens like the card: from its top right corner towards the bottom left.
In mode=separate the card has no tray buttons (the tray belongs to the running barless).

The panel is a `.card` too: it takes your .card CSS and the [dashboard] card keys, so no extra CSS is needed.
It is as wide as the card ([dashboard] width) unless [launcher] width is set.
Optional selectors: #lentry, #llist row(:selected), .lkind, #lpreview.
Keep running barless alive: run it as a systemd user service with Restart=on-failure.

**The shape.** The card and the launcher are one shape that changes position and size like a fluid: it springs out of the
indicator to its place (and back on Esc, a click outside, or the key again). Each of its four edges is a spring, so it
stretches towards where it goes and overshoots a little before it settles. `[dashboard] morph_ms` (300) is how long it takes,
`morph_bounce` (0.5) the overshoot, `morph_stretch` (0.5) the stretch; `morph_ms=0` turns it off and brings back the box
growing from its corner. While it moves nothing else runs; when it has settled it costs nothing. The window is as big as the screen
while the shape moves, and for the card for as long as it is shown, but it takes clicks only on the card.

The opening is the card's own film (expand_ms / card_delay_ms / element_delay_ms from [dashboard]): the panel grows from
the top right, the card's elements fade in one by one, then the search box and the rows.


## Runner and calculator

- Type part of a program name (2+ letters): programs from `bin_dirs` are listed after apps and settings.
  `omarchy-*` programs rank above the rest. Enter runs it; **Ctrl+Enter** runs it in a terminal (btop, nmtui ...).
- `> any command --with args` (or `known-program args`) shows a "Run:" row on top.
- Maths shows a `= result` row on top; Enter copies it. No units or currencies.
- Both are plain text work at the moment you type: nothing runs in the background.

## Moving the launcher

It opens in the centre. Press the left button on an empty part of the panel (beside the clock, between the rows of stats) and drag it; a double click on an empty part puts it back in the centre. The next time it opens it is in the centre again; a drag only lasts while it is open. `[launcher] draggable=false` turns it off.

## Network speed in the indicator

`[indicator] show_net=true` adds two small lines beside the temperature, like Android: the speed over its unit (`0.42` / `MB/S`), four characters wide, no taller than the clock. KB/S below 100 KB/s, then MB/S, then GB/S.
`net_mode=auto` shows the download, or the upload when it is more than twice the download (and above 2 KB/s); the widget then gets the class `.up`. `down` = download only, `total` = both added. `net_interval` is the refresh in seconds (default 2).
Style it in style.css: `#net { color: ...; margin: 0 5px; }` and `#net.up { color: ...; }`. The font size follows the indicator's `font-size`.

## Filter by kind: `@`

Start the search with `@kind` to see only that kind of entry, then a space and the rest of the search:

    @app fire        apps only
    @setting wifi    settings only (the menu entries, including the Theme / Background pickers)
    @command btop    programs from `bin_dirs` only (also @cmd, @program, @bin). If `[launcher] bin_dirs` is only the omarchy folder, only omarchy-* programs exist; use `bin_dirs=$PATH` for everything

A prefix of the word is enough (`@a`, `@s`, `@c`), and `@cmd`, `@apps`, `@commands` work too. `@app` alone lists every app. An unknown word (`@zzz`) is searched as plain text.
With a filter on, the calculator and the `>` runner rows are off. No extra memory: it is one check in the search loop.

## Styling

Static looks are CSS (`~/.config/barless/style.css`): the four corner dots and the dots between rows
(`#llist row`, `#llist row:selected` use multi-layer `background-image`), and the scrollbar
(`#lscroll scrollbar slider`, `trough`). Only motion stays in code: the sliding accent bar, marquee, clock.
To turn the dots off: `#llist row, #llist row:selected { background-image: none; }`.

Two example styles in `styles/`, copy one over `style.css` or take parts:
- `sharp.css`: square corners with the dotted marks (the original look).
- `rounded.css`: soft 8px corners, thin border.

### The stage window

The launcher and the card draw in a screen-sized window of their own (`barless-menu` / `barless-card`), created when they open and
destroyed when they close. The indicator window is never resized, moved or hidden by them: its row is only dimmed while the stage is up,
and a picture of it rides on the shape. So the shape grows out of the indicator and shrinks back onto it, and the hand-off at the end is
between two identical pictures (no blank gap, no resize of a visible window). The indicator keeps its normal selectors
(`window#indicator > box > box` works).
