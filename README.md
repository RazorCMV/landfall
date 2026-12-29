# hyprmac

hyprmac is a Hyprland-style dynamic tiling window manager for macOS. It is written in Blood with a thin C shim.

In use, new windows tile themselves in a dwindle or master layout. You move focus, windows and workspaces with the keyboard or the mouse. A gradient border marks the focused window.

## Requirements

- macOS 15 or later on Apple silicon.
- Blood 0.0.26. Get it at https://github.com/anomalyco/blood.
- Xcode Command Line Tools.
- Accessibility permission for the app that launches hyprmac, usually your terminal. Grant it in System Settings, Privacy & Security, Accessibility.
- No other tiling manager while hyprmac runs. This includes AeroSpace, yabai and Amethyst. For AeroSpace, run `aerospace enable off`.

## Install and run

```sh
scripts/install   # builds build/hyprmac and links it to ~/.local/bin/hyprmac
hyprmac           # runs in the foreground
```

The link points into this checkout, so keep the checkout in place.

Stop hyprmac with `hyprmac kill` from another terminal, Ctrl-C, or Option+Shift+E. Windows parked on hidden workspaces come back on exit.

To try it on a few apps only, set `HYPRMAC_ONLY` to a comma-separated list of app names or bundle ids. Other windows are left alone.

```sh
HYPRMAC_ONLY=Terminal,com.apple.TextEdit hyprmac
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
| Option+Shift+R | Reload the config |
| Option+Shift+E | Exit hyprmac |

System Settings and Calculator float by default.

## Configuration

The file is `~/.config/hyprmac/hyprmac.conf`. The first run writes the default config there. Set `HYPRMAC_CONFIG` to use another path.

The syntax is that of `hyprland.conf`.

```ini
$mainMod = ALT

general {
    gaps_in = 5
    gaps_out = 10
    border_size = 2
    col.active_border = rgba(33ccffee) rgba(00ff99ee) 45deg
    layout = dwindle        # or master
}

input {
    follow_mouse = 1        # focus follows the mouse
}

animations {
    enabled = true
    live_resize = true      # hyprmac only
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
- The rule action `unmanaged` is a hyprmac addition. It leaves a window alone.
- `live_resize = false` gives a window its new size at once. Only its position is animated.
- The `dwindle`, `master` and `decoration` sections are read too. `rounding` shapes the focus border only.
- Settings that hyprmac does not support are ignored without an error. This includes `monitor`, `env`, `source`, `resize_on_border` and `col.inactive_border`.
- Binds for media keys, the scroll wheel and switches are skipped. So are binds inside a `submap`.
- Lines that cannot be parsed are reported with their line number and skipped.

Apply changes with `hyprmac reload`.

## Command line

`hyprmac <command>` sends a request to the running hyprmac.

| Command | Result |
|---|---|
| `dispatch <name> [args]` | Run a dispatcher |
| `clients`, `workspaces`, `monitors` | List them |
| `activewindow`, `activeworkspace` | Show the current one |
| `reload` | Read the config again |
| `kill` | Stop hyprmac |
| `stats`, `stats reset` | Show or clear timing statistics |
| `version` | Show the version |

Add `-j` for JSON output from queries and `stats`.

```sh
hyprmac dispatch workspace 3
hyprmac dispatch movefocus l
hyprmac -j clients
hyprmac dispatch setlayout master
```

## Differences from Hyprland on Linux

- hyprmac is not a compositor. It moves other apps' windows through the Accessibility API.
- Hidden workspaces are parked in a bottom corner of the screen. A small sliver stays visible because macOS does not allow a window fully off-screen.
- App windows get no blur, opacity, shadows or rounding from hyprmac.
- Native macOS Spaces are not used.
- An animation that resizes a slow app on every frame can stutter. Set `live_resize = false` for that.

## Development

```sh
blood test       # unit tests
blood check      # type check
scripts/e2e.sh   # live test on this Mac
```

`e2e.sh` opens its own test windows and needs Python 3. It pauses AeroSpace while it runs.

The pure core is in `src/wm`, `src/layout`, `src/anim`, `src/config` and `src/ipc`. The shell is `src/main.blood`, `src/platform` and `shim/`. See [AGENTS.md](AGENTS.md) for the rest.
