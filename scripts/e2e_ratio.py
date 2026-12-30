"""Repeats swaps beside a slow app and counts how often the split ratio breaks.

Run it through scripts/e2e.sh: LANDFALL_E2E=e2e_ratio.py scripts/e2e.sh [ROUNDS]
"""

import sys
import time

rounds = int(sys.argv.pop()) if len(sys.argv) > 2 else 8
from e2e import SLOW_MS, Session, children, clicks, fmt, others, stop  # noqa: E402

try:
    for live in (True, False):
        for slow_ms in (0, SLOW_MS):
            broken = []
            pressed = clicks()
            with Session(0, anim=True, live=live) as s:
                s.open(slow=slow_ms) if slow_ms else s.open()
                s.open(), s.open()
                home = sorted(s.real().values())
                for i in range(rounds):
                    log = len(s.err.read_text())
                    s.send("swapwindow", "lr"[i % 2])
                    time.sleep(0.6)
                    now = sorted(s.settle(quiet=0.2).values())
                    if any(max(abs(a - b) for a, b in zip(p, q)) > 2 for p, q in zip(home, now)):
                        broken.append(f"swap {i + 1}: " + " ".join(fmt(r) for r in now))
                        # A debug build may print the events it saw.
                        print(broken[-1], f"clicks by others so far {clicks() - pressed}, other live tests {others()}", s.err.read_text()[log:][:1500], sep="\n", flush=True)
                        s.do("setlayout", "master")
                        s.do("setlayout", "dwindle")
                        home = sorted(s.real().values())
            print(f"live_resize {live}, slow app {slow_ms} ms: tiles changed size in {len(broken)} of {rounds} swaps, {clicks() - pressed} clicks by others", *broken[:3], sep="\n    ", flush=True)
finally:
    for p in children:
        stop(p)
