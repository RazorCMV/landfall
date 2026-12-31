# Changelog

## Unreleased

- Fixed: `##` in the config stands for one `#`. Before, everything after it was cut off.
- Fixed: a `match:` rule whose regex is cut at a comma is reported. Before, it loaded and never matched.
- Fixed: `bindmd`, a mouse bind with a description, works.
- Fixed: `getoption -j` answers valid JSON for `scrolling:direction` and `scrolling:explicit_column_widths`.
- Fixed: a maximized window has `"fullscreen": 1` in the JSON replies. Before, it had 2, like a fullscreen window.
- Fixed: `move` rules take `100%-20`, `100%-w-20` and `cursor x y`. A position landfall cannot read leaves the window where it opened.
- Fixed: a `workspace` rule with a very large number no longer picks another workspace.
- Fixed: in the master layout, `mfact -0.05` works at once after `mfact +0.05` has reached the limit.

## 0.4.1 (2026-12-31)

- Fixed: a command sent while landfall waits for Accessibility permission now fails with exit code 1. Before, it printed the notice and reported success.
- [Watch the 24-second intro](https://github.com/akunbeben/landfall/releases/download/v0.4.1/demo.mp4) to see how the scrolling layout works.

## 0.4.0 (2026-12-30)

The first release under the name landfall.

- Install, update and uninstall with one command. Nothing but macOS is needed.
- `landfall service install` starts landfall at login and after a crash. `status`, `restart` and `uninstall` go with it.
- Without Accessibility permission landfall now waits and starts once it is allowed. Before, it stopped with an error.
- `landfall --version` shows the version without a running landfall.
- `landfall --help` prints to standard output, so it can be piped.
- An empty `LANDFALL_CONFIG` or `XDG_STATE_HOME` counts as not set.
- The command is `landfall`, the config is `~/.config/landfall/landfall.conf`, and the environment variables start with `LANDFALL_`.
- landfall has a license: MIT.
- Fixed: with another display below, a window at the bottom of the screen could stay a little taller than its tile. This happened after a double-click on its title bar and after small resize steps.
- Releases are built and tested by a public workflow. Their files carry a build attestation.

## 0.3.0 (2026-12-30)

- Windows return to their workspace, tile and size after a restart. An app that is relaunched within a minute of the start gets its old place too.
- Fixed: a display that is plugged in or unplugged is noticed at once.
- Fixed: a border that macOS moves during a display change returns to its window.

## 0.2.0 (2026-12-30)

- Workspaces can be bound to a display with `workspace = r[1-3], monitor:primary` and `monitor:secondary`.
- Fixed: a display that comes back gets its workspaces and windows back.
- Fixed: windows return to their places after macOS moves them during a display change.
- Fixed: the border no longer disappears behind the focused window after a click, and it follows a window dragged by its title bar.

## 0.1.0 (2026-12-30)

- First release, with dwindle, master and scrolling layouts, `hyprland.conf` syntax, special workspaces, window rules, borders and a command line like `hyprctl`.
