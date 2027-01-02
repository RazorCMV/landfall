# Contributing

Open an issue before a large change, so we can agree on the behaviour first. Hyprland's behaviour is the reference. If the Hyprland wiki describes it, landfall should do the same, unless macOS does not allow it.

## Build and test

You need a Mac with Apple silicon, macOS 15 or later, the Xcode Command Line Tools and [Blood](https://github.com/anomalyco/blood) 0.0.26. This installs that version of Blood into `~/.blood`:

```sh
xcode-select --install   # skip this if you have them
curl -fsSLO https://raw.githubusercontent.com/anomalyco/blood/v0.0.26/tools/install/install.sh
sh install.sh --version 0.0.26
export PATH="$HOME/.blood/bin:$PATH"
```

Then, in a checkout of this repository:

```sh
blood test                       # unit tests, no windows are touched
blood check
blood lint                       # advice lines are fine, errors are not
mkdir -p build
blood build -o build/landfall
```

If you change `shim/`, also run its tests:

```sh
scripts/shim-tests               # the ones that need no display, CI runs these too
scripts/shim-tests --live        # all of them, see "Test on your own Mac" first
```

`scripts/install` builds the checkout and installs it like a release, with the same options as `install.sh`. macOS sees every build as a new program, so you may have to allow it again.

Run all four before you send a change. CI runs them too. If you change `install.sh`, also run `scripts/release package` and `scripts/test-install`. That test uses a home folder of its own.

- A syntax error in any `.blood` file stops every `blood` command in the checkout. This includes files in `build/`.
- If Blood reports trouble with its store, try again with `BLOOD_DB=$(mktemp -d)`.

## How the code is split

The core decides and the shell acts.

- The core is `src/wm`, `src/layout`, `src/anim`, `src/config`, `src/ipc`, `src/perf` and `src/service`. It has no FFI, no clock and no files. Time, config and loaded data come in as arguments. Decisions go out as values or `hm.Effect`s.
- The shell is `src/main.blood`, `src/platform` and `shim/`. It reads events, calls the core and carries out the result. It makes no window-management decisions, and neither does the C code.
- Test the core with plain inputs and outputs, without mocks.
- `src/types.blood`, `src/geo.blood`, `src/config/model.blood`, `shim/hm.h` and `shim/hm_internal.h` are contracts between modules. Change every side of a contract in the same commit.
- `hm` and `hm_` are the internal prefix. Keep using them.

## Performance rules

Input latency and frame pacing are product requirements.

- Nothing on the event loop may wait on another app, on AppKit or on the window server. Accessibility calls to other apps run on queues that the shim owns, with short timeouts.
- Animation ticks, frame writes and mouse drags do not allocate in steady state. Reuse buffers.
- Never send an Accessibility write that would not change anything.

If you touch one of these paths, put `landfall stats` from before and after in the pull request.

## Test on your own Mac

Start with a dry run. It decides everything but touches no window, key or mouse:

```sh
LANDFALL_DRY=1 LANDFALL_SOCKET=/tmp/lf.sock build/landfall
LANDFALL_SOCKET=/tmp/lf.sock build/landfall clients   # in another terminal
```

To try a change for real on one app only, name it with `LANDFALL_ONLY`. Use a config without binds, so your keys keep working:

```sh
touch /tmp/lf.conf
LANDFALL_ONLY=TextEdit LANDFALL_CONFIG=/tmp/lf.conf LANDFALL_SOCKET=/tmp/lf.sock build/landfall
```

`scripts/e2e.sh` is the live suite. It opens its own test windows and manages only those.

- It needs Python 3 and Accessibility permission for your terminal.
- It moves the cursor, sends clicks and keys, and takes the focus. Leave the keyboard and the mouse alone until it ends.
- `scripts/e2e.sh tiling focus` runs only the named scenarios.
- It works with one display or several. Most scenarios use the main one. `displays` needs at least two and tests how they work together.

`scripts/realapps.py` measures real apps in separate instances. It skips groups whose apps you do not have.

### If you already run a tiling manager

It would move the test windows too, so live tests do not start while AeroSpace, yabai, Amethyst or your everyday landfall runs. Stop it first, or tell the wrapper how to pause it:

```sh
export LANDFALL_TEST_PAUSE="aerospace enable off"
export LANDFALL_TEST_RESUME="aerospace enable on"
scripts/e2e.sh
```

Without a tiling manager you need neither. Another manager that the wrapper does not know is not detected, so stop it by hand.

## Send a change

- Keep a pull request to one subject.
- Add a unit test for behaviour in the core. If you change motion, focus or borders, run the live suite and say so.
- Write the commit subject like the existing ones: `type(scope): what changes`, for example `fix(border): follow window server reports for raises and drags`. The types in use are `feat`, `fix`, `perf`, `test`, `docs` and `chore`.
- Use the commit body to say why, and which macOS behaviour made it necessary.
- Add a line to `CHANGELOG.md` if users will notice the change.
- Write messages and help text in short plain sentences.

By sending a change you agree to publish it under the [MIT license](LICENSE).

## Make a release

This is for maintainers.

1. Set the version in `src/version.blood`. It is the only place.
2. Give `CHANGELOG.md` a section `## X.Y.Z (date)`. It becomes the release notes.
3. Run `scripts/e2e.sh` on a real Mac. CI cannot.
4. Run `scripts/release check vX.Y.Z`, commit and wait for CI.
5. Push the tag `vX.Y.Z`. The release workflow tests, builds, signs and publishes.

The workflow signs with the key in the secrets `SIGNING_KEY` and `SIGNING_PASSWORD`. Keep a copy of that key: with another one, every user has to allow landfall again. `gh workflow run Release` tries all steps except publishing.
