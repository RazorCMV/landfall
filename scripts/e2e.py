"""The scenarios behind scripts/e2e.sh. Run that script, not this file.

Positions come from the window server (tools/winpos) and focus from the test app itself.
landfall's own answers are only compared against those. One failed case is one FAIL line.
"""

import ctypes
import json
import os
import random
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WINPOS = str(ROOT / "build/tools/winpos")
INPUT = str(ROOT / "build/tools/hminput")
TESTWIN = str(ROOT / "build/tools/hmtestwin")
LANDFALL = os.environ["LANDFALL_BIN"]
WORK = Path(sys.argv[1])
# LANDFALL_E2E_KEEP=<dir> keeps the raw motion samples for a closer look.
KEEP = Path(os.environ["LANDFALL_E2E_KEEP"]) if os.environ.get("LANDFALL_E2E_KEEP") else None

GAPS_IN, GAPS_OUT, BORDER = 6, 12, 2
EDGE = GAPS_OUT + BORDER            # window edge to screen edge
BETWEEN = 2 * (GAPS_IN + BORDER)    # window edge to window edge
TOL = 2.0                           # points
SLIVER = 60                         # a parked window may show at most this much, each way
ANIM_MS = 500
SLOW_MS = 80

# What "as fast and as smooth as Hyprland" means here. The window server shows new
# positions once per display refresh, so frames are the unit.
MAX_LATENCY_FRAMES = 2.0            # median, dispatch to first real change
MAX_WORST_LATENCY_MS = 100.0
MAX_IPC_MS = 5.0
# Share of refreshes that show a new position. 0.8 would accept 60 a second on a 75 Hz display,
# which is what a clock that follows a 60 Hz display beside it gives.
MIN_RATE = 0.9
MAX_GAP_FRAMES = 3                  # positions change once per refresh, so gaps are whole frames

CONFIG = """
general {{
    gaps_in = {gi}
    gaps_out = {go}
    border_size = {b}
    layout = dwindle
}}
dwindle {{
    preserve_split = true
    force_split = 2
}}
input {{
    follow_mouse = {follow}
}}
animations {{
    enabled = {anim}
    live_resize = {live}
    bezier = linear, 0, 0, 1, 1
    animation = global, 1, {ds}, linear
    animation = windows, 1, {ds}, linear
    animation = windowsIn, 1, {ds}, linear
    animation = windowsMove, 1, {ds}, linear
    animation = workspaces, 1, {ds}, linear
}}
"""

# With several displays each one shows a workspace of its own. This keeps the numbered ones on the
# main display, so that `workspace 2` hides workspace 1 whatever is connected.
ON_MAIN = "workspace = r[1-10], monitor:primary\n"

results = []
numbers = []
children = []
overlapped = []
took = []
clicked = []


class Failed(Exception):
    pass


def need(cond, message):
    if not cond:
        raise Failed(message)


class case:
    """One PASS/FAIL line. A failure inside the block never leaves it."""

    def __init__(self, name):
        self.name, self.note, self.ok = name, "", False

    def __enter__(self):
        return self

    def __exit__(self, kind, err, tb):
        if err is not None and not isinstance(err, Exception):
            return False
        ok = self.ok = err is None
        text = self.note if ok else (str(err) if isinstance(err, Failed) else f"{kind.__name__}: {err}")
        results.append((ok, self.name))
        print(f"{'PASS' if ok else 'FAIL'}  {self.name}{'  | ' + text if text else ''}", flush=True)
        return True


def number(name, text):
    numbers.append((name, text))
    print(f"      {name}: {text}", flush=True)


def now_ns():
    return time.clock_gettime_ns(time.CLOCK_UPTIME_RAW)  # the clock winpos --watch uses


def spawn(args, **kw):
    kw.setdefault("stdin", subprocess.DEVNULL)
    p = subprocess.Popen(args, **kw)
    children.append(p)
    with open(WORK / "pids", "a") as f:
        f.write(f"{p.pid} {os.path.basename(args[0])}\n")
    return p


def stop(p, sig=signal.SIGTERM, timeout=3):
    if p.poll() is None:
        p.send_signal(sig)
        try:
            p.wait(timeout)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()


def fmt(r):
    return "(" + ",".join(f"{v:g}" for v in r) + ")"


def far(a, b):
    return max(abs(p - q) for p, q in zip(a, b))


lister = None


