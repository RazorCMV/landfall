#!/bin/sh
# Live end-to-end test of build/landfall on this Mac. It touches only windows of tools/testwin.
# Usage: scripts/e2e.sh [scenario...]     Without names it runs all, in seven turns of about a
# minute. Names: see scripts/e2e.py.
# scripts/live-test says what to do about a tiling manager that is running.
# LANDFALL_BIN=<file> tests that binary instead of building this checkout.
root=$(cd "$(dirname "$0")/.." && pwd) || exit 1
cd "$root" || exit 1
live_test=$root/scripts/live-test

tools/build.sh || exit 1
if [ -z "$LANDFALL_BIN" ]; then
    mkdir -p build
    blood build -o build/landfall || { echo "FAIL  build  blood build failed"; exit 1; }
    LANDFALL_BIN=$root/build/landfall
fi
export LANDFALL_BIN PYTHONDONTWRITEBYTECODE=1

# Two runs at once would manage each other's windows, so a second run waits for its turn.
lock=${TMPDIR:-/tmp}/landfall-e2e.lock
waited=0
while ! mkdir "$lock" 2>/dev/null; do
    if ! kill -0 "$(cat "$lock/pid" 2>/dev/null)" 2>/dev/null; then
        # No live owner. Look twice, because a new owner writes its pid just after the mkdir.
        sleep 1
        kill -0 "$(cat "$lock/pid" 2>/dev/null)" 2>/dev/null || rm -rf "$lock"
        continue
    fi
    [ "$waited" = 0 ] && echo "Waiting for another e2e run to finish."
    [ "$waited" -ge 300 ] && { echo "The other e2e run did not finish. Try again later." >&2; exit 1; }
    sleep 1
    waited=$((waited + 1))
done
echo $$ > "$lock/pid"
work=$(mktemp -d "${TMPDIR:-/tmp}/hme2e.XXXXXX") || exit 1

cleanup() {
    trap - EXIT INT TERM HUP
    # Stop the Python part, not live-test: that one must live on to resume a paused tiling manager.
    if [ -n "$runner" ]; then
        kill "$(cat "$work/runner.pid" 2>/dev/null)" 2>/dev/null
        wait "$runner" 2>/dev/null
    fi
    # The runner stops its own children. This catches what a crashed runner left behind.
    while read -r pid name; do
        case $(ps -o comm= -p "$pid" 2>/dev/null) in *"$name") kill -9 "$pid" 2>/dev/null ;; esac
    done 2>/dev/null < "$work/pids"
    rm -rf "$work" "$lock"
}
trap cleanup EXIT
trap 'cleanup; exit 130' INT TERM HUP

# One turn on the screen. live-test waits until no other live test runs.
turn() {
    echo "$@" >> "$work/planned"
    "$live_test" /usr/bin/env python3 "$root/scripts/${LANDFALL_E2E:-e2e.py}" "$work" "$@" &
    runner=$!
    wait "$runner"
    code=$?
    runner=
    [ "$code" = 0 ] || status=$code
}
status=0
if [ $# -gt 0 ] || [ -n "$LANDFALL_E2E" ]; then
    turn "$@"
else
    # Several turns of less than a minute, so other live tests get the screen in between.
    turn tiling focus movement workspaces floating layouts closing leaving requests extras borders second stubborn
    turn nativedrag mousebinds readback displays
    turn nativefs
    turn hotkeys races
    turn scrolling columns tapeoptions
    turn scrollmotion quicksteps slides
    turn latency smoothness moveonly slowapp idle
fi
[ -n "$LANDFALL_E2E" ] || /usr/bin/env python3 "$root/scripts/e2e.py" "$work" --summary
exit $status
