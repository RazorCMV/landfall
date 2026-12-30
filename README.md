# landfall

Hyprland-style dynamic tiling for macOS. It reads `hyprland.conf` syntax and uses Hyprland's dispatcher names, layouts and bezier animations.

<!-- DEMO VIDEO: replace this comment with the video. -->

landfall is written in Blood with a thin C shim. It runs beside macOS as a normal app and needs no change to System Integrity Protection.

## What works today

- Dwindle, master and scrolling layouts.
- Numbered and special workspaces, floating, fullscreen, maximize and pseudotiling.
- Binds, `binde`, `bindm`, `exec`, `exec-once`, window rules and bezier animations from a `hyprland.conf` style file.
- A command line that answers like `hyprctl`, with `dispatch`, `keyword`, `clients`, `--batch` and `-j`.
- A border around every window, with a gradient on the focused one.
- Workspaces bound to a display. They return when the display does.
- Windows go back to their workspace, tile and size after a restart.

landfall is young. Read [Differences from Hyprland on Linux](#differences-from-hyprland-on-linux) and [Known issues](#known-issues) before you switch.

## Requirements

- macOS 15 or later on Apple silicon.
- Accessibility permission for the app that launches landfall, usually your terminal. Grant it in System Settings, Privacy & Security, Accessibility. macOS 27 names that list Device Control and Data Access. landfall asks macOS to add your terminal to the list the first time it starts without the permission.
- No other tiling manager while landfall runs. This includes AeroSpace, yabai and Amethyst. For AeroSpace, run `aerospace enable off`.

## Install and run

Building needs the Xcode Command Line Tools and [Blood](https://github.com/anomalyco/blood) 0.0.26. This installs that version of Blood into `~/.blood`:

```sh
xcode-select --install   # skip this if you have them
curl -fsSLO https://raw.githubusercontent.com/anomalyco/blood/v0.0.26/tools/install/install.sh
sh install.sh --version 0.0.26
export PATH="$HOME/.blood/bin:$PATH"
```

Then build and start landfall:

```sh
git clone https://github.com/akunbeben/landfall
cd landfall
scripts/install   # builds build/landfall and links it to ~/.local/bin/landfall
landfall          # runs in the foreground
```

The link points into this checkout, so keep the checkout in place.

Only one landfall can run. A second one exits with an error.

Stop it with `landfall kill`, the `exit` dispatcher (Option+Shift+E), Ctrl+C, or by closing its terminal. Windows parked on hidden workspaces come back first.

## Upgrade from hyprmac 0.3.0

landfall is the new name of hyprmac.

1. Stop the old one with `hyprmac kill`. The two do not notice each other, and both would move your windows.
2. If something starts hyprmac at login, such as a launchd job, remove that.
3. Install landfall as above and allow it in Accessibility if macOS asks.
4. Delete the old `~/.local/bin/hyprmac` when you no longer need it.

The first start copies two files and says so. The old ones stay where they are.

| Old | New |
|---|---|
| `~/.config/hyprmac/hyprmac.conf` | `~/.config/landfall/landfall.conf` |
| `~/.local/state/hyprmac/session.json` | `~/.local/state/landfall/session.json` |

- Environment variables that start with `HYPRMAC_` are not read any more. Use `LANDFALL_` instead, for example `LANDFALL_CONFIG`.
- Scripts and binds that call `hyprmac` need the new name.
- If you used `HYPRMAC_CONFIG` or `HYPRMAC_SESSION`, nothing is copied. Point the new variable at your file.

## Try it safely

`LANDFALL_DRY=1` watches and decides but never touches a window, a key or the mouse. Run `landfall clients` in another terminal to see what it would manage.

`LANDFALL_ONLY` limits landfall to some apps. It takes a comma-separated list of app names, bundle ids or `pid:N`. Other windows are left alone.

```sh
LANDFALL_ONLY=Terminal,com.apple.TextEdit landfall
```

## Default keys

The main modifier is Option. Command is left for app shortcuts. A bound key no longer reaches apps, so Option+arrows stop working as text shortcuts.

| Keys | Action |
|---|---|
| Option+Return | Open Terminal |
| Option+Q | Close window |
| Option+V | Toggle floating |
| Option+F | Fullscreen |
| Option+Shift+F | Maximize |
| Option+T | Toggle split direction |
| Option+P | Toggle pseudotiling |
| Option+Tab, Option+Shift+Tab | Next or previous window |
| Option+arrows or H J K L | Move focus |
| Option+Shift+arrows or H J K L | Move window |
| Option+Ctrl+arrows or H J K L | Resize window |
| Option+1 to 0 | Switch to workspace 1 to 10 |
| Option+Shift+1 to 0 | Move window to workspace 1 to 10 |
| Option+left drag | Move window |
| Option+right drag | Resize window |
| Option+S | Show or hide the `magic` scratchpad |
| Option+Shift+S | Move window to the `magic` scratchpad |
| Option+period | Scrolling layout: scroll one column |
| Option+comma | Scrolling layout: swap the column with the one on its left |
| Option+R | Scrolling layout: next preset column width |
| Option+Shift+R | Reload the config |
| Option+Shift+E | Exit landfall |

System Settings and Calculator float by default.

## Windows and the mouse

- Dragging a tiled window by its title bar onto another tile swaps the two on release.
- Dragging the edge of a tiled window resizes the split on release.
- A tiled window that resizes itself, for example with the zoom button, is put back on its tile. If the app insists on its size, landfall leaves it.
- A special workspace is a scratchpad that opens on top of the current workspace.
- On an empty workspace no window has the keyboard.

## Scrolling layout

`layout = scrolling` puts windows in columns on an endless horizontal strip, like Hyprland's scrolling layout. The screen shows a part of the strip, and the strip scrolls so the focused column is in view. Switch at run time with `landfall dispatch setlayout scrolling`.

- A new window gets its own column after the focused one. A single column fills the screen.
- The `scrolling { }` section takes Hyprland's options: `column_width`, `fullscreen_on_one_column`, `focus_fit_method`, `follow_focus`, `follow_min_visible`, `explicit_column_widths`, `wrap_focus`, `wrap_swapcol` and `direction`.
- `layoutmsg` takes Hyprland's messages: `move`, `colresize`, `fit`, `fit_into_view`, `center`, `focus`, `promote`, `expel`, `consume`, `consume_or_expel`, `swapcol` and `inhibit_scroll`.
- The window rule `scrolling_width 0.5` sets the starting column width of a window.
- A column that is partly in view is cut off by the screen edge. A column that is fully out of view is parked in a bottom corner on its side, because macOS does not allow a window fully off-screen.
- `direction = up` and `down` act as `right`. A fullscreen window leaves fullscreen when focus moves away. Pseudotiling is ignored in this layout.

## Configuration

The file is `~/.config/landfall/landfall.conf`. The first run writes the default config there.

The syntax is that of `hyprland.conf`.

```ini
$mainMod = ALT

general {
    gaps_in = 5
    gaps_out = 10
    border_size = 2
    col.active_border = rgba(33ccffee) rgba(00ff99ee) 45deg
    col.inactive_border = rgba(595959aa)
    layout = dwindle        # or master, or scrolling
}

input {
    follow_mouse = 1        # focus follows the mouse
}

animations {
    enabled = true
    live_resize = false     # landfall only
    bezier = myBezier, 0.05, 0.9, 0.1, 1.05
    animation = windows, 1, 7, myBezier
    animation = workspaces, 1, 6, default
}

bind = $mainMod, return, exec, open -na Terminal
binde = $mainMod CTRL, right, resizeactive, 40 0
bindm = $mainMod, mouse:272, movewindow
windowrule = float, class:^(com\.apple\.calculator)$
exec-once = open -a TextEdit
```

- `class` matches the bundle id or the app name. Window rules can match `class` and `title` only.
- The rule action `unmanaged` is a landfall addition. It leaves a window alone.
- `workspace = r[1-3], monitor:primary` and `workspace = r[4-10], monitor:secondary` split the workspaces between two displays. Primary is the main display in System Settings. While only one display is connected, it holds them all. Other workspace rules are ignored.
- `live_resize = false` is the default. A window takes its new size at once and only its position is animated. `true` resizes on every frame, as Hyprland looks.
- The `dwindle`, `master` and `decoration` sections are read too. `rounding = auto` follows each window’s corners when macOS reports them. Set a radius in points to override it, or use `0` for square borders.
- Settings that landfall does not support are ignored without an error. This includes `monitor`, `env`, `source` and `resize_on_border`.
- Binds for media keys, the scroll wheel and switches are skipped. So are binds inside a `submap`.
- Lines that cannot be parsed are reported with their line number and skipped.

Apply changes with `landfall reload`.

landfall remembers which workspace, tile and size every window has, and puts them back after a restart. For a minute after the start, an app that was relaunched gets its old place too. The file is `~/.local/state/landfall/session.json`. It holds app names but no window titles. To start fresh, stop landfall and delete it.

`LANDFALL_CONFIG` sets another config path. `LANDFALL_SOCKET` sets another socket path for both the daemon and the commands. Keep it short, because macOS limits it to about 100 bytes.

## Command line

`landfall <command>` sends a request to the running landfall.

| Command | Result |
|---|---|
| `dispatch <name> [args]` | Run a dispatcher |
| `clients`, `workspaces`, `monitors` | List them |
| `activewindow`, `activeworkspace` | Show the current one |
| `binds` | List key and mouse binds |
| `getoption <name>` | Show a config value |
| `keyword <name> <value>` | Change a value until the next reload |
| `reload` | Read the config again |
| `kill` | Stop landfall |
| `stats`, `stats reset` | Show or clear timing statistics |
| `version` | Show the version |
| `--batch "a ; b"` | Run several requests |

Add `-j` for JSON output from queries and `stats`.

```sh
landfall dispatch workspace 3
landfall dispatch movetoworkspace special:notes
landfall dispatch focuswindow class:TextEdit
landfall keyword general:gaps_in 8
landfall --batch "dispatch workspace 2 ; dispatch togglefloating"
```

`focuswindow` takes `class:REGEX`, `title:REGEX` or `address:0xHEX`.

## Speed

Measured on a MacBook Air M4 at 60 Hz with `scripts/e2e.sh` and `scripts/realapps.py`. Positions are read from the window server, not from landfall.

| What | Median | Worst |
|---|---|---|
| Key press to the first real window change, animations on | 4.0 ms | 6.4 ms |
| Key press to the first real window change, animations off | 4.7 ms | 16.0 ms |
| Key press to the first real change of a scroll step | 8 to 13 ms | 24 ms |
| An unbound key reaching the app, for comparison | 0.7 ms | |

- Swaps, workspace switches and scrolls run at 58 to 60 window positions per second, with no dropped frame and no step back.
- With real apps (Brave, Ghostty, Terminal, TextEdit) a layout change runs at 54 to 62 positions per second.
- The keys are synthetic and timed at the system input tap. Keyboard hardware delay is not included.
- An idle landfall uses 0.0 % CPU and about 29 MB of memory.
- `landfall stats` shows the same kind of numbers for your own session.

## Differences from Hyprland on Linux

- landfall is not a compositor. It moves other apps' windows through the Accessibility API.
- Hidden workspaces are parked in a bottom corner of the screen. A small sliver stays visible because macOS does not allow a window fully off-screen.
- A window that leaves the view slides along its row to the screen edge, then jumps to its corner. A window that enters slides in along its row.
- Borders are separate overlay windows drawn around each app window.
- App windows get no blur, opacity, shadows or rounding from landfall.
- Native macOS Spaces are not used.
- By default an animation moves a window but does not resize it step by step. Resizing a browser or another heavy app on every frame stutters on macOS. `live_resize = true` turns it on anyway.

## Known issues

- A Chromium browser sometimes takes only about 30 position updates per second during a workspace switch. The delay is inside the browser, which waits for the window server after each move. Other apps in the same switch keep 60.
- An app with a minimum size larger than its tile overlaps its neighbour. Brave refuses less than 500 by 375 points, which shows with four windows on a small screen.
- In the scrolling layout with several real apps, a slide stopped for about half a second in 3 of 100 scrolls. The cause is not known yet.
- Tested on one 60 Hz display only. Several displays and 120 Hz are implemented but not tested.

## Contributing

Bug reports and changes are welcome. [CONTRIBUTING.md](CONTRIBUTING.md) says how to build, test and send one. Report a security problem as [SECURITY.md](SECURITY.md) describes, not in an issue.

## License

[MIT](LICENSE)