def bounds(pids):
    """Every window of those processes, as the window server sees it now."""
    global lister
    if not lister:
        lister = spawn([WINPOS, "--serve"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    lister.stdin.write(",".join(map(str, pids)) + "\n")
    lister.stdin.flush()
    return json.loads(lister.stdout.readline())


quartz = ctypes.CDLL("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics")
quartz.CGEventSourceCounterForEventType.argtypes = [ctypes.c_int32, ctypes.c_uint32]
quartz.CGEventSourceCounterForEventType.restype = ctypes.c_uint32
own_clicks = 0


def clicks():
    """Left mouse presses in this login session so far, minus the ones hminput made."""
    return quartz.CGEventSourceCounterForEventType(0, 1) - own_clicks


def others():
    """Other live tests. They share the cursor, focus and CPU with this run."""
    folder = Path(os.environ.get("TMPDIR", "/tmp")) / "landfall-live-test"
    out = []
    for f in folder.glob("pid.*"):
        pid = int(f.suffix[1:])
        try:
            os.kill(pid, 0)
        except OSError:
            continue
        if pid != os.getppid():
            out.append(pid)
    return out


def frame_of(s):
    return s["x"], s["y"], s["w"], s["h"]


def usable_of(s):
    return s["vx"], s["vy"], s["vw"], s["vh"]


# The main display comes first. Every scenario except `displays` keeps its workspaces there.
SCREENS = json.loads(subprocess.check_output([WINPOS, "--screens"]))
SCREEN = SCREENS[0]
FULL, USABLE = frame_of(SCREEN), usable_of(SCREEN)
FRAME_MS = 1000 / SCREEN["hz"]


def inset(r, d):
    return (r[0] + d, r[1] + d, r[2] - 2 * d, r[3] - 2 * d)


TILED_ALONE = inset(USABLE, EDGE)


def visible(r, on=FULL):
    """Width and height of the part of r that is on a display."""
    w = min(r[0] + r[2], on[0] + on[2]) - max(r[0], on[0])
    h = min(r[1] + r[3], on[1] + on[3]) - max(r[1], on[1])
    return max(w, 0), max(h, 0)


def parked(r, home=FULL):
    """In a bottom corner of its display, and no more than a sliver of it on any display."""
    shown = [visible(r, frame_of(q)) for q in SCREENS]
    return all(min(w, h) == 0 or (w <= SLIVER and h <= SLIVER) for w, h in shown) and r[1] > home[1] + home[3] / 2


def display_toward(d, start=SCREEN):
    """The nearest display in direction d that shares a stretch of that edge. None without one."""
    a, best = frame_of(start), None
    for q in SCREENS:
        b = frame_of(q)
        ahead = {"l": a[0] - b[0] + (a[2] - b[2]) / 2, "r": b[0] - a[0] + (b[2] - a[2]) / 2,
                 "u": a[1] - b[1] + (a[3] - b[3]) / 2, "d": b[1] - a[1] + (b[3] - a[3]) / 2}[d]
        if q is not start and ahead > 0 and shared(a, b, 1 if d in "lr" else 0) > 0 and (best is None or ahead < best[0]):
            best = ahead, q
    return best and best[1]


def shared(a, b, axis):
    """Length of the overlap of a and b along an axis (0 x, 1 y)."""
    return min(a[axis] + a[axis + 2], b[axis] + b[axis + 2]) - max(a[axis], b[axis])


def beside(rects, wid, d):
    """Windows that geometry allows as the neighbor of wid in direction d."""
    me, out = rects[wid], []
    for o, r in rects.items():
        if o == wid:
            continue
        gap, axis = {
            "l": (me[0] - (r[0] + r[2]), 1),
            "r": (r[0] - (me[0] + me[2]), 1),
            "u": (me[1] - (r[1] + r[3]), 0),
            "d": (r[1] - (me[1] + me[3]), 0),
        }[d]
        if abs(gap - BETWEEN) <= TOL and shared(me, r, axis) > BETWEEN:
            out.append(o)
    return out


def need_tiled(rects, between=BETWEEN, inner=TILED_ALONE):
    """The windows fill the usable area with the configured gaps."""
    need(rects, "no windows")
    BETWEEN = between
    for wid, r in rects.items():
        out = max(inner[0] - r[0], inner[1] - r[1], r[0] + r[2] - inner[0] - inner[2], r[1] + r[3] - inner[1] - inner[3])
        need(out <= TOL, f"window {wid} {fmt(r)} is {out:g} pt outside the gapped area {fmt(inner)}")
    items = list(rects.items())
    for i, (a, ra) in enumerate(items):
        for b, rb in items[i + 1:]:
            gap = max(-shared(ra, rb, 0), -shared(ra, rb, 1))
            need(gap >= 0, f"windows {a} {fmt(ra)} and {b} {fmt(rb)} overlap")
            need(gap >= BETWEEN - TOL, f"gap between {a} {fmt(ra)} and {b} {fmt(rb)} is {gap:g}, expected {BETWEEN}")
    # With the gaps added back, tiles cover the area exactly. Less means a hole.
    covered = sum((r[2] + BETWEEN) * (r[3] + BETWEEN) for r in rects.values())
    share = covered / ((inner[2] + BETWEEN) * (inner[3] + BETWEEN))
    need(abs(share - 1) <= 0.02, f"tiles cover {share:.1%} of the area: {[fmt(r) for r in rects.values()]}")


def need_same(got, want, what, tol=TOL):
    need(got.keys() == want.keys(), f"{what}: windows {sorted(got)} instead of {sorted(want)}")
    for wid in want:
        need(far(got[wid], want[wid]) <= tol, f"{what}: window {wid} is at {fmt(got[wid])}, expected {fmt(want[wid])}")


class App:
    """One hmtestwin process."""

    count = 0

    def __init__(self, first=1, slow=0, minimum=""):
        App.count += 1
        self.slow, self.minimum = slow, minimum
        self.log = WORK / f"testwin-{App.count}.log"
        args = [TESTWIN, "1", "--first", str(first)] + (["--slow", str(slow)] if slow else []) + (["--min-size", minimum] if minimum else [])
        self.proc = spawn(args, stdout=open(self.log, "w"), stderr=subprocess.DEVNULL)

    def lines(self):
        return [line.split() for line in self.log.read_text().splitlines()]

    def wids(self):
        out = []
        for line in self.lines():
            if line[0] == "open":
                out.append(int(line[1]))
            elif line[0] == "close":
                out.remove(int(line[1]))
        return out


class Session:
    """A daemon with its own config and socket, plus test windows."""

    def __init__(self, windows, anim=False, live=True, extra="", follow=0, anim_ms=ANIM_MS, on_main=True):
        self.windows, self.anim, self.live = windows, anim, live
        self.extra, self.follow, self.anim_ms = (ON_MAIN if on_main else "") + extra, follow, anim_ms
        self.apps = []

    def __enter__(self):
        try:
            self.start_daemon()
            for _ in range(self.windows):
                self.open()
            return self
        except BaseException:
            self.close()
            raise

    def __exit__(self, *_):
        self.close()

    def start_daemon(self):
        conf = WORK / "test.conf"
        conf.write_text(CONFIG.format(gi=GAPS_IN, go=GAPS_OUT, b=BORDER, anim="true" if self.anim else "false",
                                      live="true" if self.live else "false", ds=self.anim_ms / 100, follow=self.follow) + self.extra)
        self.sock = WORK / "landfall.sock"
        # Its own TMPDIR gives this daemon its own socket.
        self.env = dict(os.environ, TMPDIR=str(WORK), LANDFALL_CONFIG=str(conf), LANDFALL_ONLY="hmtestwin")
        self.err = WORK / "daemon.log"
        self.daemon = spawn([LANDFALL], env=self.env, stdout=open(self.err, "w"), stderr=subprocess.STDOUT)
        end = time.time() + 5
        while time.time() < end and self.daemon.poll() is None:
            try:
                self.ask("version")
                return
            except OSError:
                time.sleep(0.02)
        raise Failed(f"the daemon did not start. exit={self.daemon.poll()} output: {self.err.read_text().strip()[-300:]}")

    def close(self):
        if hasattr(self, "daemon"):
            stop(self.daemon)
        for a in self.apps:
            stop(a.proc)

    def ask(self, request):
        code = self.daemon.poll()
        need(code is None, f"the daemon is gone. exit={code} output: {self.err.read_text().strip()[-300:]}")
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(3)
            s.connect(str(self.sock))
            s.sendall(request.encode() + b"\n")
            out = b""
            while part := s.recv(65536):
                out += part
            return out.decode()

    def json(self, query):
        text = self.ask("-j " + query)
        try:
            return json.loads(text)
        except ValueError:
            raise Failed(f"-j {query} is not JSON: {text[:200]!r}")

    def send(self, *dispatch):
        """Dispatch without waiting for the result to show."""
        text = " ".join(("dispatch",) + dispatch)
        reply = self.ask(text)
        need(reply.strip() == "ok", f"'{text}' replied {reply[:200]!r}")

    def do(self, *dispatch):
        self.send(*dispatch)
        return self.settle()

    def wids(self):
        return [w for a in self.apps for w in a.wids()]

    def raw(self):
        if not self.apps:
            return []
        out = bounds([a.proc.pid for a in self.apps])
        known = set(self.wids())
        # An app also owns hidden helper windows, such as its menu bar.
        return [w for w in out if w["wid"] in known]

    def real(self):
        return {w["wid"]: (w["x"], w["y"], w["w"], w["h"]) for w in self.raw()}

    def settle(self, quiet=0.15, timeout=4.0):
        """Real bounds once nothing has moved for a while."""
        if self.anim:
            quiet += 0.1
        last, since, end = self.real(), time.time(), time.time() + timeout
        while time.time() < end:
            time.sleep(0.01)
            got = self.real()
            if got != last:
                last, since = got, time.time()
            elif time.time() - since >= quiet:
                return got
        raise Failed(f"windows still move after {timeout:g} s: {last}")

    def open(self, slow=0, minimum=""):
        """Opens one window and returns its id once the layout has settled."""
        before = self.wids()
        home = next((a for a in self.apps if a.proc.poll() is None and (a.slow, a.minimum) == (slow, minimum)), None)
        if home:
            home.proc.send_signal(signal.SIGUSR1)
        else:
            self.apps.append(App(first=len(before) + 1, slow=slow, minimum=minimum))
        end = time.time() + 5
        while len(self.wids()) == len(before):
            need(time.time() < end, "hmtestwin did not open a window")
            time.sleep(0.02)
        self.settle()
        return (set(self.wids()) - set(before)).pop()

    def active(self):
        w = self.json("activewindow")
        return int(w["address"], 16) if w.get("address") else 0

    def clients(self):
        return {int(c["address"], 16): c for c in self.json("clients")}

    def key(self):
        """The window that really has the keyboard, according to the test apps."""
        log = [(a, line) for a in self.apps for line in a.lines()]
        state = 0
        for a in self.apps:
            mine = 0
            for line in a.lines():
                if line[0] == "key":
                    mine = int(line[1])
                elif line[0] in ("unkey", "close") and mine == int(line[1]):
                    mine = 0
            state = mine or state
        return state if log else 0

    def focus(self, wid):
        for _ in range(len(self.wids()) + 1):
            if self.active() == wid:
                return
            self.do("cyclenext")
        raise Failed(f"cyclenext never reaches window {wid}")


class Watch:
    """winpos --watch around a block of code. Changes are read after it ends."""

    def __init__(self, session):
        self.s = session

    def __enter__(self):
        self.file = WORK / "watch.txt"
        self.file.unlink(missing_ok=True)
        pids = ",".join(str(a.proc.pid) for a in self.s.apps)
        self.proc = spawn([WINPOS, "--watch", str(self.file), "hmtestwin", "--pid", pids, "--seconds", "60"])
        end = time.time() + 5
        while not (self.file.exists() and self.file.stat().st_size):
            need(time.time() < end, "winpos --watch did not start")
            time.sleep(0.01)
        time.sleep(0.05)
        return self

    def __exit__(self, *_):
        stop(self.proc)
        if KEEP:
            KEEP.mkdir(parents=True, exist_ok=True)
            shutil.copy(self.file, KEEP / f"watch-{time.time_ns()}.txt")
        known, self.changes = set(self.s.wids()), {}
        for line in self.file.read_text().splitlines():
            f = line.split()
            if f[0] == "#":
                self.rate = int(f[2]) / float(f[4])
                self.hole_ms = int(f[6]) / 1e6
            elif int(f[2]) in known:
                self.changes.setdefault(int(f[2]), []).append((int(f[0]), tuple(map(float, f[3:7]))))

    def between(self, wid, start, end):
        return [c for c in self.changes.get(wid, []) if start <= c[0] < end]

    def before(self, wid, t):
        return [r for at, r in self.changes[wid] if at < t][-1]


# macOS keeps this much of a window on screen, so a sliding window waits there.
STRIP = 42


def motion(watch, wid, start, end):
    """How one window moved between two times.

    A window that enters or leaves the view slides along its own row. While only the strip that
    macOS insists on is showing, it cannot move, so that part does not count as a gap.
    """
    steps = watch.between(wid, start, end)
    need(len(steps) >= 2, f"window {wid} changed position {len(steps)} time(s): no animation")
    origin, target = watch.before(wid, start), steps[-1][1]
    times = [t for t, _ in steps]
    first, span = times[0], (times[-1] - times[0]) / 1e6
    off_row = None
    if parked(origin) != parked(target):
        row = origin[1] if parked(target) else target[1]
        off_row = max((abs(r[1] - row) for _, r in steps if not parked(r)), default=0)
        # Now and then macOS lets the strip get a little narrower for a frame and pulls it back.
        steps = [(t, r) for t, r in steps if visible(r)[0] > STRIP and not parked(r)]
        need(len(steps) >= 2, f"window {wid} jumped instead of sliding")
        times = [t for t, _ in steps]
    back, prev = 0.0, origin
    for _, r in steps:
        for a, b, o, t in zip(prev, r, origin, target):
            back = max(back, (a - b) if t >= o else (b - a))
        prev = r
    paced = (times[-1] - times[0]) / 1e6
    # These animations are linear, so the same step should follow every refresh. The first and the
    # last one are cut by the ends, and after a dropped frame comes a double one.
    hops = [far(a[:2], b[:2]) for (_, a), (_, b) in zip(steps[1:-2], steps[2:-1])]
    usual = statistics.median(hops) if hops else 0
    return {
        "uneven": statistics.pstdev(h for h in hops if h < 1.5 * usual) if len(hops) > 4 and usual > 4 else None,
        "off_row": off_row,
        "lag": (first - start) / 1e6,
        "span": span,
        "rate": (len(times) - 1) / paced * 1000 if paced else 0,
        "gap": max(b - a for a, b in zip(times, times[1:])) / 1e6,
        "back": back,
        "steps": len(steps),
    }


def report_motion(label, moves):
    """Prints and checks a set of motions of the same kind."""
    med = lambda k: statistics.median(m[k] for m in moves)
    worst = lambda k: max(m[k] for m in moves)
    slowest = min(m["rate"] for m in moves)
    number(label, f"duration {med('span'):.0f} ms, first move after {med('lag'):.1f} ms (worst {worst('lag'):.1f}), "
                  f"{med('rate'):.0f} positions/s (lowest {slowest:.0f}), largest gap {worst('gap'):.0f} ms, "
                  f"largest step back {worst('back'):g} pt, {len(moves)} motions")
    uneven = [m["uneven"] for m in moves if m["uneven"] is not None]
    if uneven:
        number(f"{label}, steps", f"differ by {statistics.median(uneven):.2f} pt, worst motion {max(uneven):.2f} pt")
    with case(f"{label}: duration near {ANIM_MS} ms") as c:
        c.note = f"{med('span'):.0f} ms"
        need(abs(med("span") - ANIM_MS) <= 100, c.note)
    with case(f"{label}: at least {MIN_RATE * SCREEN['hz']:.0f} positions/s") as c:
        c.note = f"median {med('rate'):.0f}, lowest {slowest:.0f}"
        need(med("rate") >= MIN_RATE * SCREEN["hz"], c.note)
    with case(f"{label}: no gap over {MAX_GAP_FRAMES} frames") as c:
        frames = round(worst("gap") / FRAME_MS)
        c.note = f"largest {worst('gap'):.0f} ms, {frames} frames"
        need(frames <= MAX_GAP_FRAMES, c.note)
    rows = [m["off_row"] for m in moves if m["off_row"] is not None]
    if rows:
        with case(f"{label}: windows enter and leave along their own row") as c:
            c.note = f"up to {max(rows):.0f} pt off, {len(rows)} slides"
            need(max(rows) <= TOL, c.note)
    with case(f"{label}: never jumps back") as c:
        c.note = f"largest step back {worst('back'):g} pt"
        need(worst("back") <= 1.0, c.note)


# ---- scenarios ----


def tiling():
    with Session(0) as s:
        for n in range(1, 5):
            with case(f"tiling: {n} window(s) fill the area with gaps, no overlap") as c:
                s.open()
                rects = s.real()
                need(len(rects) == n, f"{len(rects)} windows on screen, expected {n}")
                need_tiled(rects)
                c.note = " ".join(fmt(r) for r in rects.values())
            with case(f"tiling: {n} window(s) match -j clients within {TOL:g} pt"):
                need_same({w: tuple(c["at"] + c["size"]) for w, c in s.clients().items()}, s.real(), "clients")


def focus():
    with Session(4) as s:
        rects = s.real()
        moved, edges, crossed, bad_edges = {}, 0, 0, []
        # In the dwindle spiral this walk makes at least one real move each way.
        for d in "lllrdrluludrdrr":
            before = s.active()
            allowed = beside(rects, before, d)
            at_edge = not allowed
            if at_edge and display_toward(d):
                # Focus goes on to the next display, which has no window. The way back leads to the
                # window it came from.
                crossed += 1
                try:
                    s.do("movefocus", d)
                    there = s.active(), s.key(), focused_display(s) == frame_of(display_toward(d))[:2]
                    s.do("movefocus", {"l": "r", "r": "l", "u": "d", "d": "u"}[d])
                    if there != (0, 0, True) or s.active() != before or s.key() != before:
                        bad_edges.append(f"{d} from {before}: on the next display (active, keyboard, right display) is {there}, back again active is {s.active()}, keyboard in {s.key()}")
                except Exception as e:
                    bad_edges.append(f"{d} {e}")
                continue
            if at_edge:
                allowed = [before]
            try:
                s.do("movefocus", d)
                after = s.active()
                key = s.key()
                good = after in allowed
                text = f"from {before} {fmt(rects[before])}: active {after}, expected one of {allowed}"
                if good and key != after:
                    good, text = False, f"active is {after} but the keyboard is in {key}"
            except Exception as e:
                good, after, text = False, before, str(e)
            if at_edge:
                edges += 1
                if not good:
                    bad_edges.append(f"{d} {text}")
                continue
            m = moved.setdefault(d, {"moves": 0, "bad": []})
            m["moves"] += after != before
            if not good:
                m["bad"].append(text)
        for d, m in moved.items():
            with case(f"focus: movefocus {d} follows geometry and moves the keyboard") as c:
                need(not m["bad"], "; ".join(m["bad"]))
                need(m["moves"], "focus never moved")
                c.note = f"{m['moves']} moves"
        with case("focus: at the edge focus stays, or goes to the display there and back") as c:
            need(not bad_edges, "; ".join(bad_edges))
            c.note = f"{edges} presses without a display there, {crossed} with one"
        with case("focus: moving focus does not move windows"):
            need_same(s.real(), rects, "bounds")
        with case("focus: cyclenext visits every window"):
            seen = set()
            for _ in rects:
                s.do("cyclenext")
                seen.add(s.active())
            need(seen == set(rects), f"visited {sorted(seen)} of {sorted(rects)}")


def focused_display(s):
    """Origin of the display that landfall works on."""
    return next((m["x"], m["y"]) for m in s.json("monitors") if m["focused"])


def movement():
    with Session(4) as s:
        for d, back in (("r", "l"), ("d", "u")):
            with case(f"movement: swapwindow {d} exchanges real bounds") as c:
                before = s.real()
                me = next(w for w in before if beside(before, w, d))
                s.focus(me)
                after = s.do("swapwindow", d)
                other = [w for w in beside(before, me, d) if far(after[me], before[w]) <= TOL]
                need(other, f"window {me} went {fmt(before[me])} -> {fmt(after[me])}, not to a neighbor's place")
                want = dict(before, **{})
                want[me], want[other[0]] = before[other[0]], before[me]
                need_same(after, want, "after swap")
                need(s.active() == me, f"focus went to {s.active()}, expected {me}")
                c.note = f"{fmt(before[me])} -> {fmt(after[me])}"
        for d in "lr":
            with case(f"movement: movewindow {d} moves the window and stays tiled") as c:
                before = s.real()
                me = next(w for w in before if beside(before, w, d))
                s.focus(me)
                after = s.do("movewindow", d)
                need(far(after[me], before[me]) > TOL, f"window {me} stayed at {fmt(before[me])}")
                need_tiled(after)
                c.note = f"{fmt(before[me])} -> {fmt(after[me])}"
        with case("movement: 20 fast swaps end in a clean layout"):
            for i in range(20):
                s.send("swapwindow", "lrud"[i % 4])
            rects = s.settle()
            need_tiled(rects)
            need_same({w: tuple(c["at"] + c["size"]) for w, c in s.clients().items()}, rects, "clients")


def workspaces():
    with Session(3) as s:
        home = s.real()
        with case("workspace: 2 parks every window in a bottom corner") as c:
            after = s.do("workspace", "2")
            bad = {w: r for w, r in after.items() if not parked(r)}
            need(not bad, "not parked: " + ", ".join(f"{w} {fmt(r)} shows {visible(r)}" for w, r in bad.items()))
            c.note = "visible slivers " + " ".join("%gx%g" % visible(r) for r in after.values())
        with case("workspace: activeworkspace and activewindow follow"):
            need(s.json("activeworkspace")["id"] == 2, f"active workspace is {s.json('activeworkspace')}")
            need(s.active() == 0, f"active window is {s.active()} on an empty workspace")
        with case("workspace: no parked window keeps the keyboard"):
            need(s.key() == 0, f"typing still goes to parked window {s.key()}")
        with case("workspace: 1 restores exact bounds and focus"):
            need_same(s.do("workspace", "1"), home, "restored", tol=0.5)
            need(s.active() == s.key() != 0, f"active {s.active()}, keyboard in {s.key()}")
        with case("workspace: 20 fast switches end where they started"):
            for i in range(20):
                s.send("workspace", "2" if i % 2 == 0 else "1")
            need_same(s.settle(), home, "after switching", tol=0.5)
        with case("workspace: movetoworkspace 2 takes the active window along") as c:
            me = s.active()
            after = s.do("movetoworkspace", "2")
            need(far(after[me], TILED_ALONE) <= TOL, f"window {me} is at {fmt(after[me])}, expected {fmt(TILED_ALONE)}")
            others = [w for w in home if w != me]
            need(all(parked(after[w]) for w in others), "the others are not parked: " + " ".join(fmt(after[w]) for w in others))
            need(s.clients()[me]["workspace"]["id"] == 2, f"clients says {s.clients()[me]['workspace']}")
        with case("workspace: the window left behind is parked and the rest re-tile"):
            after = s.do("workspace", "1")
            need(parked(after[me]), f"window {me} is at {fmt(after[me])}")
            need_tiled({w: r for w, r in after.items() if w != me})
        with case("workspace: movetoworkspacesilent 2 stays on workspace 1"):
            gone = s.active()
            after = s.do("movetoworkspacesilent", "2")
            need(s.json("activeworkspace")["id"] == 1, "the workspace changed")
            need(parked(after[gone]), f"window {gone} is at {fmt(after[gone])}")
            need_tiled({w: r for w, r in after.items() if w not in (me, gone)})
        with case("workspace: 2 shows both moved windows tiled"):
            after = s.do("workspace", "2")
            need_tiled({w: after[w] for w in (me, gone)})


def displays():
    """Several displays without a workspace rule: each one shows a workspace of its own."""
    if len(SCREENS) < 2:
        print("NOTE  displays: only one display is connected, so nothing was tested", flush=True)
        return
    with Session(3, on_main=False) as s:
        home = s.real()
        mons = {(m["x"], m["y"]): m["activeWorkspace"]["id"] for m in s.json("monitors")}
        main = mons[FULL[:2]]
        for other in SCREENS[1:]:
            full, area = frame_of(other), inset(usable_of(other), EDGE)
            name = f"{full[2]:g}x{full[3]:g}"
            there = str(mons[tuple(map(int, full[:2]))])
            with case(f"displays: {name} shows a workspace of its own, and going there moves no window"):
                need(int(there) != main, f"both show workspace {main}")
                need_same(s.do("workspace", there), home, "bounds")
                need(focused_display(s) == full[:2], f"landfall works on the display at {focused_display(s)}")
                need(s.active() == s.key() == 0, f"active is {s.active()}, keyboard in {s.key()}")
            with case(f"displays: a new window on {name} fills it"):
                new = s.open()
                need_tiled({new: s.real()[new]}, inner=area)
                need_same({w: q for w, q in s.real().items() if w != new}, home, "the other display")
                need_rings(s, s.wids())
            with case(f"displays: movetoworkspace takes a window to {name} and both sides tile"):
                s.do("workspace", str(main))
                me = s.active()
                after = s.do("movetoworkspace", there)
                need_tiled({w: after[w] for w in (me, new)}, inner=area)
                need_tiled({w: q for w, q in after.items() if w not in (me, new)})
                need(s.active() == s.key() == me, f"active is {s.active()}, keyboard in {s.key()}, expected {me}")
            with case(f"displays: a hidden workspace of {name} is parked where no display shows it"):
                before = s.real()
                after = s.do("workspace", "9")
                bad = [fmt(after[w]) for w in (me, new) if not parked(after[w], full)]
                need(not bad, f"not parked: {' '.join(bad)}")
                need_same({w: q for w, q in after.items() if w not in (me, new)}, {w: q for w, q in before.items() if w not in (me, new)}, "the main display")
                need_same(s.do("workspace", there), before, "after coming back", tol=0.5)
            with case(f"displays: a hidden workspace of the main display does not show on {name}"):
                before = s.real()
                s.do("workspace", str(main))
                after = s.do("workspace", "8")
                bad = [fmt(q) for w, q in after.items() if w not in (me, new) and not parked(q)]
                need(not bad, f"not parked: {' '.join(bad)}")
                need_same({w: after[w] for w in (me, new)}, {w: before[w] for w in (me, new)}, name)
                need_same(s.do("workspace", str(main)), before, "after coming back", tol=0.5)
            with case(f"displays: windows go back from {name}"):
                for w in (me, new):
                    s.do("focuswindow", f"address:0x{w:x}")
                    s.do("movetoworkspacesilent", str(main))
                need_tiled(s.settle())
                s.do("workspace", str(main))
                s.focus(new)
                s.do("killactive")
                home = s.settle()
                need_tiled(home)
    with case("displays: kill brings back the windows of every display"):
        with Session(2, on_main=False) as s:
            other = SCREENS[1]
            s.do("movetoworkspacesilent", str(next(m["activeWorkspace"]["id"] for m in s.json("monitors") if not m["focused"])))
            before = s.real()
            for ws in ("8", "9"):
                s.do("workspace", ws)
                s.do("movefocus", next(d for d in "lrud" if display_toward(d)))
            s.ask("kill")
            s.daemon.wait(5)
            after = s.settle()
            bad = [fmt(q) for q in after.values() if max(visible(q, frame_of(m))[0] * visible(q, frame_of(m))[1] for m in SCREENS) < 0.95 * q[2] * q[3]]
            need(not bad, f"still off screen: {' '.join(bad)}")
            need(len(after) == len(before) == 2, f"{len(after)} windows are left")


def floating():
    with Session(3) as s:
        home = s.real()
        me = s.active()
        with case("floating: togglefloating re-tiles the rest and floats on top") as c:
            after = s.do("togglefloating")
            need_tiled({w: r for w, r in after.items() if w != me})
            need(s.clients()[me]["floating"], "clients does not say floating")
            order = [w["wid"] for w in s.raw()]
            need(order[0] == me, f"front to back is {order}, expected {me} first")
            c.note = f"floats at {fmt(after[me])}"
        for what, options in (("its own app", {}), ("another app", {"minimum": "120x90"})):
            tiles = [s.open(**options)] if options else [w for w in s.wids() if w != me]
            with case(f"floating: stays above the tiles of {what} when they take the focus"):
                for wid in tiles:
                    s.focus(me)
                    s.focus(wid)
                    time.sleep(0.4)
                    now = s.real()
                    need(shared(now[me], now[wid], 0) > 0 and shared(now[me], now[wid], 1) > 0, "the windows do not overlap, so nothing was tested")
                    order = [w["wid"] for w in s.raw()]
                    need(order.index(me) < order.index(wid), f"front to back is {order}, tile {wid} covers floating {me}")
                    need(s.key() == wid, f"window {s.key()} has the keyboard, expected {wid}")
        s.focus(me)
        stop(s.apps.pop().proc)
        s.settle()
        with case("floating: togglefloating again tiles everything"):
            need_tiled(s.do("togglefloating"))
        with case("fullscreen: 1 fills the usable area with gaps"):
            home = s.real()
            after = s.do("fullscreen", "1")
            need(far(after[me], TILED_ALONE) <= TOL, f"window is at {fmt(after[me])}, expected {fmt(TILED_ALONE)}")
        with case("fullscreen: 1 again restores the layout"):
            need_same(s.do("fullscreen", "1"), home, "restored")
        with case("fullscreen: 0 covers the monitor") as c:
            after = s.do("fullscreen", "0")
            # macOS keeps the title bar below the menu bar, so only the top edge may differ.
            r, bottom = after[me], FULL[1] + FULL[3]
            need(r[1] <= USABLE[1] + TOL and abs(r[1] + r[3] - bottom) <= TOL and abs(r[0] - FULL[0]) <= TOL and abs(r[2] - FULL[2]) <= TOL,
                 f"window is at {fmt(r)}, monitor is {fmt(FULL)}, usable is {fmt(USABLE)}")
            c.note = fmt(r)
        with case("fullscreen: 0 again restores the layout"):
            need_same(s.do("fullscreen", "0"), home, "restored")


def layouts():
    with Session(2) as s:
        a, b = s.real()
        with case("resizeactive: 100 0 moves the split by 100 pt") as c:
            before = s.real()
            me = s.active()
            after = s.do("resizeactive", "100", "0")
            grew = after[me][2] - before[me][2]
            need(abs(abs(grew) - 100) <= 2 * TOL, f"width went {before[me][2]:g} -> {after[me][2]:g}")
            need_tiled(after)
            c.note = f"active window {'right' if before[me][0] > 100 else 'left'} of the split: width {grew:+g}"
        with case("resizeactive: -100 0 undoes it"):
            need_same(s.do("resizeactive", "-100", "0"), before, "restored")
        with case("togglesplit: side by side becomes stacked"):
            need(shared(before[a], before[b], 1) > 0, "the windows did not start side by side")
            after = s.do("togglesplit")
            need(shared(after[a], after[b], 0) > 0, f"still side by side: {fmt(after[a])} {fmt(after[b])}")
            need_tiled(after)
        with case("togglesplit: again restores the layout"):
            need_same(s.do("togglesplit"), before, "restored")
        with case("resizeactive: a tile at the bottom edge follows small steps"):
            s.do("togglesplit")
            home = s.real()
            top, low = sorted(home, key=lambda w: home[w][1])
            s.focus(top)
            for step in (4, 4, 4, 9, -21):
                s.do("resizeactive", "0", str(step))
                need_tiled(s.settle())
            need_same(s.real(), home, "after as many steps back")
            s.do("togglesplit")
        with case("setlayout: master gives one master and a stack") as c:
            s.open()
            after = s.do("setlayout", "master")
            need_tiled(after)
            left = [r for r in after.values() if abs(r[0] - TILED_ALONE[0]) <= TOL]
            need(len(left) == 1 and abs(left[0][3] - TILED_ALONE[3]) <= TOL, f"no full-height master: {[fmt(r) for r in after.values()]}")
            c.note = f"master is {(left[0][2] + BETWEEN) / (TILED_ALONE[2] + BETWEEN):.0%} wide"
        with case("setlayout: layoutmsg swapwithmaster changes the master"):
            before = s.real()
            master = min(before, key=lambda w: before[w][0])
            s.focus(next(w for w in before if w != master))
            me = s.active()
            after = s.do("layoutmsg", "swapwithmaster")
            need(far(after[me], before[master]) <= TOL, f"window {me} is at {fmt(after[me])}, expected {fmt(before[master])}")
        with case("setlayout: dwindle tiles again"):
            need_tiled(s.do("setlayout", "dwindle"))


def closing():
    with Session(4) as s:
        with case("close: killactive closes the active window and the rest re-tile"):
            me = s.active()
            after = s.do("killactive")
            need(me not in s.wids(), f"window {me} is still open")
            need(len(after) == 3, f"{len(after)} windows left, expected 3")
            need_tiled(after)
        with case("close: focus moves to a remaining window"):
            need(s.active() in s.wids() and s.active() == s.key(), f"active {s.active()}, keyboard in {s.key()}, open {s.wids()}")
        with case("close: a window closed by its app re-tiles the rest"):
            s.apps[0].proc.send_signal(signal.SIGUSR2)
            time.sleep(0.2)
            after = s.settle()
            need(len(after) == 2, f"{len(after)} windows left, expected 2")
            need_tiled(after)
        with case("close: an app that dies re-tiles the rest"):
            s.open(slow=1)
            doomed = s.apps.pop()
            doomed.proc.kill()
            doomed.proc.wait()
            time.sleep(0.3)
            need_tiled(s.settle())
            need(set(s.clients()) == set(s.wids()), f"clients lists {sorted(s.clients())}, open are {s.wids()}")


def leaving():
    for how in ("kill", "SIGTERM"):
        with case(f"exit: {how} brings every window back on screen") as c:
            with Session(3) as s:
                s.do("movetoworkspacesilent", "3")
                s.do("workspace", "2")
                need(all(parked(r) for r in s.real().values()), "the windows were not parked first")
                t = time.time()
                if how == "kill":
                    s.ask("kill")
                else:
                    s.daemon.terminate()
                try:
                    code = s.daemon.wait(5)
                except subprocess.TimeoutExpired:
                    raise Failed("the daemon still runs after 5 s")
                took = time.time() - t
                after = s.settle()
                bad = [r for r in after.values() if visible(r)[0] * visible(r)[1] < 0.95 * r[2] * r[3]]
                need(not bad, f"still off screen: {' '.join(fmt(r) + ' shows %gx%g' % visible(r) for r in bad)}")
                need(code == 0, f"exit code {code}: {s.err.read_text().strip()[-300:]}")
                need(not s.sock.exists(), "the socket file is still there")
                c.note = f"exit took {took * 1000:.0f} ms"


def nativefs():
    """A video that goes fullscreen gets a macOS Space of its own, and the desktop is out of sight."""
    def places():
        return {w: c["workspace"]["id"] for w, c in s.clients().items()}

    def full():
        # Below the notch, if there is one. A tile never has the full width, because of its gaps.
        return any(w["onscreen"] and (w["x"], w["w"]) == (FULL[0], FULL[2]) for w in s.raw() if w["wid"] == video)

    def toggle(on):
        player.proc.send_signal(signal.SIGINFO)
        end = time.time() + 5
        while full() != on:
            need(time.time() < end, f"the test window did not {'enter' if on else 'leave'} fullscreen")
            time.sleep(0.05)
        time.sleep(1.5)

    # One layout is enough here. The tests of the core cover the others. Animations are on, because
    # macOS reports its own frame in the middle of ours.
    with Session(2, anim=True, follow=1) as s:
        s.do("setlayout", "scrolling")
        s.do("workspace", "2")
        s.open()
        # An app of its own, whose newest window goes fullscreen. One more tile comes after it.
        video = s.open(slow=1)
        player = s.apps[-1]
        s.open()
        s.focus(video)
        was, rects = places(), s.settle()
        need(sorted(was.values()) == [1, 1, 2, 2, 2], f"the windows start on workspaces {was}")
        with case("native fullscreen: other windows keep their workspace"):
            toggle(True)
            need(places() == was, f"workspaces {places()}, expected {was}")
        with case("native fullscreen: the mouse does not end it"):
            x, y, w, h = FULL
            for part in (0.2, 0.8, 0.5):
                hminput("move", x + w * part, y + h / 2)
            time.sleep(1)
            need(full(), "the desktop came back")
        with case("native fullscreen: every window is back in its place"):
            toggle(False)
            after = s.settle()
            need(places() == was, f"workspaces {places()}, expected {was}")
            need_same(after, rects, "after fullscreen")
        with case("native fullscreen: a tile that changed meanwhile is taken on the way out"):
            toggle(True)
            s.do("setlayout", "dwindle")
            toggle(False)
            after = s.settle()
            need_tiled({w: after[w] for w in after if was[w] == 2})


def latency():
    with Session(2) as s:
        with case(f"latency: version round trip under {MAX_IPC_MS:g} ms (median of 200)") as c:
            trips = []
            for _ in range(200):
                t = time.perf_counter()
                s.ask("version")
                trips.append((time.perf_counter() - t) * 1000)
            number("ipc round trip", f"median {statistics.median(trips):.2f} ms, worst {max(trips):.2f} ms")
            cli = []
            for _ in range(20):
                t = time.perf_counter()
                subprocess.run([LANDFALL, "version"], env=s.env, stdout=subprocess.DEVNULL, check=True)
                cli.append((time.perf_counter() - t) * 1000)
            number("ipc through the command line", f"median {statistics.median(cli):.1f} ms, worst {max(cli):.1f} ms")
            need(statistics.median(trips) <= MAX_IPC_MS, f"median {statistics.median(trips):.2f} ms")
        with case(f"latency: swapwindow shows within {MAX_LATENCY_FRAMES:g} frames (median of 30)") as c:
            sent = []
            with Watch(s) as w:
                me = s.active()
                d = "l" if s.real()[me][0] > FULL[2] / 3 else "r"
                for _ in range(30):
                    sent.append(now_ns())
                    s.send("swapwindow", d)
                    d = "r" if d == "l" else "l"
                    # A random phase against the display refresh.
                    time.sleep(0.15 + random.random() * 0.02)
            first, last, missed = [], [], 0
            for i, t in enumerate(sent):
                end = sent[i + 1] if i + 1 < len(sent) else t + 10**9
                seen = [w.between(wid, t, end) for wid in s.wids()]
                if not all(seen):
                    missed += 1
                    continue
                first.append((min(x[0][0] for x in seen) - t) / 1e6)
                last.append((max(x[-1][0] for x in seen) - t) / 1e6)
            need(first, "no swap changed the real bounds")
            number("dispatch to first real change", f"median {statistics.median(first):.1f} ms, worst {max(first):.1f} ms, {len(first)} runs")
            number("dispatch to both windows in place", f"median {statistics.median(last):.1f} ms, worst {max(last):.1f} ms")
            number("sampler", f"{w.rate:.0f} samples/s, largest hole {w.hole_ms:.1f} ms")
            need(not missed, f"{missed} of 30 swaps did not move both windows")
            need(statistics.median(first) <= MAX_LATENCY_FRAMES * FRAME_MS, f"median {statistics.median(first):.1f} ms, a frame is {FRAME_MS:.1f} ms")
            need(max(first) <= MAX_WORST_LATENCY_MS, f"worst {max(first):.1f} ms")


def run_motion(s, label, steps, subjects):
    """Runs dispatches one by one and reports how the subject windows moved."""
    marks = []
    with Watch(s) as w:
        for d in steps:
            marks.append(now_ns())
            s.send(*d)
            time.sleep(ANIM_MS / 1000 + 0.2)
        marks.append(now_ns())
    moves = {}
    with case(f"{label}: every window animates") as c:
        for i in range(len(steps)):
            for wid in s.wids():
                if w.between(wid, marks[i], marks[i + 1]) or wid in subjects:
                    moves.setdefault(wid, []).append(motion(w, wid, marks[i], marks[i + 1]))
        c.note = f"sampler: {w.rate:.0f} samples/s, largest hole {w.hole_ms:.1f} ms"
    mine = [m for wid in subjects for m in moves.get(wid, [])]
    if mine:
        report_motion(label, mine)
    return moves


def report_stats(s, label):
    """What the daemon measured about itself since the last reset."""
    with case(f"{label}: the daemon reports its own stats"):
        stats = s.json("stats")
        need(stats, "empty stats")
        number(f"daemon stats, {label}", s.ask("stats").strip().replace("\n", "\n          "))


def smoothness():
    with Session(3, anim=True) as s:
        rects = s.real()
        me = min(rects, key=lambda w: rects[w][0])
        s.focus(me)
        # The half-screen window trades places with a quarter: it moves and resizes.
        s.do("swapwindow", "r")
        other = min(s.real(), key=lambda w: s.real()[w][0])
        s.ask("stats reset")
        run_motion(s, "swap", [("swapwindow", "l"), ("swapwindow", "r")] * 2, [me, other])
        run_motion(s, "workspace switch", [("workspace", "2"), ("workspace", "1")] * 2, list(rects))
        report_stats(s, "swap and workspace switch")


def moveonly():
    """live_resize = false: a window takes its new size at once and only its position animates."""
    with Session(3, anim=True, live=False) as s:
        rects = s.real()
        me = min(rects, key=lambda w: rects[w][0])
        s.focus(me)
        s.do("swapwindow", "r")
        run_motion(s, "swap without live resize", [("swapwindow", "l"), ("swapwindow", "r")] * 2, [me])
        with case("swap without live resize: ends in a clean layout"):
            need_tiled(s.settle())
    with Session(0, anim=True, live=False) as s:
        slow = s.open(slow=SLOW_MS)
        fast = [s.open(), s.open()]
        rects = s.real()
        me = next(w for w in beside(rects, slow, "r") if w in fast)
        s.focus(me)
        moves = run_motion(s, "swap beside a slow app without live resize", [("swapwindow", "l"), ("swapwindow", "r")] * 2, [me])
        report_slow(moves.get(slow), "the slow app itself without live resize")


def report_slow(m, label):
    if m:
        number(f"{label} ({SLOW_MS} ms per resize)", f"{statistics.median(x['rate'] for x in m):.0f} positions/s, "
               f"largest gap {max(x['gap'] for x in m):.0f} ms, duration {statistics.median(x['span'] for x in m):.0f} ms")


def slowapp():
    with Session(0, anim=True) as s:
        slow = s.open(slow=SLOW_MS)
        fast = [s.open(), s.open()]
        rects = s.real()
        me = next(w for w in beside(rects, slow, "r") if w in fast)
        s.focus(me)
        s.ask("stats reset")
        moves = run_motion(s, "swap beside a slow app", [("swapwindow", "l"), ("swapwindow", "r")] * 3, [me])
        report_slow(moves.get(slow), "the slow app itself")
        with case("slow app: every window ends in place"):
            rects = s.settle()
            need_tiled(rects)
            need_same({w: tuple(c["at"] + c["size"]) for w, c in s.clients().items()}, rects, "clients")
        run_motion(s, "workspace switch beside a slow app", [("workspace", "2"), ("workspace", "1")] * 2, fast)
        report_stats(s, "beside a slow app")


def requests():
    """keyword, getoption, binds and --batch."""
    with Session(3) as s:
        home = s.real()
        with case("keyword: general:gaps_in 20 changes real gaps"):
            need(s.ask("keyword general:gaps_in 20").strip() == "ok", "keyword was refused")
            need_tiled(s.settle(), between=2 * (20 + BORDER))
        with case("getoption: general:gaps_in reads 20 back"):
            got = s.json("getoption general:gaps_in")
            need(20 in (got.get("int"), got.get("float")), f"replied {got}")
        with case("keyword: an unknown option is refused"):
            reply = s.ask("keyword general:no_such_option 1").strip()
            need(reply != "ok", "replied ok")
        with case("binds: lists a bind added with keyword"):
            # F19 is on no Mac keyboard in use here, so the bind cannot fire by accident.
            s.ask("keyword bind CTRL ALT SHIFT, f19, workspace, 9")
            binds = s.json("binds")
            need([b for b in binds if b["key"].lower() == "f19" and b["dispatcher"] == "workspace" and b["arg"] == "9"], f"binds are {binds}")
        with case("--batch: runs every command in order"):
            s.ask(f'--batch "keyword general:gaps_in {GAPS_IN} ; dispatch workspace 2 ; dispatch workspace 1"')
            need_same(s.settle(), home, "after the batch")
            need(s.json("activeworkspace")["id"] == 1, "not on workspace 1")


def extras():
    """Special workspace, pseudotile and the border rings."""
    with Session(3) as s:
        home = s.real()
        me = s.active()
        with case("special: movetoworkspace special hides the window"):
            s.send("movetoworkspace", "special")
            s.settle()
            if s.json("activewindow").get("address") and not parked(s.real()[me]):
                s.do("togglespecialworkspace")
            after = s.real()
            need(parked(after[me]), f"window {me} is at {fmt(after[me])}")
            need_tiled({w: r for w, r in after.items() if w != me})
        with case("special: togglespecialworkspace shows it on top of the others"):
            s.send("togglespecialworkspace")
            after = s.settle()
            need(not parked(after[me]), "still hidden")
            need(not any(parked(r) for w, r in after.items() if w != me), "the normal windows went away")
            order = [w["wid"] for w in s.raw()]
            need(order[0] == me and s.active() == me, f"front to back is {order}, active {s.active()}, expected {me}")
        with case("special: toggling again hides it"):
            s.send("togglespecialworkspace")
            need(parked(s.settle()[me]), "still visible")
    with Session(2) as s:
        with case("pseudo: the window keeps its own size, centered in its tile"):
            home, me = s.real(), s.active()
            after = s.do("pseudo")
            r, tile = after[me], home[me]
            need(r[2] < tile[2] - TOL or r[3] < tile[3] - TOL, f"still fills its tile: {fmt(r)}")
            off = [abs(r[i] + r[i + 2] / 2 - tile[i] - tile[i + 2] / 2) for i in (0, 1)]
            need(max(off) <= TOL, f"{fmt(r)} is not centered in {fmt(tile)}")
        with case("pseudo: again fills the tile"):
            need_same(s.do("pseudo"), home, "restored")
    with Session(3) as s:
        with case("focuswindow: title: focuses that window"):
            names = {int(line[1]): line[2] for a in s.apps for line in a.lines() if line[0] == "open"}
            want = next(w for w in names if w != s.active())
            s.do("focuswindow", f"title:^({names[want]})$")
            need(s.active() == want == s.key(), f"active {s.active()}, keyboard in {s.key()}, expected {want}")
        with case("focuswindow: class: finds the app"):
            s.do("focuswindow", "class:^(dev.landfall.testwin)$")
            need(s.active() in s.wids(), f"active is {s.active()}")
        with case("focuscurrentorlast: goes back and forth"):
            one = s.active()
            s.do("cyclenext")
            two = s.active()
            s.do("focuscurrentorlast")
            need(s.active() == one == s.key(), f"active {s.active()}, keyboard in {s.key()}, expected {one}")
            s.do("focuscurrentorlast")
            need(s.active() == two, f"active {s.active()}, expected {two}")


def rings_of(s):
    """Stacking places of the ring panels on screen, front to back.

    Each panel covers the whole display and draws its ring inside, and it is left out of screen
    captures. So its place in the stack can be checked from here, the ring's position cannot.
    """
    return sorted(w["z"] for w in bounds([s.daemon.pid]) if w["onscreen"] and w["w"] > 1)


def need_rings(s, wids):
    """One ring panel for each of these windows, directly in front of it, and no other."""
    time.sleep(0.1)
    rings, stack = rings_of(s), {w["wid"]: w["z"] for w in s.raw()}
    need(len(rings) == len(wids), f"{len(rings)} rings for {len(wids)} visible windows")
    for wid in wids:
        need(stack[wid] - 1 in rings, f"no ring directly in front of window {wid}: it is at {stack[wid]}, the rings are at {rings}")


def borders():
    with Session(3) as s:
        everyone = s.wids()
        with case("border: one ring per window, directly in front of it"):
            need_rings(s, everyone)
        with case("border: rings follow a swap"):
            s.do("swapwindow", "l")
            need_rings(s, everyone)
        with case("border: parked windows have no ring"):
            s.do("workspace", "2")
            need_rings(s, [])
        with case("border: rings return with the workspace"):
            s.do("workspace", "1")
            need_rings(s, everyone)
        with case("border: a closed window takes its ring along"):
            s.do("killactive")
            need_rings(s, s.wids())
        with case("border: nothing is drawn above a fullscreen 0 window"):
            me = s.active()
            s.do("fullscreen", "0")
            time.sleep(0.1)
            z = next(w["z"] for w in s.raw() if w["wid"] == me)
            above = [at for at in rings_of(s) if at < z]
            need(not above, f"{len(above)} ring(s) in front of the window")
            s.do("fullscreen", "0")
        with case("border: kill removes every ring"):
            s.ask("kill")
            s.daemon.wait(5)
            left = [w for w in bounds([s.daemon.pid]) if w["onscreen"]]
            need(not left, f"{len(left)} overlay windows are left")

def hminput(*args):
    """Runs hminput and returns the times it printed."""
    p = subprocess.run([INPUT, *(f"{v:.0f}" if isinstance(v, float) else str(v) for v in args)], capture_output=True, text=True, timeout=10)
    need(p.returncode == 0, f"hminput {args[0]} exit {p.returncode}: {p.stderr.strip()}")
    return {k: float(v) for k, v in (line.split() for line in p.stdout.splitlines())}


def owner(s, wid):
    return next(w["pid"] for w in s.raw() if w["wid"] == wid)


def drag(s, wid, start, end, during, *options):
    """Drags with the real mouse. Returns the steps and the place just before the button went up."""
    global own_clicks
    with Watch(s) as w:
        marks = hminput("drag", owner(s, wid), *map(float, (*start, *end)), *options)
        own_clicks += "--right" not in options
        time.sleep(0.4)
    steps = w.between(wid, marks["down"], marks["up"])
    need(steps or not during, f"the window did not {during} with the mouse")
    return steps, w.before(wid, marks["held"] + 100_000_000)


def stubborn():
    """A tiled window that refuses to shrink to its tile."""
    for anim in (False, True):
        mode = "with animations" if anim else "without animations"
        with Session(0, anim=anim) as s:
            first, second = s.open(), s.open()
            s.focus(second)
            third = s.open()
            home = s.real()
            # The same layout again, now with a third window that is too big for its tile.
            s.apps[0].proc.send_signal(signal.SIGUSR2)
            time.sleep(0.2)
            s.settle()
            need(third not in s.wids(), "the ordinary window did not close")
            s.focus(second)
            with Watch(s) as w:
                big = s.open(minimum="1100x700")
                time.sleep(0.5)
                quiet = now_ns()
                before = s.json("stats")
                time.sleep(1.0)
                after = s.json("stats")
                over = now_ns()
            now = s.real()
            with case(f"minimum size: neighbors keep their tiles {mode}") as c:
                need_same({k: now[k] for k in (first, second)}, {k: home[k] for k in (first, second)}, "neighbors")
                c.note = f"the big window is at {fmt(now[big])}"
            with case(f"minimum size: nothing moves once settled {mode}") as c:
                moves = sum(len(w.between(k, quiet, over)) for k in (first, second, big))
                events = event_count(after) - event_count(before)
                c.note = f"{moves} moves, {events} daemon events in 1 s"
                # The two stats requests are events too.
                need(moves == 0 and events <= 3, c.note)
            with case(f"minimum size: swapping it keeps the split ratios {mode}"):
                s.focus(big)
                s.do("swapwindow", "u")
                s.do("swapwindow", "d")
                back = s.settle()
                need_same({k: back[k] for k in (first, second)}, {k: home[k] for k in (first, second)}, "neighbors")


def event_count(stats):
    for key in ("events", "steps"):
        if key in stats:
            return stats[key]["count"] if isinstance(stats[key], dict) else stats[key]
    raise Failed(f"no event count in stats: {str(stats)[:200]}")


def second():
    with Session(1) as s:
        with case("second landfall: exits with 1 and leaves the first one working") as c:
            p = subprocess.run([LANDFALL], env=s.env, capture_output=True, text=True, timeout=5)
            need(p.returncode == 1, f"exit code {p.returncode}: {p.stderr.strip()[-200:]}")
            need(s.sock.exists(), "the socket is gone")
            need_tiled(s.do("workspace", "1"))
            s.open()
            need_tiled(s.real())
            c.note = p.stderr.strip()


def nativedrag():
    """Drags made by the user with the normal title bar and window edge."""
    with Session(2) as s:
        rects = s.real()
        left, right = sorted(rects, key=lambda w: rects[w][0])
        s.focus(left)
        a, b = rects[left], rects[right]
        # The title bar, clear of its buttons, onto the middle of the other tile.
        start = (a[0] + a[2] / 2, a[1] + 14)
        dx, dy = b[0] - a[0], 200
        with case("drag: the window follows the title bar and is not pulled back") as c:
            steps, held = drag(s, left, start, (start[0] + dx, start[1] + dy), "move")
            xs = [r[0] for _, r in steps]
            back = max([p - q for p, q in zip(xs, xs[1:])] + [0])
            need(back <= TOL, f"it jumped back {back:g} pt while the button was down")
            want = (a[0] + dx, a[1] + dy, a[2], a[3])
            # macOS itself is off by up to 16 pt here. Being pulled back would be hundreds.
            need(far(held, want) <= 30, f"with the button down it is at {fmt(held)}, the cursor put it at {fmt(want)}")
            c.note = f"{len(steps)} positions"
        with case("drag: dropping a window on another tile swaps them"):
            after = s.settle()
            need_same(after, {left: b, right: a}, "after the drop")
            need_same({w: tuple(c["at"] + c["size"]) for w, c in s.clients().items()}, after, "clients")
    with Session(2) as s:
        rects = s.real()
        left, right = sorted(rects, key=lambda w: rects[w][0])
        s.focus(left)
        a = rects[left]
        start = (a[0] + a[2] - 1, a[1] + a[3] / 2)
        with case("drag: a window edge follows the mouse") as c:
            steps, held = drag(s, left, start, (start[0] - 150, start[1]), "resize")
            need(abs(held[2] - (a[2] - 150)) <= 12, f"with the button down the width is {held[2]:g}, expected {a[2] - 150:g}")
            c.note = f"{len(steps)} sizes"
        with case("drag: after an edge drag the neighbor fills the space"):
            after = s.settle()
            need(abs(after[left][2] - (a[2] - 150)) <= 12, f"width is {after[left][2]:g}, expected {a[2] - 150:g}")
            need_tiled(after)
        with case("drag: a left edge moves alone and the neighbor on the left follows"):
            before = s.settle()
            r = before[right]
            s.focus(right)
            drag(s, right, (r[0] + 1, r[1] + r[3] / 2), (r[0] + 121, r[1] + r[3] / 2), "resize")
            after = s.settle()
            q = after[right]
            need(abs(q[0] - r[0] - 120) <= 12, f"the left edge went {r[0]:g} -> {q[0]:g}, expected {r[0] + 120:g}")
            need(abs(q[0] + q[2] - r[0] - r[2]) <= TOL, f"the right edge went {r[0] + r[2]:g} -> {q[0] + q[2]:g}")
            need_tiled(after)
    for anim in (False, True):
        mode = f"animations {'on' if anim else 'off'}"
        with Session(3, anim=anim) as s:
            home = s.real()
            left = min(home, key=lambda w: home[w][0])
            s.focus(left)
            with case(f"zoom: a title bar double-click leaves the layout unchanged, {mode}") as c:
                moves = zoom(s, left, home[left])
                need_same(s.settle(), home, f"after the zoom ({moves} moves seen)")
                # Without a zoom the check proves nothing.
                need(moves, "macOS did not zoom the window, so nothing was tested")
                c.note = f"{moves} moves, then back in place"
    for apart in (4, 1.5):
        with Session(3, anim=True) as s:
            with case(f"zoom: two double-clicks {apart:g} s apart leave the layout unchanged"):
                home = s.real()
                left = min(home, key=lambda w: home[w][0])
                s.focus(left)
                began = time.time()
                zoom(s, left, home[left], wait=0)
                time.sleep(max(0, began + apart - time.time()))
                need_same(s.real(), home, "before the second zoom")
                moves = zoom(s, left, home[left])
                need(moves, "macOS did not zoom the window, so nothing was tested")
                need_same(s.settle(), home, "after the second zoom")


def zoom(s, wid, r, wait=1.2):
    """Double-clicks the title bar and returns how often the window changed after it."""
    global own_clicks
    with Watch(s) as w:
        start = now_ns()
        hminput("double", owner(s, wid), r[0] + r[2] / 2, r[1] + 14.0)
        own_clicks += 2
        time.sleep(wait)
    return len(w.between(wid, start, now_ns()))


RARE = "CTRL ALT SHIFT SUPER"
RARE_BITS = 15
LESS, LESS_BITS = "CTRL ALT SUPER", 14
F13, F16, F17, F18, F19, F20 = 105, 106, 64, 79, 80, 90


def press(s, code, repeat=0, mods=RARE_BITS):
    """Presses a key while a test window has the keyboard. Returns when it entered the system."""
    need(s.key(), "no test window has the keyboard, so no key was sent")
    return hminput("key", owner(s, s.key()), code, "--mods", mods, "--repeat", repeat)["down"]


def typed(s, code):
    return sum(line[:2] == ["keydown", str(code)] for a in s.apps for line in a.lines())


def hotkeys():
    """Binds through the real keyboard path."""
    binds = f"bind = {RARE}, f19, swapwindow, l\nbind = {RARE}, f18, swapwindow, r\nbinde = {RARE}, f17, resizeactive, 10 0\nbind = {RARE}, f16, workspace, 1\nbind = {RARE}, f20, togglefloating\nbind = {RARE}, f20, moveactive, 60 40\n"
    for anim in (False, True):
        mode = "animations on" if anim else "animations off"
        with Session(2, anim=anim, extra=binds, anim_ms=100) as s:
            home = s.real()
            me = s.active()
            left = home[me][0] < FULL[2] / 3
            if not anim:
                with case("hotkey: a bound key runs its dispatcher and is swallowed"):
                    press(s, F18 if left else F19)
                    after = s.settle()
                    press(s, F19 if left else F18)
                    need(far(after[me], home[me]) > TOL, "the windows did not swap")
                    need_same(s.settle(), home, "after swapping back")
                    need(typed(s, F18) + typed(s, F19) == 0, "the focused window received the key too")
                with case("hotkey: an unbound key reaches the window"):
                    press(s, F13)
                    press(s, F19, mods=0)
                    time.sleep(0.1)
                    need(typed(s, F13) == 1, f"F13 with all modifiers arrived {typed(s, F13)} times")
                    need(typed(s, F19) == 1, f"F19 without modifiers arrived {typed(s, F19)} times")
                with case("hotkey: binde repeats while the key is held") as c:
                    before = s.real()[me][2]
                    press(s, F17, repeat=9)
                    grew = abs(s.settle()[me][2] - before)
                    c.note = f"1 press and 9 repeats changed the width by {grew:g} pt"
                    need(abs(grew - 100) <= TOL, c.note)
                with case("hotkey: bind does not repeat while the key is held"):
                    before = s.real()
                    press(s, F18 if left else F19, repeat=9)
                    once = s.settle()
                    need(far(once[me], before[me]) > TOL, "the windows did not swap")
                    press(s, F19 if left else F18)
                    need_same(s.settle(), before, "after swapping back")
                with case("hotkey: every bind of a key runs, in order") as c:
                    s.do("togglefloating")
                    plain = s.real()[me]
                    s.do("togglefloating")
                    before = s.real()
                    press(s, F20)
                    after = s.settle()[me]
                    c.note = f"floats at {fmt(after)}, without the second bind at {fmt(plain)}"
                    need(far(after, (plain[0] + 60, plain[1] + 40, plain[2], plain[3])) <= TOL, c.note)
                    need_same(s.do("togglefloating"), before, "tiled again")
            if not anim:
                with case("hotkey: how long macOS itself takes to deliver a key"):
                    lags = []
                    for _ in range(20):
                        t = press(s, F13)
                        time.sleep(0.05 + random.random() * 0.02)
                        got = [line for a in s.apps for line in a.lines() if line[:2] == ["keydown", str(F13)]]
                        lags.append((int(got[-1][3]) - t) / 1e6)
                    number("key press to an app receiving it", f"median {statistics.median(lags):.1f} ms, worst {max(lags):.1f} ms (an unbound key)")
            right = s.real()[me][0] > FULL[2] / 3
            key_latency(s, mode, [F19 if right == (i % 2 == 0) else F18 for i in range(30)], 0.2 if anim else 0.08)


def key_latency(s, label, codes, pause):
    """Presses the keys and checks how soon a window really moves after each one."""
    with case(f"hotkey: key press shows within {MAX_LATENCY_FRAMES:g} frames, {label} (median of {len(codes)})"):
        pressed = []
        with Watch(s) as w:
            for code in codes:
                pressed.append(press(s, code))
                time.sleep(pause + random.random() * 0.02)
        lags = []
        for t, end in zip(pressed, pressed[1:] + [pressed[-1] + 10**9]):
            seen = [w.between(wid, t, end) for wid in s.wids()]
            if any(seen):
                lags.append((min(x[0][0] for x in seen if x) - t) / 1e6)
        need(lags, "no key press moved a window")
        number(f"key press to first real change, {label}", f"median {statistics.median(lags):.1f} ms, worst {max(lags):.1f} ms, {len(lags)} runs")
        need(len(lags) == len(codes), f"{len(codes) - len(lags)} of {len(codes)} presses changed nothing")
        need(statistics.median(lags) <= MAX_LATENCY_FRAMES * FRAME_MS, f"median {statistics.median(lags):.1f} ms")


def mousebinds():
    """bindm gestures and focus that follows the mouse."""
    held = ("--mods", RARE_BITS)
    binds = f"bindm = {RARE}, mouse:272, movewindow\nbindm = {RARE}, mouse:273, resizewindow\n"
    middle = lambda r: (r[0] + r[2] / 2, r[1] + r[3] / 2)
    # Focusing a window makes the shim send it a press a million points outside of it.
    clicked_through = lambda s: sum(line[0] == "mousedown" and float(line[2]) > -1e5 for a in s.apps for line in a.lines())
    with Session(2, extra=binds) as s:
        home = s.real()
        left, right = sorted(home, key=lambda w: home[w][0])
        s.focus(left)
        with case("bindm: modifier + left drag swaps a tiled window on release"):
            drag(s, left, middle(home[left]), middle(home[right]), None, *held)
            need_same(s.settle(), {left: home[right], right: home[left]}, "after the drop")
            need(clicked_through(s) == 0, "the window received the click too")
        with case("bindm: modifier + right drag resizes the tile") as c:
            before = s.real()
            r = before[left]
            # Right half of the screen, left part of the window: this drags the split between the tiles.
            start = (r[0] + r[2] / 4, r[1] + r[3] / 2)
            steps, _ = drag(s, left, start, (start[0] - 120, start[1]), "resize", "--right", 1, *held)
            after = s.settle()
            c.note = f"width {r[2]:g} -> {after[left][2]:g}, {len(steps)} steps"
            need(abs(after[left][2] - r[2] - 120) <= 12, c.note)
            need_tiled(after)
        with case("bindm: modifier + left drag moves a floating window live") as c:
            s.do("togglefloating")
            me = s.active()
            r = s.real()[me]
            start = middle(r)
            steps, at = drag(s, me, start, (start[0] - 200, start[1] + 100), "move", *held)
            c.note = f"{len(steps)} positions"
            need(len(steps) >= 10, f"only {len(steps)} positions during the drag")
            need(far(at, (r[0] - 200, r[1] + 100, r[2], r[3])) <= 12, f"with the button down it is at {fmt(at)}, it started at {fmt(r)}")
            need(far(s.settle()[me], at) <= TOL, f"after release it is at {fmt(s.real()[me])}, not {fmt(at)}")
        with case("bindm: letting go of the modifier halfway leaves nothing stuck"):
            r = s.real()[me]
            start = middle(r)
            drag(s, me, start, (start[0] + 160, start[1]), "move", "--drop-mods", 1, *held)
            rest = s.settle()[me]
            hminput("move", rest[0] + rest[2] / 2 + 80.0, rest[1] + rest[3] / 2)
            need(far(s.settle()[me], rest) <= TOL, "the window still follows the cursor after the drag")
            seen = clicked_through(s)
            title = (rest[0] + rest[2] / 2, rest[1] + 14)
            _, at = drag(s, me, title, (title[0] - 100, title[1]), "move")
            need(abs(at[0] - rest[0] + 100) <= 30, f"a plain title bar drag moved it by {at[0] - rest[0]:g}, expected -100")
            need(clicked_through(s) == seen + 1, "a plain click no longer reaches the window")
    # Two combinations on the left button and none on the right one.
    with Session(2, extra=f"bindm = {RARE}, mouse:272, movewindow\nbindm = {LESS}, mouse:272, resizewindow\n") as s:
        home = s.real()
        left, right = sorted(home, key=lambda w: home[w][0])
        s.focus(left)
        with case("bindm: each bind keeps its own modifiers") as c:
            r = home[left]
            start = (r[0] + r[2] / 4, r[1] + r[3] / 2)
            drag(s, left, start, (start[0] - 120, start[1]), "resize", "--mods", LESS_BITS)
            after = s.settle()
            c.note = f"width {r[2]:g} -> {after[left][2]:g}"
            need(abs(after[left][2] - r[2] - 120) <= 12, c.note)
            drag(s, left, middle(after[left]), middle(after[right]), None, *held)
            need_same(s.settle(), {left: after[right], right: after[left]}, "after the drop")
            need(clicked_through(s) == 0, "the window received a click too")
        with case("bindm: a button without a bind still reaches the window"):
            at = middle(s.real()[left])
            drag(s, left, at, (at[0] + 1, at[1]), None, "--right", 1, *held)
            need(clicked_through(s) == 1, f"{clicked_through(s)} right clicks arrived, expected 1")
    with Session(2, follow=1) as s:
        home = s.real()
        left, right = sorted(home, key=lambda w: home[w][0])
        back = subprocess.check_output([INPUT, "cursor"], text=True).split()
        try:
            with case("follow_mouse: the window under the cursor gets the keyboard"):
                for wid in (right, left, right):
                    hminput("move", *map(float, middle(home[wid])))
                    s.settle()
                    need(s.active() == wid == s.key(), f"active {s.active()}, keyboard in {s.key()}, the cursor is over {wid}")
            with case("follow_mouse: movefocus takes the cursor along, and it still moves"):
                s.do("movefocus", "l")
                need(s.active() == left == s.key(), f"active {s.active()}, keyboard in {s.key()}, expected {left}")
                x, y = map(float, subprocess.check_output([INPUT, "cursor"], text=True).split())
                r = home[left]
                need(r[0] <= x <= r[0] + r[2] and r[1] <= y <= r[1] + r[3], f"the cursor is at {x:g},{y:g}, outside {fmt(r)}")
                hminput("move", *map(float, middle(home[right])))
                x2 = float(subprocess.check_output([INPUT, "cursor"], text=True).split()[0])
                need(abs(x2 - middle(home[right])[0]) <= TOL, f"the cursor is stuck at {x2:g}")
                s.settle()
                need(s.active() == right, "moving the cursor right after the warp did not change focus")
        finally:
            hminput("move", *map(float, back))


def races():
    """Things that happen at the same time, or in an unusual order."""
    with Session(3, anim=True) as s:
        s.do("togglefloating")
        s.do("moveactive", "-60", "-40")
        home = s.real()
        for wait in (0, 0.05, 0.2):
            with case(f"race: workspace 2 and back after {wait * 1000:.0f} ms leaves every window in place"):
                s.send("workspace", "2")
                time.sleep(wait)
                s.send("workspace", "1")
                need_same(s.settle(), home, "after coming back")
    with Session(4, anim=True, live=False, anim_ms=180) as s:
        with case("race: focus orders faster than macOS reports them all arrive") as c:
            for i in range(150):
                want = random.choice([w for w in s.wids() if w != s.key()])
                s.send("focuswindow", f"address:0x{want:x}")
                end = time.time() + 1
                while s.key() != want:
                    need(time.time() < end, f"order {i + 1}: window {s.key()} has the keyboard, landfall says {s.active()}, expected {want}")
                    time.sleep(0.002)
            c.note = f"{i + 1} orders"
    with Session(2) as s:
        with case("race: a window dragged by its title during a workspace switch ends parked, without a ring"):
            global own_clicks
            wid = s.active()
            r = s.real()[wid]
            p = spawn([INPUT, "drag", str(owner(s, wid)), *(f"{v:.0f}" for v in (r[0] + r[2] / 2, r[1] + 14, r[0] + r[2] / 2 - 200, r[1] + 114)), "--hold", "600"],
                      stdout=subprocess.PIPE, text=True)
            own_clicks += 1
            while (line := p.stdout.readline()) and not line.startswith("held"):
                pass
            s.send("workspace", "2")
            need(p.wait(5) == 0, "hminput refused")
            after = s.settle()
            need(all(parked(q) for q in after.values()), f"not parked: {[fmt(q) for q in after.values()]}")
            need_rings(s, [])
    with Session(1, extra="windowrule = float, title:^(hm-test-2)$\n") as s:
        with case("race: tiling a new floating window ends fullscreen"):
            s.do("fullscreen", "0")
            new = s.open()
            need(s.clients()[new]["floating"], "the rule did not float the window")
            s.focus(new)
            after = s.do("togglefloating")
            need_tiled(after)
            need(not any(c["fullscreen"] for c in s.clients().values()), "a window still says fullscreen")
    with Session(2, extra="windowrule = workspace 4 silent, title:^(hm-test-3)$\n") as s:
        with case("rule: workspace 4 silent keeps the view and the keyboard"):
            before, home = s.active(), s.real()
            # A second process, so this is a real app launch that asks for the keyboard.
            new = s.open(slow=1)
            time.sleep(0.5)
            after = s.settle()
            need(s.clients()[new]["workspace"]["id"] == 4, f"it is on workspace {s.clients()[new]['workspace']['id']}")
            need(s.json("activeworkspace")["id"] == 1, "the workspace changed")
            need(parked(after[new]), f"it shows at {fmt(after[new])}")
            need_same({w: after[w] for w in home}, home, "the other windows")
            need(s.active() == before == s.key(), f"active {s.active()}, keyboard in {s.key()}, expected {before}")
    with Session(2) as s:
        s.open(slow=1)
        app, mine = s.apps[-1], s.apps[0].wids()
        shown = lambda: {w["wid"] for w in s.raw() if w["onscreen"]}
        with case("hidden: the windows of a hidden app give up their tiles"):
            app.proc.send_signal(signal.SIGHUP)
            time.sleep(0.5)
            rects = s.settle()
            need(shown() == set(mine), f"on screen are {shown()}, expected {mine}")
            need_tiled({w: rects[w] for w in mine})
        with case("hidden: a window opened by a hidden app takes no tile"):
            for _ in range(4):
                app.proc.send_signal(signal.SIGUSR1)
                time.sleep(0.8)
                rects = s.settle()
                if app.wids()[-1] not in shown():
                    break
                # Now and then macOS leaves the new window up although its app is hidden. Try again.
                app.proc.send_signal(signal.SIGUSR2)
                time.sleep(0.2)
            need(len(app.wids()) == 2, "the hidden app did not open a window")
            need(shown() == set(mine), f"on screen are {shown()}, expected {mine}")
            need_tiled({w: rects[w] for w in mine})
        with case("hidden: showing the app again tiles all its windows"):
            app.proc.send_signal(signal.SIGHUP)
            time.sleep(0.5)
            after = s.settle()
            need(shown() == set(after) and len(after) == 4, f"on screen are {shown()} of {sorted(after)}")
            need_tiled(after)
    with Session(1) as s:
        with case("many: 21 windows on one workspace all have a size") as c:
            for _ in range(20):
                s.apps[0].proc.send_signal(signal.SIGUSR1)
                time.sleep(0.08)
            s.settle()
            sizes = [c["size"] for c in s.clients().values()]
            need(len(sizes) == 21, f"{len(sizes)} windows")
            c.note = f"smallest tile {min(sizes, key=lambda v: v[0] * v[1])}"
            need(all(w > 0 and h > 0 for w, h in sizes), c.note)
    with Session(2, follow=1, extra=f"bind = {RARE}, f19, movefocus, l\n") as s:
        home = s.real()
        left, right = sorted(home, key=lambda w: home[w][0])
        back = subprocess.check_output([INPUT, "cursor"], text=True).split()
        try:
            with case("follow_mouse: movefocus by key right after a mouse move does not bounce back"):
                for _ in range(5):
                    hminput("move", home[right][0] + 300, home[right][1] + 400)
                    press(s, F19)
                    for _ in range(4):
                        time.sleep(0.12)
                        need(s.active() == left == s.key(), f"active {s.active()}, keyboard in {s.key()}, expected {left}")
        finally:
            hminput("move", *map(float, back))


TAPE = "general {{\n    layout = scrolling\n}}\nscrolling {{\n    column_width = {width}\n}}\n"


def column_width(share):
    """Width of a window in a column of that share. The gaps come off both sides."""
    return share * USABLE[2] - BETWEEN


# A column at the screen edge has gaps_out on one side, one in the middle has gaps_in on both.
WIDTH_TOL = 12


def need_tape(rects, columns):
    """Checks columns, given left to right as lists of windows top to bottom.

    Columns in view stand side by side with the gaps between them, at full height. The others are
    parked in the bottom corner on their side. Returns the indexes of the columns in view.
    """
    need(set(rects) == {w for c in columns for w in c}, f"windows are {sorted(rects)}, expected {columns}")
    view = [i for i, c in enumerate(columns) if not all(parked(rects[w]) for w in c)]
    need(view, "every column is parked")
    need(view == list(range(view[0], view[-1] + 1)), f"columns {view} are in view, with a hole between them")
    top, height = TILED_ALONE[1], TILED_ALONE[3]
    for i in view:
        stack = [rects[w] for w in columns[i]]
        need(all(abs(r[0] - stack[0][0]) <= TOL and abs(r[2] - stack[0][2]) <= TOL for r in stack), f"column {i + 1} is not straight: {[fmt(r) for r in stack]}")
        need(abs(stack[0][1] - top) <= TOL and abs(stack[-1][1] + stack[-1][3] - top - height) <= TOL, f"column {i + 1} does not fill the height: {[fmt(r) for r in stack]}")
        for a, b in zip(stack, stack[1:]):
            need(abs(b[1] - a[1] - a[3] - BETWEEN) <= TOL, f"gap inside column {i + 1} is {b[1] - a[1] - a[3]:g}, expected {BETWEEN}")
        need(visible(stack[0])[0] > 0, f"column {i + 1} is outside the screen but not parked: {fmt(stack[0])}")
    for i, j in zip(view, view[1:]):
        a, b = rects[columns[i][0]], rects[columns[j][0]]
        need(abs(b[0] - a[0] - a[2] - BETWEEN) <= TOL, f"gap between columns {i + 1} and {j + 1} is {b[0] - a[0] - a[2]:g}, expected {BETWEEN}")
    for i, c in enumerate(columns):
        if i in view:
            continue
        for w in c:
            r = rects[w]
            left = r[0] < FULL[0]
            need(left == (i < view[0]), f"column {i + 1} is parked at {fmt(r)}, on the wrong side")
    return view


def need_in_view(r):
    need(r[0] >= FULL[0] - TOL and r[0] + r[2] <= FULL[0] + FULL[2] + TOL and not parked(r), f"the focused column is at {fmt(r)}, not fully in view")


def go(s, order, i):
    """Focuses the window at place i of the tape, one column at a time."""
    for _ in range(2 * len(order)):
        at = order.index(s.active())
        if at == i:
            return s.settle()
        s.do("layoutmsg", "focus", "r" if at < i else "l")
    raise Failed(f"layoutmsg focus never reaches column {i + 1}")


def shift(before, after):
    """How far the tape moved, from a window in view both times. Left is negative."""
    both = [w for w in before if w in after and not parked(before[w]) and not parked(after[w])]
    need(both, "no column stayed in view, so the scroll cannot be measured")
    moves = [after[w][0] - before[w][0] for w in both]
    need(max(moves) - min(moves) <= TOL, f"columns moved by different amounts: {moves}")
    return moves[0]


def scrolling():
    """Hyprland's scrolling layout: columns on an endless tape."""
    half = TAPE.format(width=0.5)
    with case("scrolling: the layout exists") as there:
        with Session(0, extra=half) as s:
            need(s.json("getoption general:layout").get("str") == "scrolling", f"layout is {s.ask('getoption general:layout')}")
    # A layout that is not there would fail every line below for the same reason.
    if not there.ok:
        return
    with Session(0, extra=half) as s:
        order = []
        for n in range(1, 6):
            with case(f"scrolling: {n} window(s) stand in columns, the newest in view") as c:
                order.append(s.open())
                rects = s.settle()
                if n == 1:
                    need(far(rects[order[0]], TILED_ALONE) <= TOL, f"a lone column is at {fmt(rects[order[0]])}, expected {fmt(TILED_ALONE)}")
                    continue
                view = need_tape(rects, [[w] for w in order])
                need_in_view(rects[order[-1]])
                need(len(view) == 2, f"columns {[i + 1 for i in view]} are in view, expected two halves")
                for i in view:
                    need(abs(rects[order[i]][2] - column_width(0.5)) <= WIDTH_TOL, f"column {i + 1} is {rects[order[i]][2]:g} wide, expected about {column_width(0.5):g}")
                c.note = " ".join(fmt(rects[order[i]]) for i in view)
        tape = [[w] for w in order]
        with case("scrolling: focus scrolls every column fully into view, both ways"):
            for i in (3, 2, 1, 0, 1, 2, 3, 4):
                rects = go(s, order, i)
                need_tape(rects, tape)
                need_in_view(rects[order[i]])
                need(s.key() == order[i], f"the keyboard is in {s.key()}, expected {order[i]}")
        with case("scrolling: movefocus scrolls too"):
            go(s, order, 2)
            for d, i in (("l", 1), ("l", 0), ("r", 1), ("r", 2)):
                rects = s.do("movefocus", d)
                need(s.active() == order[i], f"movefocus {d} went to {s.active()}, expected {order[i]}")
                need_in_view(rects[order[i]])
        with case("scrolling: focus wraps around at both ends"):
            go(s, order, 4)
            need_in_view(s.do("layoutmsg", "focus", "r")[order[0]])
            need(s.active() == order[0], f"focus r from the last column went to {s.active()}, expected {order[0]}")
            need_in_view(s.do("layoutmsg", "focus", "l")[order[4]])
            need(s.active() == order[4], f"focus l from the first column went to {s.active()}, expected {order[4]}")
        with case("scrolling: only columns in view have a border ring"):
            rects = go(s, order, 2)
            need_rings(s, [w for w in order if not parked(rects[w])])
        pitch = column_width(0.5) + BETWEEN
        with case("scrolling: move +col and -col scroll by one column"):
            go(s, order, 0)
            # Focus sits at the edge that the view moves toward, so a version of move that also
            # takes the focus along scrolls by the same amount.
            before = go(s, order, 1)
            after = s.do("layoutmsg", "move", "+col")
            need_tape(after, tape)
            need(abs(shift(before, after) + pitch) <= WIDTH_TOL, f"+col moved the tape by {shift(before, after):g}, expected {-pitch:g}")
            before = go(s, order, 1)
            after = s.do("layoutmsg", "move", "-col")
            need_tape(after, tape)
            need(abs(shift(before, after) - pitch) <= WIDTH_TOL, f"-col moved the tape by {shift(before, after):g}, expected {pitch:g}")
        with case("scrolling: move by points leaves a column partly in view, at its true place") as c:
            go(s, order, 1)
            before = go(s, order, 2)
            after = s.do("layoutmsg", "move", "+200")
            moved = shift(before, after)
            need(abs(abs(moved) - 200) <= TOL, f"the tape moved by {moved:g}, expected 200")
            view = need_tape(after, tape)
            cut = [w for i in view for w in tape[i] if after[w][0] < FULL[0] or after[w][0] + after[w][2] > FULL[2]]
            need(cut, "no column is cut by the screen edge")
            need_rings(s, [tape[i][0] for i in view])
            c.note = " ".join(fmt(after[tape[i][0]]) for i in view)
            back = s.do("layoutmsg", "move", "-200")
            need(abs(shift(before, back)) <= TOL, f"-200 did not undo it: off by {shift(before, back):g}")
        with case("scrolling: workspace 2 and back keeps the scroll position"):
            before = go(s, order, 2)
            need(all(parked(r) for r in s.do("workspace", "2").values()), "not every window is parked on workspace 2")
            after = s.do("workspace", "1")
            for w in order:
                need(parked(after[w]) == parked(before[w]) and (parked(after[w]) or far(after[w], before[w]) <= TOL),
                     f"window {w} is at {fmt(after[w])}, was at {fmt(before[w])}")
            need(s.active() == order[2], f"focus is on {s.active()}, expected {order[2]}")
        with case("scrolling: closing a column closes the gap"):
            go(s, order, 2)
            s.do("killactive")
            order.pop(2)
            need_tape(s.settle(), [[w] for w in order])
            need_in_view(s.real()[s.active()])
        with case("scrolling: kill brings parked columns back on screen"):
            go(s, order, 0)
            need(any(parked(r) for r in s.real().values()), "no column was parked first")
            s.ask("kill")
            need(s.daemon.wait(5) == 0, f"exit code {s.daemon.returncode}")
            bad = [r for r in s.settle().values() if visible(r)[0] * visible(r)[1] < 0.95 * r[2] * r[3]]
            need(not bad, f"still off screen: {' '.join(fmt(r) for r in bad)}")


def by_height(rects, wids):
    return sorted(wids, key=lambda w: rects[w][1])


def need_stacked(s, rects, want, active):
    """Checks the tape against columns whose inner order is free, and that focus stayed."""
    need_tape(rects, [by_height(rects, c) for c in want])
    need(s.active() == active == s.key(), f"active {s.active()}, keyboard in {s.key()}, expected {active}")
    need_in_view(rects[active])


def stack_first(s, order):
    """Puts the first two of three lone columns into one."""
    go(s, order, 1)
    rects = s.do("layoutmsg", "consume")
    need_tape(rects, [by_height(rects, order[:2]), order[2:]])


def consume(s, a, b, c):
    """consume moves the window into the column on its left."""
    go(s, [a, b, c], 1)
    need_stacked(s, s.do("layoutmsg", "consume"), [[a, b], [c]], b)


def expel_lower(s, a, b, c):
    """expel moves a lower window to its own column on the right."""
    stack_first(s, [a, b, c])
    upper, lower = by_height(s.real(), [a, b])
    s.focus(lower)
    need_stacked(s, s.do("layoutmsg", "expel"), [[upper], [lower], [c]], lower)


def expel_upper(s, a, b, c):
    """expel moves an upper window to its own column on the left."""
    stack_first(s, [a, b, c])
    upper, lower = by_height(s.real(), [a, b])
    s.focus(upper)
    need_stacked(s, s.do("layoutmsg", "expel"), [[upper], [lower], [c]], upper)


def promote(s, a, b, c):
    """promote moves a stacked window to its own column on the right."""
    stack_first(s, [a, b, c])
    upper, lower = by_height(s.real(), [a, b])
    # The upper window: expel would send it left, promote must send it right.
    s.focus(upper)
    need_stacked(s, s.do("layoutmsg", "promote"), [[lower], [upper], [c]], upper)


def consume_or_expel_prev(s, a, b, c):
    """consume_or_expel prev joins the left column, then leaves it to the left."""
    go(s, [a, b, c], 1)
    need_stacked(s, s.do("layoutmsg", "consume_or_expel", "prev"), [[a, b], [c]], b)
    need_stacked(s, s.do("layoutmsg", "consume_or_expel", "prev"), [[b], [a], [c]], b)


def consume_or_expel_next(s, a, b, c):
    """consume_or_expel next joins the right column, then leaves it to the right."""
    go(s, [a, b, c], 1)
    need_stacked(s, s.do("layoutmsg", "consume_or_expel", "next"), [[a], [b, c]], b)
    need_stacked(s, s.do("layoutmsg", "consume_or_expel", "next"), [[a], [c], [b]], b)


def columns():
    """Changing the columns of the scrolling layout."""
    half = TAPE.format(width=0.5)
    with Session(3, extra=half) as s:
        order = s.wids()
        with case("columns: colresize sets and changes the real width"):
            go(s, order, 1)
            me = order[1]
            for arg, share in (("0.667", 0.667), ("0.5", 0.5), ("+0.2", 0.7), ("-0.2", 0.5), ("+conf", 0.667), ("-conf", 0.5)):
                rects = s.do("layoutmsg", "colresize", arg)
                need(abs(rects[me][2] - column_width(share)) <= WIDTH_TOL, f"colresize {arg}: width is {rects[me][2]:g}, expected about {column_width(share):g}")
                need_tape(rects, [[w] for w in order])
                need_in_view(rects[me])
        with case("columns: colresize all changes every column"):
            rects = s.do("layoutmsg", "colresize", "all", "0.333")
            need(len(need_tape(rects, [[w] for w in order])) == 3, "three columns of a third are not all in view")
            for w in order:
                need(abs(rects[w][2] - column_width(0.333)) <= WIDTH_TOL, f"window {w} is {rects[w][2]:g} wide")
            s.do("layoutmsg", "colresize", "all", "0.5")
        with case("columns: fit all shows every column"):
            view = need_tape(s.do("layoutmsg", "fit", "all"), [[w] for w in order])
            need(len(view) == 3, f"columns {view} are in view")
            for w in order:
                need_in_view(s.real()[w])
        with case("columns: fit active fills the screen with one column"):
            got = s.do("layoutmsg", "fit", "active")[s.active()]
            need(far(got, TILED_ALONE) <= WIDTH_TOL, f"it is at {fmt(got)}, expected {fmt(TILED_ALONE)}")
            s.do("layoutmsg", "colresize", "all", "0.5")
        with case("columns: center puts the column in the middle"):
            go(s, order, 1)
            r = s.do("layoutmsg", "center")[order[1]]
            need(abs(r[0] + r[2] / 2 - FULL[0] - FULL[2] / 2) <= WIDTH_TOL, f"it is at {fmt(r)}")
        with case("columns: swapcol exchanges two columns"):
            go(s, order, 0)
            before = s.real()
            after = s.do("layoutmsg", "swapcol", "r")
            order[0], order[1] = order[1], order[0]
            need_tape(after, [[w] for w in order])
            need(s.active() == order[1], f"focus went to {s.active()}, expected {order[1]}")
            need(far(after[order[0]], before[order[1]]) <= WIDTH_TOL, f"window {order[0]} is at {fmt(after[order[0]])}, expected {fmt(before[order[1]])}")
        with case("columns: a lone column keeps its width with fullscreen_on_one_column off"):
            need(s.ask("keyword scrolling:fullscreen_on_one_column false").strip() == "ok", "keyword was refused")
            for _ in range(2):
                s.do("killactive")
            (r,) = s.settle().values()
            need(abs(r[2] - column_width(0.5)) <= WIDTH_TOL, f"width is {r[2]:g}, expected about {column_width(0.5):g}")
    # Each gets its own windows, so one wrong message does not fail the next check.
    for check in (consume, expel_lower, expel_upper, promote, consume_or_expel_prev, consume_or_expel_next):
        with case("columns: " + check.__doc__.rstrip(".")):
            with Session(3, extra=half) as s:
                check(s, *s.wids())
    with Session(4) as s:
        with case("columns: dwindle to scrolling and back keeps every window"):
            need_tiled(s.real())
            rects = s.do("setlayout", "scrolling")
            need(set(rects) == set(s.wids()), "a window is missing")
            need(any(parked(r) for r in rects.values()), "four halves fit the screen, so this is not the scrolling layout")
            need_in_view(rects[s.active()])
            need_tiled(s.do("setlayout", "dwindle"))
        with case("columns: keyword general:layout switches the layout"):
            need(s.ask("keyword general:layout scrolling").strip() == "ok", "keyword was refused")
            need(any(parked(r) for r in s.settle().values()), "nothing changed")
            s.ask("keyword general:layout dwindle")
            need_tiled(s.settle())


def middle_of(r):
    return r[0] + r[2] / 2


def tapeoptions():
    """The less common messages and options of the scrolling layout."""
    half = TAPE.format(width=0.5)
    centre = FULL[0] + FULL[2] / 2
    with Session(4, extra=half) as s:
        order = s.wids()
        tape = [[w] for w in order]
        with case("tape: inhibit_scroll keeps the view, fit_into_view brings the column in"):
            go(s, order, 0)
            go(s, order, 1)
            before = s.do("layoutmsg", "move", "+200")
            s.do("layoutmsg", "inhibit_scroll", "1")
            after = s.do("movefocus", "r")
            need(s.active() == order[2], f"focus is on {s.active()}, expected {order[2]}")
            need(abs(shift(before, after)) <= TOL, f"the view moved by {shift(before, after):g}")
            need(after[order[2]][0] + after[order[2]][2] > FULL[2] + TOL, "the column was already fully in view, so nothing was tested")
            need_in_view(s.do("layoutmsg", "fit_into_view")[order[2]])
        with case("tape: with inhibit_scroll, a parked column still scrolls in when focused"):
            s.do("layoutmsg", "inhibit_scroll", "1")
            go(s, order, 2)
            need(parked(s.real()[order[0]]), "column 1 is not parked, so nothing was tested")
            s.focus(order[0])
            need_in_view(s.settle()[order[0]])
        with case("tape: inhibit_scroll off scrolls with focus again"):
            s.do("layoutmsg", "inhibit_scroll", "0")
            go(s, order, 1)
            need_in_view(s.do("movefocus", "r")[order[2]])
        with case("tape: fit toend shares the screen between this column and all after it"):
            go(s, order, 1)
            rects = s.do("layoutmsg", "fit", "toend")
            need(need_tape(rects, tape) == [1, 2, 3], "columns 2 to 4 are not the ones in view")
            for w in order[1:]:
                need(abs(rects[w][2] - column_width(1 / 3)) <= WIDTH_TOL, f"window {w} is {rects[w][2]:g} wide")
    with Session(4, extra=half) as s:
        order = s.wids()
        with case("tape: fit tobeg shares the screen between this column and all before it"):
            go(s, order, 2)
            rects = s.do("layoutmsg", "fit", "tobeg")
            need(need_tape(rects, [[w] for w in order]) == [0, 1, 2], "columns 1 to 3 are not the ones in view")
            for w in order[:3]:
                need(abs(rects[w][2] - column_width(1 / 3)) <= WIDTH_TOL, f"window {w} is {rects[w][2]:g} wide")
    with Session(2, extra=half) as s:
        a, b = s.wids()
        with case("tape: fit expand takes the free space"):
            s.focus(b)
            s.do("layoutmsg", "colresize", "0.333")
            rects = s.do("layoutmsg", "fit", "expand")
            need(abs(rects[b][2] - column_width(0.5)) <= WIDTH_TOL and abs(rects[a][2] - column_width(0.5)) <= WIDTH_TOL,
                 f"widths are {rects[a][2]:g} and {rects[b][2]:g}")
        with case("tape: fit visible fills the screen with the columns in view"):
            s.do("layoutmsg", "colresize", "all", "0.333")
            rects = s.do("layoutmsg", "fit", "visible")
            need_tape(rects, [[a], [b]])
            need(all(abs(r[2] - column_width(0.5)) <= WIDTH_TOL for r in rects.values()), f"widths are {[r[2] for r in rects.values()]}")
        with case("tape: focus u and d move inside a stacked column"):
            s.do("layoutmsg", "consume")
            upper, lower = by_height(s.real(), [a, b])
            s.focus(lower)
            for d, want in (("u", upper), ("d", lower)):
                s.do("layoutmsg", "focus", d)
                need(s.active() == want == s.key(), f"focus {d}: active {s.active()}, keyboard in {s.key()}, expected {want}")
    for method, name in ((0, "center"), (2, "clamped center")):
        with Session(4, extra=half + f"scrolling {{\n    focus_fit_method = {method}\n    wrap_focus = false\n}}\n") as s:
            order = s.wids()
            with case(f"tape: focus_fit_method {method} is {name}"):
                for i in (3, 2, 1, 0):
                    r = go(s, order, i)[order[i]]
                    if method == 2 and i in (0, 3):
                        edge = r[0] - TILED_ALONE[0] if i == 0 else r[0] + r[2] - TILED_ALONE[0] - TILED_ALONE[2]
                        need(abs(edge) <= WIDTH_TOL, f"column {i + 1} is {edge:g} pt off the end: {fmt(r)}")
                    else:
                        need(abs(middle_of(r) - centre) <= WIDTH_TOL, f"column {i + 1} is not centered: {fmt(r)}")
            if method == 0:
                with case("tape: wrap_focus off stops at both ends"):
                    go(s, order, 0)
                    s.do("layoutmsg", "focus", "l")
                    need(s.active() == order[0], f"focus l from the first column went to {s.active()}")
                    go(s, order, 3)
                    s.do("layoutmsg", "focus", "r")
                    need(s.active() == order[3], f"focus r from the last column went to {s.active()}")
    with Session(4, follow=1, extra=half) as s:
        order = s.wids()
        back = subprocess.check_output([INPUT, "cursor"], text=True).split()
        try:
            with case("tape: hovering a column that barely shows does not focus it"):
                go(s, order, 0)
                go(s, order, 1)
                before = s.do("layoutmsg", "move", "+200")
                r = before[order[2]]
                need(not parked(r) and visible(r)[0] < 0.4 * r[2], f"column 3 is at {fmt(r)}, so nothing was tested")
                me = s.active()
                # Start over the focused column, so the hover is a real crossing.
                hminput("move", middle_of(before[me]), r[1] + 300)
                hminput("move", r[0] + visible(r)[0] / 2, r[1] + 300)
                after = s.settle()
                need(s.active() == me, f"focus went to {s.active()}, expected {me}")
                need(abs(shift(before, after)) <= TOL, "the tape moved")
        finally:
            hminput("move", *map(float, back))


def need_all_parked(rects, wids):
    bad = {w: rects[w] for w in wids if not parked(rects[w])}
    need(not bad, "not in a corner: " + ", ".join(f"{w} {fmt(r)}" for w, r in bad.items()))


def need_slides(w, wids, start, right=None):
    """Every window went along its row, and to or from the right side if asked."""
    for wid in wids:
        m = motion(w, wid, start, now_ns())
        need(m["off_row"] is not None, f"window {wid} neither entered nor left")
        need(m["off_row"] <= TOL, f"window {wid} was {m['off_row']:.0f} pt off its row")
        need(m["back"] <= 1, f"window {wid} stepped back {m['back']:g} pt")
        if right:
            r = w.before(wid, start) if parked(w.before(wid, start)) else w.changes[wid][-1][1]
            need(r[0] > FULL[2] / 2, f"window {wid} used the left side: {fmt(r)}")


def slides():
    """Windows that leave and enter the view while animations run, and what interrupts them."""
    with Session(3, anim=True, live=False) as s:
        home, wids = s.real(), s.wids()
        with case("slide: every window that left a workspace ends in a corner"):
            need_all_parked(s.do("workspace", "2"), wids)
            need_rings(s, [])
            need_same(s.do("workspace", "1"), home, "after coming back")
        for wait in (0.1, 0.25, 0.45):
            with case(f"slide: turning back after {wait * 1000:.0f} ms leaves every window in place"):
                s.send("workspace", "2")
                time.sleep(wait)
                s.send("workspace", "1")
                need_same(s.settle(), home, "after turning back")
        with case("slide: there, back and there again within 300 ms ends in the corners"):
            for space in ("2", "1", "2"):
                s.send("workspace", space)
                time.sleep(0.1)
            need_all_parked(s.settle(), wids)
            need_same(s.do("workspace", "1"), home, "after coming back")
        with case("slide: a window sent away silently leaves along its row"):
            me = s.active()
            with Watch(s) as w:
                start = now_ns()
                s.send("movetoworkspacesilent", "3")
                time.sleep(ANIM_MS / 1000 + 0.2)
            need_all_parked(s.settle(), [me])
            need_slides(w, [me], start)
        with case("slide: a special workspace leaves and enters on the right"):
            me = s.active()
            for what in (("movetoworkspacesilent", "special"), ("togglespecialworkspace",), ("togglespecialworkspace",)):
                with Watch(s) as w:
                    start = now_ns()
                    s.send(*what)
                    time.sleep(ANIM_MS / 1000 + 0.2)
                need_slides(w, [me], start, right=True)
            need_all_parked(s.settle(), [me])
    for wait in (0.1, 0.3):
        with case(f"slide: kill {wait * 1000:.0f} ms into a slide brings every window back"):
            with Session(3, anim=True, live=False) as s:
                s.send("workspace", "2")
                time.sleep(wait)
                s.ask("kill")
                need(s.daemon.wait(5) == 0, f"exit code {s.daemon.returncode}")
                bad = [r for r in s.settle().values() if visible(r)[0] * visible(r)[1] < 0.95 * r[2] * r[3]]
                need(not bad, f"still off screen: {' '.join(fmt(r) for r in bad)}")
    with Session(3) as s:
        with case("slide: with animations off a window goes straight to its corner"):
            home, wids = s.real(), s.wids()
            with Watch(s) as w:
                start = now_ns()
                s.send("workspace", "2")
                time.sleep(0.4)
            need_all_parked(s.settle(), wids)
            strips = [r for wid in wids for _, r in w.between(wid, start, now_ns()) if not parked(r) and visible(r)[0] <= STRIP]
            need(not strips, f"it showed as a strip: {[fmt(r) for r in strips]}")
            need_same(s.do("workspace", "1"), home, "after coming back")


def scrollmotion():
    """How a scroll looks and how soon it starts."""
    with Session(5, anim=True, live=False, extra=TAPE.format(width=0.5)) as s:
        order = s.wids()
        go(s, order, 0)
        go(s, order, 1)
        marks, moves, sizes, slides = [], [], 0, []
        with Watch(s) as w:
            # From columns 1 and 2 in view to 4 and 5, and back. Only the first step left does not scroll.
            for d in "rrrllll":
                marks.append((now_ns(), d))
                s.send("layoutmsg", "focus", d)
                time.sleep(ANIM_MS / 1000 + 0.2)
        with case("scroll: columns that stay in view move without changing size"):
            for (start, d), (end, _) in zip(marks, marks[1:] + [(now_ns(), "")]):
                for wid in order:
                    steps = w.between(wid, start, end)
                    if len(steps) < 2:
                        continue
                    origin, target = w.before(wid, start), steps[-1][1]
                    if parked(target) or parked(origin):
                        slides.append(motion(w, wid, start, end))
                        continue
                    moves.append(motion(w, wid, start, end))
                    sizes += len({r[2:] for _, r in steps} | {origin[2:]}) - 1
            need(moves, "no column moved while it stayed in view")
            need(not sizes, f"{sizes} size changes during a scroll")
        if moves:
            report_motion("scroll", moves)
        if slides:
            report_motion("scroll, columns entering and leaving", slides)
    # Full-width columns, so every step scrolls the whole screen.
    binds = f"bind = {RARE}, f19, layoutmsg, focus l\nbind = {RARE}, f18, layoutmsg, focus r\n"
    for anim in (False, True):
        with Session(3, anim=anim, live=False, anim_ms=100, extra=TAPE.format(width=1.0) + binds) as s:
            key_latency(s, f"scroll step, animations {'on' if anim else 'off'}", [F18 if i % 2 else F19 for i in range(30)], 0.2 if anim else 0.08)


def row_errors(watch, wids, stride, start, end):
    """How far columns in view were from standing side by side, each time the row held still for a
    moment. Their app moves them one after the other, so between two writes the row is never straight.
    """
    times = sorted({t for wid in wids for t, _ in watch.between(wid, start, end)})
    off = []
    for t, after in zip(times, times[1:] + [end]):
        # Out of rest, macOS shows the first window one refresh before the others.
        if after - t < 4e6 or t - times[0] < 1.5e6 * FRAME_MS:
            continue
        row = [(i, r) for i, r in enumerate(watch.before(wid, t + 1) for wid in wids) if not parked(r) and visible(r)[0] > STRIP]
        off += [abs(b[0] - a[0] - (j - i) * stride) for (i, a), (j, b) in zip(row, row[1:])]
    return off


def quicksteps():
    """Steps that come while the row still moves, as when a key is pressed fast or held down."""
    width = 0.95
    with Session(6, anim=True, live=False, anim_ms=180, extra=TAPE.format(width=width)) as s:
        order = s.wids()
        go(s, order, 1)
        seats = s.real()
        # Of a full column and the sliver beside it, wherever the view stands.
        stride = seats[order[2]][0] - seats[order[1]][0]
        need(0 < stride < FULL[2], f"columns 2 and 3 are not side by side: {seats}")
        for pause in (0.04, 0.07, 0.11):
            with case(f"quick steps: columns stay side by side with {pause * 1000:.0f} ms between steps") as c:
                off = []
                for steps in ("rrrr", "llll", "rrll"):
                    go(s, order, 1 if steps[0] == "r" else 5)
                    with Watch(s) as w:
                        start = now_ns()
                        for d in steps:
                            s.send("layoutmsg", "focus", d)
                            time.sleep(pause)
                        time.sleep(0.35)
                    off += row_errors(w, order, stride, start, now_ns())
                need(len(off) > 10, f"only {len(off)} moments with two columns in view")
                c.note = f"worst {max(off):.0f} pt, off in {sum(x > TOL for x in off)} of {len(off)} moments"
                number(f"quick steps, {pause * 1000:.0f} ms apart", c.note)
                need(max(off) <= TOL, c.note)


# The shim reads a window back this long after its last frame.
SETTLE_MS = 70


def drag_while(s, lead_ms, wanted):
    """Swaps two tiles and drags the active one by its title bar. The press comes lead_ms before
    the animation ends (negative: after it). Tries until the press really falls in the wanted
    span, in ms after the last frame of the animation, and returns that time.
    """
    global own_clicks
    seen = []
    for _ in range(8):
        home = s.settle()
        me = s.active()
        goal = next(r for w, r in home.items() if w != me)
        with Watch(s) as w:
            start = now_ns()
            s.send("swapwindow", "l" if home[me][0] > goal[0] else "r")
            # hminput needs about 100 ms before it presses.
            time.sleep(max(0, (s.anim_ms - lead_ms - 100) / 1000))
            x, y = s.real()[me][:2] if lead_ms > 0 else goal[:2]
            to = middle_of(home[me])
            marks = hminput("drag", owner(s, me), x + goal[2] / 2, y + 14.0, to, y + 214.0)
            own_clicks += 1
            time.sleep(0.3)
        last = [t for t, _ in w.between(me, start, marks["down"])]
        due = start + s.anim_ms * 1e6
        after = (marks["down"] - (due if marks["down"] < due - 20e6 or not last else last[-1])) / 1e6
        seen.append(round(after))
        if not wanted[0] <= after <= wanted[1]:
            lead_ms += after - sum(wanted) / 2
            continue
        need(len(w.between(me, marks["down"], marks["up"])) > 5, "the window did not follow the mouse")
        end = s.settle()
        need_same(end, home, "after dragging the window back to its old tile")
        need_same({k: tuple(c["at"] + c["size"]) for k, c in s.clients().items()}, end, "clients")
        return after
    raise Failed(f"the press never came at the right time, so nothing was tested: {seen} ms")


def readback():
    """What landfall knows must match the real frames, although it does not read every write back."""
    agree = lambda s: need_same({w: tuple(c["at"] + c["size"]) for w, c in s.clients().items()}, s.settle(), "clients")
    with Session(3, anim=True, live=False) as s:
        with case("readback: an animation causes no events of its own") as c:
            s.ask("stats reset")
            for i in range(6):
                s.send("swapwindow", "lr"[i % 2])
                time.sleep(ANIM_MS / 1000 + 0.3)
            count = event_count(s.json("stats"))
            c.note = f"{count} events for 6 dispatches and 1 stats request"
            need(count <= 8, c.note)
            agree(s)
    with Session(2, anim=True, live=False, anim_ms=1500) as s:
        with case("readback: a title bar drag during an animation is still seen") as c:
            c.note = f"pressed {-drag_while(s, 900, (-1200, -200)):.0f} ms before the end"
    with Session(2, anim=True, live=False) as s:
        with case(f"readback: a title bar drag within {SETTLE_MS} ms after an animation is still seen") as c:
            c.note = f"pressed {drag_while(s, -35, (0, SETTLE_MS - 5)):.0f} ms after the last frame"
        with case("readback: right after a motion the rings belong to the right windows"):
            for space in ("2", "1"):
                s.send("workspace", space)
                time.sleep(ANIM_MS / 1000 + 0.05)
            need_rings(s, s.wids())
            need_same({k: tuple(c["at"] + c["size"]) for k, c in s.clients().items()}, s.settle(), "clients")
    with Session(2, anim=True, live=False) as s:
        with case("readback: a window with a minimum size keeps its ring after swaps and a workspace switch"):
            s.open(minimum="1100x700")
            s.do("swapwindow", "u")
            s.do("swapwindow", "d")
            s.do("workspace", "2")
            need_rings(s, [])
            s.do("workspace", "1")
            need_rings(s, s.wids())
            s.ask("stats reset")
            time.sleep(1)
            need(event_count(s.json("stats")) <= 1, "events keep coming although nothing moves")


def idle():
    with Session(3, anim=True) as s:
        s.do("swapwindow", "l")
        time.sleep(1)
        with case("idle: no CPU over 10 s") as c:
            def used():
                out = subprocess.check_output(["ps", "-o", "cputime=,rss=", "-p", str(s.daemon.pid)], text=True).split()
                minutes, seconds = out[0].split(":")
                return int(minutes) * 60 + float(seconds), int(out[1]) / 1024
            cpu, _ = used()
            time.sleep(10)
            later, memory = used()
            c.note = f"{(later - cpu) * 10:.1f}% CPU, {memory:.0f} MB resident"
            number("daemon at rest", c.note)
            need(later - cpu < 0.02, c.note)


SCENARIOS = [tiling, focus, movement, workspaces, displays, floating, layouts, closing, leaving, nativefs, requests, extras, borders, stubborn, second, nativedrag, hotkeys, mousebinds, races, scrolling, columns, tapeoptions, scrollmotion, quicksteps, slides, latency, smoothness, moveonly, slowapp, readback, idle]


def main():
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    signal.signal(signal.SIGHUP, lambda *_: sys.exit(129))
    (WORK / "runner.pid").write_text(str(os.getpid()))
    names = sys.argv[2:]
    unknown = set(names) - {f.__name__ for f in SCENARIOS}
    if unknown:
        sys.exit(f"Unknown scenario: {', '.join(sorted(unknown))}. Known: {', '.join(f.__name__ for f in SCENARIOS)}")
    print("screen " + ", then ".join(f"{fmt(frame_of(q))}, usable {fmt(usable_of(q))}, {q['hz']} Hz" for q in SCREENS), flush=True)
    try:
        for f in SCENARIOS:
            if names and f.__name__ not in names:
                continue
            busy, pressed, began = others(), clicks(), time.time()
            # A session that cannot start fails its scenario once and the run goes on.
            try:
                f()
            except Exception as e:
                with case(f"{f.__name__}: scenario could not run"):
                    raise e
            took.append(f"{f.__name__} {time.time() - began:.0f}")
            if clicks() != pressed:
                clicked.append(f.__name__)
                print(f"NOTE  {f.__name__}: someone else pressed the mouse {clicks() - pressed} time(s). A click can move the test windows.", flush=True)
            if busy or others():
                overlapped.append(f.__name__)
                print(f"NOTE  {f.__name__} overlapped with another live test on this Mac", flush=True)
    finally:
        for p in children:
            stop(p)
    with open(WORK / "summary.jsonl", "a") as f:
        f.write(json.dumps([results, numbers, took, clicked, overlapped]) + "\n")
    return 1 if not results or any(not ok for ok, _ in results) else 0


def summary():
    """Prints the end of the report for all turns of this run."""
    path = WORK / "summary.jsonl"
    turns = [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []
    done, figures, times, clicked_in, shared = (sum((t[i] for t in turns), []) for i in range(5))
    # A turn that never started must not look like a clean one.
    planned = (WORK / "planned").read_text().split()
    ran = {t.split()[0] for t in times}
    done += [[False, f"{name}: did not run to the end"] for name in planned if name not in ran]
    failed = [name for ok, name in done if not ok]
    print("\nNumbers")
    for name, text in figures:
        print(f"  {name}: {text}")
    print(f"\n{len(done) - len(failed)} passed, {len(failed)} failed")
    for name in failed:
        print(f"  FAIL  {name}")
    print(f"  Seconds: {', '.join(times)}")
    if clicked_in:
        print(f"  Mouse clicks by someone else, so less certain: {', '.join(clicked_in)}")
    if shared:
        print(f"  Overlapped with another live test, so less certain: {', '.join(shared)}")
    return 1 if failed or not done else 0


if __name__ == "__main__":
    sys.exit(summary() if sys.argv[2:] == ["--summary"] else main())
