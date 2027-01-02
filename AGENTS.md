# landfall

A Hyprland-style dynamic tiling window manager for macOS, written in Blood.
Goal: feel as fast and as smooth as Hyprland on Linux. Input-to-window latency and frame pacing are product requirements.

## Blood

- The project uses Blood 0.0.26 (`blood --version`). Read the Blood skill before writing any `.blood` code. The installer puts it in `~/.blood/toolchains/v0.0.26/share/skill/SKILL.md`, with `references/language.md`, `references/traps.md` and `references/errors.md` beside it. `blood guide <topic>` and `blood show --docs <symbol>` work offline.
- Inner loop: `blood test <your file or dir>`. Finish gate: `blood check`, `blood lint`, `blood build -o build/landfall`.
- The store must live outside the checkout. If the default store misbehaves, run with `BLOOD_DB=$(mktemp -d)`.
- A syntax error in any file blocks every `blood` command in that checkout. Keep your tree parsing. Blood also reads `.blood` files in folders that git ignores, such as `build/`.

## Architecture: functional core, imperative shell

```
macOS  <->  shim/*.c (flat C API, hm.h)  <->  src/platform (binding + adapter)   shell
                                                    |
                                              src/main.blood (event loop)          shell
                                                    |
  src/config   src/wm   src/layout   src/anim   src/ipc   src/service             pure core
```

- Core modules are pure. No FFI, no clock, no files. Time, config and loaded data come in as arguments. They return values or `hm.Effect`s. Test them with plain inputs and outputs, no mocks.
- The shell is thin: it reads events from the shim, calls the core, carries out effects. No window-management decisions in the shell or in C.
- The loop: `hm_next_event` -> `hm.Event` -> `hm.wm.step` -> `hm.Effect`s -> `hm.anim.Engine` -> `hm_set_frames`.
- Blood never receives callbacks from C. The shim queues events and Blood polls them.
- The event loop runs on a thread of its own. The main thread belongs to AppKit and the window server, which can hold it for hundreds of milliseconds. A shim function that needs the main thread passes its work on with `hm_to_main` and does not wait.

## Layout of the repo

| Path | What it is |
|---|---|
| `src/types.blood`, `src/geo.blood`, `src/config/model.blood`, `shim/hm.h`, `shim/hm_internal.h` | Contracts between modules. Change them deliberately, and update every side in the same commit. |
| `src/main.blood`, `src/platform/` | The shell: event loop, effects, FFI binding and adapter, launchd. |
| `src/wm/`, `src/layout/`, `src/anim/`, `src/config/`, `src/ipc/`, `src/perf/`, `src/service/` | The pure core. |
| `shim/hm_core.c`, `shim/hm_window.c` | Event queue, run loop, Accessibility windows, frame writes. |
| `shim/hm_input.c`, `shim/hm_swipe.c`, `shim/hm_border.m`, `shim/hm_ipc.c` | Event tap, trackpad swipes, border rings, socket, exec. |
| `shim/hm_stubs.c` | Weak no-op fallbacks. A new shim function gets a stub here first. |
| `shim/tests/`, `tools/`, `scripts/e2e.*`, `scripts/realapps.*` | Shim harnesses, test window app, window-server probe, live suites. |
| `scripts/live-test` | Runs one live test at a time. |
| `install.sh`, `scripts/test-install` | What users pipe into `sh`, and its test. |
| `scripts/install`, `scripts/release` | Install from this checkout. The steps of a release. |

- Do not add companion functions on contract types (`hm.Rect`, `hm.config.Config`, ...) outside the contract files. Use `priv fn` helpers in your own namespace.
- `hm.config.dispatch_text` and `hm.config.get_option` match every `Dispatch` variant and model option. Extend them when you add one.
- The version lives in `src/version.blood` and nowhere else. The Blood version lives in `package.blood`.
- Others may work here at the same time. Use your own branch or worktree, and keep to the files your task needs.

## Performance rules

- Nothing on the event loop may wait on another app, on AppKit or on the window server. Accessibility calls to other apps run on shim-owned queues with short messaging timeouts.
- The queue of an app carries its frames. Anything slow on it stops its windows in the middle of a slide, so window server queries run on another queue and use a connection of their own. Giving a window the keyboard, raising it and asking who has the keyboard go to the side queue of the app.
- `landfall stats` counts the frames that landfall sent. An app can still be late with them, so judge smoothness by what the window server reports (`tools/winpos`), with real apps.
- Per-frame paths (animation tick, frame application, mouse drag) do not allocate in steady state. Reuse buffers.
- Never send an Accessibility write that would not change anything.

## Live testing

A live test moves real windows on a Mac that someone is using.

- Ask the user for a turn before every live test, and say when you are done. They work on the same Mac.
- Only move, resize, focus or close windows that you opened yourself for the test. Close them when done.
- Wrap every live test in `scripts/live-test <command>`. It gives live tests turns: a second caller waits until the first has finished. Keep each wrapped command under about two minutes.
- The wrapper refuses to start while another tiling manager runs, and an everyday landfall counts as one. Do not stop, pause, quit or restart it yourself. Ask the user to stop it, or to set `LANDFALL_TEST_PAUSE` and `LANDFALL_TEST_RESUME`. The top of the script explains them.
- Run the daemon under test with `LANDFALL_ONLY=<app name or pid:N>` so it manages only your test windows, a short `LANDFALL_SOCKET` path of your own, and a `LANDFALL_CONFIG` without key binds. `LANDFALL_DRY=1` observes without touching anything.
- `scripts/e2e.sh` is the live acceptance suite. It must stay green. So must `scripts/shim-tests --live`, which tests the C shim on its own.
- The first line of every file in `shim/tests/` says what it needs. `scripts/shim-tests` and CI run each one that needs nothing. The others print `NOT RUN` and the reason where they cannot run.
- The daemon needs Accessibility permission, which it gets from the terminal or app that started you. If it says the permission is missing, ask the user to grant it.
- Never run `landfall service install`, `install.sh` or `scripts/install` with the user's real home folder. `scripts/test-install` uses a temporary one.
- Kill every test process you start. Do not leave event taps, overlay windows or sockets behind.

## Documentation and style

- Do not create new Markdown files, plans or reports. Code, tests and commit messages are the record. `CHANGELOG.md` lists what users notice.
- Comments say what the code cannot: a constraint, a macOS quirk, a reason. Short complete sentences.
- User-facing text (errors, CLI help, default config comments) uses short plain sentences.
