# hyprmac

A Hyprland-style dynamic tiling window manager for macOS, written in Blood.
Goal: feel as fast and as smooth as Hyprland on Linux. Input-to-window latency and frame pacing are product requirements.

## Blood

- Blood 0.0.26 is installed (`blood`). Read `~/.agents/skills/blood/SKILL.md` before writing any `.blood` code. `references/language.md`, `references/traps.md` and `references/errors.md` sit beside it. `blood guide <topic>` and `blood show --docs <symbol>` work offline.
- Inner loop: `blood test <your file or dir>`. Finish gate: `blood check`, `blood lint`, `blood build -o build/hyprmac`.
- The store must live outside the checkout. If the default store misbehaves, run with `BLOOD_DB=$(mktemp -d)`.
- A syntax error in any file blocks every `blood` command in that checkout. Keep your tree parsing.

## Architecture: functional core, imperative shell

```
macOS  <->  shim/*.c (flat C API, hm.h)  <->  src/platform (binding + adapter)   shell
                                                    |
                                              src/main.blood (event loop)          shell
                                                    |
        src/config   src/wm   src/layout   src/anim   src/ipc                      pure core
```

- Core modules are pure. No FFI, no clock, no files. Time, config and loaded data come in as arguments. They return values or `hm.Effect`s. Test them with plain inputs and outputs, no mocks.
- The shell is thin: it reads events from the shim, calls the core, carries out effects. No window-management decisions in the shell or in C.
- The loop: `hm_next_event` -> `hm.Event` -> `hm.wm.step` -> `hm.Effect`s -> `hm.anim.Engine` -> `hm_set_frames`.
- Blood never receives callbacks from C. The shim queues events and Blood polls them.

## Layout of the repo

| Path | What it is |
|---|---|
| `src/types.blood`, `src/geo.blood`, `src/config/model.blood`, `shim/hm.h`, `shim/hm_internal.h` | Contracts between modules. Change them deliberately, and update every side in the same commit. |
| `src/main.blood`, `src/platform/` | The shell: event loop, effects, FFI binding and adapter. |
| `src/wm/`, `src/layout/`, `src/anim/`, `src/config/`, `src/ipc/`, `src/perf/` | The pure core. |
| `shim/hm_core.c`, `shim/hm_window.c` | Event queue, run loop, Accessibility windows, frame writes. |
| `shim/hm_input.c`, `shim/hm_border.m`, `shim/hm_ipc.c` | Event tap, border rings, socket, exec. |
| `shim/hm_stubs.c` | Weak no-op fallbacks. A new shim function gets a stub here first. |
| `shim/tests/`, `tools/`, `scripts/e2e.*`, `scripts/realapps.*` | Shim harnesses, test window app, window-server probe, live suites. |

- Do not add companion functions on contract types (`hm.Rect`, `hm.config.Config`, ...) outside the contract files. Use `priv fn` helpers in your own namespace.
- `hm.config.dispatch_text` and `hm.config.get_option` match every `Dispatch` variant and model option. Extend them when you add one.
- Several agents may work here at once, each in its own git worktree and branch. Keep to the files your task names.

## Performance rules

- Nothing on the main thread may wait on another app. Accessibility calls to other apps run on shim-owned queues with short messaging timeouts.
- Per-frame paths (animation tick, frame application, mouse drag) do not allocate in steady state. Reuse buffers.
- Never send an Accessibility write that would not change anything.

## Live testing on this Mac

- This is the user's working machine. Only move, resize, focus or close windows that you opened yourself for the test. Close them when done.
- AeroSpace (the user's current tiling manager) is running and must stay on, except during a live test. Wrap every live test in `scripts/aero-off <command>`: it pauses AeroSpace for the duration of the command and turns it back on after. Never call `aerospace enable` yourself and never quit AeroSpace.
- The wrapper also gives live tests turns: a second caller waits until the first has finished. Keep each wrapped command under about two minutes.
- Run the daemon under test with `HYPRMAC_ONLY=<app name or pid:N>` so it manages only your test windows, a short `HYPRMAC_SOCKET` path of your own, and a `HYPRMAC_CONFIG` without key binds. `HYPRMAC_DRY=1` observes without touching anything.
- `scripts/e2e.sh` is the live acceptance suite. It must stay green.
- The terminal that runs you already has Accessibility permission. Child processes inherit it.
- Kill every test process you start. Do not leave event taps, overlay windows or sockets behind.

## Documentation and style

- Do not create Markdown files, plans or reports. Code, tests and commit messages are the record.
- Comments say what the code cannot: a constraint, a macOS quirk, a reason. Short complete sentences.
- User-facing text (errors, CLI help, default config comments) uses short plain sentences.
