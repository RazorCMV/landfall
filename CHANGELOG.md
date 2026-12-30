# Changelog

Releases up to 0.3.0 were published under the old name, hyprmac.

## Unreleased

- hyprmac is now landfall. The command, the paths and the environment variables have the new name. The README has [upgrade steps](README.md#upgrade-from-hyprmac-030).
- The first start copies the config and the saved layout of hyprmac to the new place.
- The project has a license: MIT.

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
