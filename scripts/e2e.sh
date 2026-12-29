#!/bin/sh
# Live end-to-end test of build/hyprmac on this Mac. It touches only windows of tools/testwin.
# Usage: scripts/e2e.sh [scenario...]     Without names it runs all. Names: see scripts/e2e.py.
# HYPRMAC_BIN=<file> tests that binary instead of building this checkout.
root=$(cd "$(dirname "$0")/.." && pwd) || exit 1
cd "$root" || exit 1
# Shared with every other live test on this Mac, so parallel runs count each other.
aero_off=scripts/aero-off
[ -x "$aero_off" ] || aero_off=$root/scripts/aero-off

tools/build.sh || exit 1
if [ -z "$HYPRMAC_BIN" ]; then
    mkdir -p build
    blood build -o build/hyprmac || { echo "FAIL  build  blood build failed"; exit 1; }
    HYPRMAC_BIN=$root/build/hyprmac
fi
export HYPRMAC_BIN PYTHONDONTWRITEBYTECODE=1

# Two runs at once would manage each other's windows, so a second run waits for its turn.
lock=${TMPDIR:-/tmp}/hyprmac-e2e.lock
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
# Live tests of other agents hold a file here while they run. They share the screen, the
# cursor and the keyboard with this one, and both would report failures that are not there.
others() {
    for f in "${TMPDIR:-/tmp}"/hyprmac-aero-off/pid.*; do
        [ -e "$f" ] && kill -0 "${f##*.}" 2>/dev/null && return 0
    done
    return 1
}
waited=0
while others; do
    [ "$waited" = 0 ] && echo "Waiting for another live test to finish."
    if [ "$waited" -ge 600 ]; then
        echo "The other live test did not finish. Nothing was tested." >&2
        rm -rf "$lock"
        exit 1
    fi
    sleep 1
    waited=$((waited + 1))
done
work=$(mktemp -d "${TMPDIR:-/tmp}/hme2e.XXXXXX") || exit 1

cleanup() {
    trap - EXIT INT TERM HUP
    # Stop the Python part, not aero-off: that one must live on to turn AeroSpace back on.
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

"$aero_off" /usr/bin/env python3 "$root/scripts/${HYPRMAC_E2E:-e2e.py}" "$work" "$@" &
runner=$!
wait "$runner"
status=$?
runner=
exit $status
