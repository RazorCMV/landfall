#!/usr/bin/env python3
"""Measures how hyprmac moves real, heavy apps, with live_resize on and off.

Usage: scripts/realapps.py [group...]    Without names it runs all. Groups: see GROUPS.
       HYPRMAC_BIN=<file>       Tests that binary. The default is build/hyprmac.
       REALAPPS_OUT=<dir>       Keeps the raw samples and the numbers of each group.
       REALAPPS_ROUNDS=<n>      Repeats both modes n times. One round takes about 40 seconds per group.
       REALAPPS_ONLY=<name,...> Runs only those scenarios. Example: open,close
       REALAPPS_MODES=<m,...>   Values of live_resize to test. The default is false,true.

Every app is a separate instance started here and managed by pid. Instances the user runs
are never managed, moved or closed. Bounds come from the window server (tools/winpos).
"""

import json
import os
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
AERO_OFF = Path("scripts/aero-off")
WINPOS = str(ROOT / "build/tools/winpos")
# Not hmtestwin: the e2e suite manages every process of that name.
TESTWIN = str(ROOT / "build/tools/realapps-win")
AX = str(ROOT / "build/tools/realapps-ax")
INPUT = str(ROOT / "build/tools/hminput")
HYPRMAC = os.environ.get("HYPRMAC_BIN", str(ROOT / "build/hyprmac"))
OUT = os.environ.get("REALAPPS_OUT")
ROUNDS = int(os.environ.get("REALAPPS_ROUNDS", "1"))
ONLY = os.environ.get("REALAPPS_ONLY", "swap,togglesplit,setlayout,workspace,burst,nudge,dialogs,static,focus,open,close").split(",")
MODES = os.environ.get("REALAPPS_MODES", "false,true").split(",")

# The first name is the reference: test windows that cost nothing to resize.
GROUPS = {
    "testwin": ["testwin"] * 3,
    "brave": ["brave"] * 3,
    "ghostty": ["ghostty"] * 3,
    "terminal": ["terminal"] * 3,
    "textedit": ["textedit"] * 3,
    "mix": ["brave", "brave", "ghostty", "terminal"],
    "brave4": ["brave"] * 4,
    "native": ["textedit", "terminal", "ghostty"],
    "pair": ["brave", "ghostty"],
}
APPS = {
    "brave": "/Applications/Brave Browser.app",
    "ghostty": "/Applications/Ghostty.app",
    "terminal": "/System/Applications/Utilities/Terminal.app",
    "textedit": "/System/Applications/TextEdit.app",
}
# The animation lines are those of the default config. No binds, so no hotkeys are taken.
CONFIG = """
general {
    gaps_in = 5
    gaps_out = 10
    border_size = 2
    layout = dwindle
}
decoration {
    rounding = 10
}
dwindle {
    preserve_split = true
    force_split = 2
}
input {
    follow_mouse = 0
}
animations {
    enabled = true
    live_resize = true
    bezier = myBezier, 0.05, 0.9, 0.1, 1.05
    animation = windows, 1, 7, myBezier
    animation = workspaces, 1, 6, default
}
"""
BETWEEN = 2 * (5 + 2)   # window edge to window edge
TOL = 2.0               # points
GRID = 20.0             # points
NEAR = 8.0              # points. Closer than this the curve creeps and whole-point steps get rare
SETTLE = 1.15           # seconds. The animation takes 0.7
LATE_MS = 1000          # any change after this is jitter
PAGE = """<!doctype html><title>heavy</title><style>
body{margin:0;font:14px sans-serif;background:#fafafa}main{display:flex;flex-wrap:wrap;gap:12px;padding:12px}
article{flex:1 1 220px;padding:12px;border-radius:12px;background:linear-gradient(135deg,#fff,#dde6ff);box-shadow:0 4px 18px #0003}
</style><main></main><script>
document.querySelector('main').innerHTML=Array.from({length:1500},(_,i)=>`<article><h3>Card ${i}</h3><p>${
'The quick brown fox jumps over the lazy dog. '.repeat(3+i%5)}</p><button>Open</button></article>`).join('')</script>"""


def now_ns():
    return time.clock_gettime_ns(time.CLOCK_UPTIME_RAW)  # the clock winpos --watch uses


def alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def others():
    """Live tests of other agents. They share the screen, focus and CPU with this run."""
    folder = Path(os.environ.get("TMPDIR", "/tmp")) / "hyprmac-aero-off"
    pids = [int(f.suffix[1:]) for f in folder.glob("pid.*")]
    return [p for p in pids if p != os.getppid() and alive(p)]


def shaken():
    """Something else moved windows during this run: another live test, or AeroSpace, which
    answers its command line only while it is tiling."""
    aero = shutil.which("aerospace", path="/opt/homebrew/bin:/usr/local/bin")
    return bool(others()) or bool(aero) and subprocess.run([aero, "list-workspaces", "--focused"], capture_output=True).returncode == 0


def cpu_seconds(pids):
    """CPU time per process so far. `ps -o %cpu` is a slow average and hides a half-second burst."""
    out = subprocess.run(["ps", "-o", "pid=,time=", "-p", ",".join(map(str, pids))], capture_output=True, text=True).stdout
    used = {}
    for line in out.splitlines():
        pid, t = line.split()
        s = 0.0
        for part in t.split(":"):
            s = s * 60 + float(part)
        used[int(pid)] = s
    return used


def cpu_since(before):
    """Helper processes that ended in between are left out."""
    now = cpu_seconds(before)
    return sum(now[p] - before[p] for p in now)


def bounds(pids):
    """The windows that are really on the screen. A background tab is not."""
    out = subprocess.check_output([WINPOS, "-", "--pid", ",".join(map(str, pids))])
    return {w["wid"]: (w["x"], w["y"], w["w"], w["h"]) for w in json.loads(out) if w["onscreen"]}


def far(a, b):
    return max(abs(p - q) for p, q in zip(a, b))


def overlap(rects):
    """The deepest overlap between any two windows, in points."""
    rs, worst = list(rects), 0.0
    for i, a in enumerate(rs):
        for b in rs[i + 1:]:
            dx = min(a[0] + a[2], b[0] + b[2]) - max(a[0], b[0])
            dy = min(a[1] + a[3], b[1] + b[3]) - max(a[1], b[1])
            worst = max(worst, min(dx, dy))
    return worst


class Group:
    def __init__(self, name, work):
        self.name, self.work = name, work
        self.pids, self.kinds, self.procs = {}, {}, []
        self.daemon = self.watch = None
        self.sock = work / "s"
        self.rows, self.bugs, self.disturbed = [], {}, 0

    # ---- apps ----

    def app(self, kind):
        """Opens one more window of that app. The first one starts a new instance."""
        page, text, run = self.work / "heavy.html", self.work / "long.txt", self.work / "fill.command"
        if kind in self.pids:
            if kind == "testwin":
                os.kill(self.pids[kind], signal.SIGUSR1)
            elif kind == "brave":
                # A second start with the same profile hands the page to the running instance.
                subprocess.run([APPS[kind] + "/Contents/MacOS/Brave Browser", f"--user-data-dir={self.work}/brave",
                                "--new-window", page.as_uri()], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=20)
            else:
                self.press(kind)
            return
        if kind == "testwin":
            p = subprocess.Popen([TESTWIN, "1"], stdout=subprocess.DEVNULL)
            self.procs.append(p)
            self.pids[kind] = p.pid
            return
        # The user's saved windows are neither restored nor replaced.
        fresh = ["-ApplePersistenceIgnoreState", "YES"]
        args = {
            "brave": [f"--user-data-dir={self.work}/brave", "--no-first-run", "--no-default-browser-check", "--use-mock-keychain",
                      "--disable-background-networking", "--disable-component-update", "--disable-sync", "--new-window", page.as_uri()],
            "ghostty": ["--window-save-state=never", "--confirm-close-surface=false", f"--command={run}"],
            "terminal": ["--open", str(run)] + fresh,
            "textedit": ["--open", str(text)] + fresh,
        }[kind]
        before = set(subprocess.run(["pgrep", "-f", APPS[kind]], capture_output=True, text=True).stdout.split())
        out = subprocess.run([AX, "launch", APPS[kind]] + args, capture_output=True, text=True, timeout=30)
        pid = int(out.stdout or 0)
        if not pid or str(pid) in before:
            raise RuntimeError(f"{kind}: no separate instance. {out.stderr.strip()}")
        self.pids[kind] = pid
        (self.work / "pids").open("a").write(f"{pid}\n")

    def press(self, kind):
        """Command+N through the menu bar of exactly that process."""
        for _ in range(20):
            if self.shortcut(kind, "n"):
                return
            time.sleep(0.2)
        raise RuntimeError(f"{kind}: no menu item for a new window")

    def app_pids(self):
        """The apps and the helper processes of this Brave."""
        out = list(self.pids.values())
        if "brave" in self.pids:
            out += map(int, subprocess.run(["pgrep", "-f", f"user-data-dir={self.work}/brave"], capture_output=True, text=True).stdout.split())
        return sorted(set(out))

    # ---- daemon ----

    def start_daemon(self):
        conf = self.work / "test.conf"
        conf.write_text(CONFIG)
        env = dict(os.environ, HYPRMAC_SOCKET=str(self.sock), HYPRMAC_CONFIG=str(conf),
                   HYPRMAC_ONLY=",".join(f"pid:{p}" for p in self.pids.values()))
        self.daemon = subprocess.Popen([HYPRMAC], env=env, stdout=open(self.work / "daemon.log", "w"), stderr=subprocess.STDOUT)
        for _ in range(250):
            try:
                self.ask("version")
                return
            except OSError:
                time.sleep(0.02)
        raise RuntimeError("the daemon did not start: " + (self.work / "daemon.log").read_text()[-300:])

    def ask(self, request):
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(3)
            s.connect(str(self.sock))
            s.sendall(request.encode() + b"\n")
            out = b""
            while part := s.recv(65536):
                out += part
            return out.decode()

    def do(self, text):
        reply = self.ask("dispatch " + text)
        if reply.strip() != "ok":
            raise RuntimeError(f"dispatch {text}: {reply}")

    def clients(self):
        out = {}
        for c in json.loads(self.ask("-j clients")):
            out[int(c["address"], 16)] = dict(c, rect=tuple(c["at"] + c["size"]))
        return out

    def active(self):
        w = json.loads(self.ask("-j activewindow"))
        return int(w["address"], 16) if w.get("address") else 0

    def kind_of(self, client):
        return next((k for k, p in self.pids.items() if p == client["pid"]), "?")

    def leftmost(self):
        """Focuses the big window on the left. It is always the same one after a full round."""
        c = {w: v for w, v in self.clients().items() if not v["floating"]}
        wid = min(c, key=lambda w: (c[w]["rect"][0], c[w]["rect"][1]))
        self.do(f"focuswindow address:0x{wid:x}")
        time.sleep(0.25)
        if self.active() != wid:
            self.bug("focus", f"focuswindow {wid} ({self.kind_of(c[wid])}) left the focus on {self.active()}")
        return wid

    def bug(self, scenario, text, kind="BROKEN"):
        """Repeats of one kind in one scenario are counted, and the first one is shown."""
        key = (kind, self.mode, scenario)
        self.bugs.setdefault(key, []).append(text)

    # ---- one measured action ----

    def measure(self, scenario, action, wait=SETTLE):
        while others():
            time.sleep(0.5)
        file = self.work / "watch.txt"
        file.unlink(missing_ok=True)
        before = self.clients()
        self.watch = watch = subprocess.Popen([WINPOS, "--watch", str(file), "-", "--pid", ",".join(map(str, self.pids.values())), "--seconds", "30"])
        while not (file.exists() and file.stat().st_size):
            time.sleep(0.01)
        time.sleep(0.05)
        apps = self.app_pids()
        self.ask("stats reset")
        cpu = cpu_seconds([self.daemon.pid]), cpu_seconds(apps)
        t0 = now_ns()
        action()
        t1 = now_ns()
        time.sleep(max(0, wait - (time.clock_gettime_ns(time.CLOCK_UPTIME_RAW) - t1) / 1e9))
        used = cpu_since(cpu[0]), cpu_since(cpu[1])
        stats = json.loads(self.ask("-j stats"))
        after = self.clients()
        watch.terminate()
        watch.wait()
        if OUT:
            folder = Path(OUT)
            folder.mkdir(parents=True, exist_ok=True)
            shutil.copy(file, folder / f"{self.name}-{self.mode}-{scenario}-{t0}.txt")
        if shaken():
            self.disturbed += 1
            return after
        tracks = {}
        for line in file.read_text().splitlines():
            f = line.split()
            if f[0] != "#":
                tracks.setdefault(int(f[2]), []).append((int(f[0]), tuple(map(float, f[3:7]))))
        self.check(scenario, after, bounds(list(self.pids.values())))
        self.check_focus(scenario)
        depth, covered = self.cover(tracks, set(after), t0)
        for wid in after:
            if wid not in before or wid not in tracks:
                continue
            m = self.motion(tracks[wid], t0, t1)
            if m:
                m.update(scenario=scenario, app=self.kind_of(after[wid]), mode=self.mode, group=self.name, wid=wid)
                self.rows.append(m)
        # Burst and swap overlap by design of the motion. A plain layout change should not.
        self.rows.append({"scenario": scenario, "mode": self.mode, "group": self.name, "app": "*",
                          "overlap": depth, "covered": covered,
                          "daemon_cpu": used[0], "app_cpu": used[1], "pacing": stats["frame_pacing"],
                          "frame_time": stats["frame_time"], "input": stats["input_latency"]})
        return after

    @staticmethod
    def cover(tracks, wids, t0):
        """The deepest overlap between windows during the action, and for how long
        windows overlapped more than they do at the end."""
        now, seen = {}, []
        for t, wid, r in sorted((t, w, r) for w in wids for t, r in tracks.get(w, [])):
            now[wid] = r
            if t >= t0:
                seen.append((t, overlap(now.values())))
        rest = seen[-1][1] if seen else 0.0
        deep = [i for i, (_, d) in enumerate(seen) if d > rest + TOL]
        return max((d for _, d in seen), default=0.0), (seen[deep[-1] + 1][0] - seen[deep[0]][0]) / 1e6 if deep else 0.0

    @staticmethod
    def motion(track, t0, t1):
        """How one window moved. t0 is the first request, t1 the last one of a burst."""
        origin = [r for t, r in track if t < t0]
        steps = [(t, r) for t, r in track if t >= t0]
        if not origin or not steps:
            return None
        origin, target = origin[-1], steps[-1][1]
        # The curve ends in a long creep. Pacing is judged while there is real distance left.
        busy = [t for t, r in steps if far(r, target) > NEAR] or [steps[0][0]]
        rates, gaps = {}, {}
        for key, part in (("pos", slice(0, 2)), ("size", slice(2, 4)), ("any", slice(0, 4))):
            prev, seen = origin[part], []
            for t, r in steps:
                if r[part] != prev and t <= busy[-1]:
                    seen.append(t)
                prev = r[part]
            span = (seen[-1] - seen[0]) / 1e9 if len(seen) > 1 else 0
            rates[key] = (len(seen) - 1) / span if span else None
            gaps[key] = max((b - a for a, b in zip(seen, seen[1:])), default=0) / 1e6
        back, prev = 0.0, origin
        for _, r in steps:
            for a, b, o, g in zip(prev, r, origin, target):
                back = max(back, (a - b) if g >= o else (b - a))
            prev = r
        return {
            "lag": (steps[0][0] - t0) / 1e6,
            "settle": max(0, steps[-1][0] - t1) / 1e6,
            "steps": len(steps), "sizes": len({r[2:] for _, r in steps}),
            "pos_rate": rates["pos"], "size_rate": rates["size"], "rate": rates["any"],
            "gap": gaps["any"], "back": back, "late": sum((t - t1) / 1e6 > LATE_MS for t, _ in steps),
        }

    def check(self, scenario, clients, real):
        """The windows are where hyprmac says and do not cover each other."""
        shown = {w: c for w, c in clients.items() if c["workspace"]["id"] == json.loads(self.ask("-j activeworkspace"))["id"]}
        for w, c in shown.items():
            if w not in real:
                self.bug(scenario, f"{self.kind_of(c)} {w} has the tile {c['rect']}, but is not on the screen", "HOLE")
                continue
            if far(real[w], c["rect"]) <= TOL:
                continue
            # Same corner, other size: the app refused. A few points are the character grid of a terminal.
            corner, size = far(real[w][:2], c["rect"][:2]), far(real[w][2:], c["rect"][2:])
            kind = "STUCK" if corner > TOL else "REFUSED" if size > GRID else "GRID"
            self.bug(scenario, f"{self.kind_of(c)} {w} is at {real[w]}, its tile is {c['rect']}", kind)
        tiles = {w: real[w] for w, c in shown.items() if w in real and not c["floating"] and not c.get("fullscreen")}
        depth = overlap(tiles.values())
        if depth > 0:
            self.bug(scenario, f"tiles overlap by {depth:g} pt: {[(self.kind_of(clients[w]), r) for w, r in tiles.items()]}", "OVERLAP")

    def key_window(self):
        """The frontmost process and its focused window, from macOS."""
        return tuple(map(int, subprocess.check_output([AX, "focus", "0"], text=True).split()[1:3]))

    def check_focus(self, scenario):
        want = self.active()
        pid, wid = self.key_window()
        if want and wid != want:
            self.bug(scenario, f"hyprmac says {want} is focused, the keyboard is in {wid} of pid {pid}", "FOCUS")

    # ---- scenarios ----

    def run_mode(self, mode, kinds):
        self.mode = mode
        reply = self.ask(f"keyword animations:live_resize {self.mode}")
        if reply.strip() != "ok":
            raise RuntimeError(f"keyword: {reply}")
        self.leftmost()
        for d in "rl" * ("swap" in ONLY):
            self.measure("swap", lambda: self.do(f"swapwindow {d}"))
        for _ in range(2 * ("togglesplit" in ONLY)):
            self.measure("togglesplit", lambda: self.do("togglesplit"))
        for layout in ("master", "dwindle") * ("setlayout" in ONLY):
            self.measure("setlayout", lambda: self.do(f"setlayout {layout}"))
        me = self.leftmost()
        for ws in "21" * ("workspace" in ONLY):
            self.measure("workspace", lambda: self.do(f"workspace {ws}"))
        if self.active() != me:
            self.bug("workspace", f"focus came back to {self.active()}, not {me}")

        def burst():
            # Right, left and back to the start. No side gets under 550 pt, so minimum sizes do not interfere.
            start = time.perf_counter()
            for i in range(30):
                self.do("resizeactive -40 0" if 7 <= i < 22 else "resizeactive 40 0")
                time.sleep(max(0, start + (i + 1) / 30 - time.perf_counter()))
        if "burst" in ONLY:
            self.measure("burst", burst)
        if "nudge" in ONLY:
            self.nudge(kinds)
        if "static" in ONLY:
            self.static()
        if "focus" in ONLY and len(self.clients()) == 2:
            self.focus()
        if "dialogs" in ONLY:
            self.dialogs()
        if "open" not in ONLY and "close" not in ONLY:
            return
        for kind in dict.fromkeys(kinds):
            old = set(self.clients())
            self.measure("open", lambda: self.app(kind), wait=2.0)
            now = set(self.clients())
            if len(now - old) != 1:
                self.bug("open", f"{kind}: {len(now - old)} new windows instead of 1")
                continue
            if old - now:
                self.bug("open", f"{kind}: the new window is a tab in place of {old - now}", "TAB")
            wid = (now - old).pop()
            if self.active() != wid:
                self.bug("open", f"{kind}: focus is on {self.active()}, not on the new window {wid}", "FOCUS")
                self.do(f"focuswindow address:0x{wid:x}")
                time.sleep(0.3)
            self.measure("close", lambda: self.do("killactive"), wait=1.4)
            if set(self.clients()) != old:
                self.bug("close", f"{kind}: windows {sorted(old)} became {sorted(self.clients())}")

    def nudge(self, kinds):
        """An app that changes its own frame gets its tile back."""
        for kind in dict.fromkeys(kinds):
            for what in ("move only", "move+size", "menu zoom", "zoom again"):
                wid, c = next((w, c) for w, c in self.clients().items() if self.kind_of(c) == kind)
                x, y, w, h = c["rect"]
                if "zoom" in what:
                    if kind == "testwin":
                        continue
                    self.do(f"focuswindow address:0x{wid:x}")
                    time.sleep(0.3)
                    args = [AX, "menu", str(c["pid"]), "Zoom"]
                else:
                    less = 150 if "size" in what else 0
                    args = [AX, "frame", str(c["pid"]), str(wid)] + [str(v) for v in (x + 90, y + 60, w - less, h - less)]
                self.measure(what, lambda: subprocess.run(args, check=True), wait=1.6)
        # A new layout puts a stuck window right again.
        self.do("setlayout master")
        time.sleep(1)
        self.do("setlayout dwindle")
        time.sleep(1.2)
        self.check("layout after zoom", self.clients(), bounds(list(self.pids.values())))

    def static(self):
        """Where the windows rest in both layouts, and what covers what."""
        s = json.loads(subprocess.check_output([WINPOS, "--screens"]))[0]
        for layout in ("master", "dwindle"):
            self.do(f"setlayout {layout}")
            time.sleep(1.4)
            clients, real = self.clients(), bounds(list(self.pids.values()))
            print(f"  resting, {layout}, {len(clients)} windows", flush=True)
            for w, c in clients.items():
                r = real.get(w, (0, 0, 0, 0))
                off = max(0, r[0] + r[2] - s["x"] - s["w"]), max(0, r[1] + r[3] - s["y"] - s["h"])
                over = [f"{overlap([r, real[o]]):g} pt with {self.kind_of(clients[o])} {o}" for o in clients if o != w and o in real and overlap([r, real[o]]) > 0]
                print(f"    {self.kind_of(c)} {w}: tile {c['rect']}, real {r}, off screen {off}, overlap {over or 'none'}", flush=True)

    def focus(self):
        """How long until macOS agrees with a focus change: by dispatch, then by moving the mouse."""
        home = subprocess.check_output([INPUT, "cursor"], text=True).split()
        left, right = sorted(self.clients().items(), key=lambda x: x[1]["rect"][0])
        self.do(f"focuswindow address:0x{left[0]:x}")
        time.sleep(0.5)
        for way in ("movefocus", "mouse"):
            self.ask(f"keyword input:follow_mouse {int(way == 'mouse')}")
            time.sleep(0.3)
            if way == "mouse":
                self.hover(left[1]["rect"])
                time.sleep(0.5)
            log = open(self.work / "focus.txt", "w")
            watch = self.watch = subprocess.Popen([AX, "focus", "60"], stdout=log)
            time.sleep(0.3)
            sent = []
            for i in range(20):
                wid, c = right if i % 2 == 0 else left
                sent.append((now_ns(), wid, c))
                if way == "mouse":
                    self.hover(c["rect"])
                    # hminput moves in steps. The clock starts when the cursor has arrived.
                    sent[-1] = (now_ns(), wid, c)
                else:
                    self.do("movefocus r" if i % 2 == 0 else "movefocus l")
                time.sleep(0.6)
                if self.active() != wid:
                    self.bug(way, f"hyprmac focus is on {self.active()}, not {wid} ({self.kind_of(c)})", "FOCUS")
            watch.terminate()
            watch.wait()
            seen = [tuple(map(int, line.split())) for line in (self.work / "focus.txt").read_text().splitlines()]
            for name, hit in (("app in front", lambda f, w, c: f[1] == c["pid"]), ("window has the keyboard", lambda f, w, c: f[2] == w)):
                times = {}
                for i, (t, wid, c) in enumerate(sent):
                    # Hovering changes focus while the cursor is still on its way.
                    start, end = t - (300_000_000 if way == "mouse" else 0), sent[i + 1][0] - 300_000_000 if i < 19 else t + 10**9
                    held = [f for f in seen if f[0] < end]
                    since = None
                    for f in reversed(held):
                        if not hit(f, wid, c):
                            break
                        since = f[0]
                    if since is None:
                        self.bug(way, f"{name}: {held[-1][1:]} instead of {self.kind_of(c)} {wid}", "FOCUS")
                    else:
                        times.setdefault(self.kind_of(c), []).append((max(since, start) - t) / 1e6)
                for kind, ms in times.items():
                    print(f"  {way}, {name}, to {kind}: median {statistics.median(ms):.0f} ms, worst {max(ms):.0f} ms, {len(ms)} of 10", flush=True)
        self.ask("keyword input:follow_mouse 0")
        subprocess.run([INPUT, "move", *home])

    def hover(self, rect):
        subprocess.run([INPUT, "move", str(rect[0] + rect[2] / 2), str(rect[1] + rect[3] / 2)], check=True)

    def dialogs(self):
        """Tabs, sheets and panels must not become tiles or move the tiles."""
        for kind, key, what in (("textedit", "s", "save sheet"), ("textedit", "o", "open panel"),
                                ("brave", "t", "new tab"), ("terminal", "t", "new tab"), ("ghostty", "t", "new tab")):
            if kind not in self.pids:
                continue
            while others():
                time.sleep(0.5)
            wid = next(w for w, c in self.clients().items() if self.kind_of(c) == kind)
            self.do(f"focuswindow address:0x{wid:x}")
            time.sleep(0.5)
            before, active = self.clients(), self.active()
            if not self.shortcut(kind, key):
                self.bug(what, f"{kind}: no menu item for Command+{key.upper()}", "SKIPPED")
                continue
            time.sleep(1.5)
            after, real = self.clients(), bounds(list(self.pids.values()))
            seen = [(c["rect"], "floating" if c["floating"] else "tiled") for w, c in after.items() if w not in before]
            gone = [w for w in before if w not in after]
            moved = [(w, before[w]["rect"], after[w]["rect"]) for w in before if w in after and far(before[w]["rect"], after[w]["rect"]) > TOL]
            if "tab" not in what and any(state == "tiled" for _, state in seen):
                self.bug(what, f"{kind}: it became a tile at {seen}")
            noise = " (disturbed, ignore this)" if shaken() else ""
            print(f"  {what} in {kind}: new windows {seen}, gone {gone}, moved {moved}, focus {active} -> {self.active()}{noise}", flush=True)
            if not noise:
                self.check(what, after, real)
                self.check_focus(what)
            # Escape through the Cancel button of the front window, or close the extra tab.
            if "tab" in what:
                self.shortcut(kind, "w")
            else:
                subprocess.run([AX, "cancel", str(self.pids[kind])])
            time.sleep(1.2)
            if shaken():
                self.disturbed += 1
                continue
            back = self.clients()
            if set(back) != set(before):
                self.bug(what, f"{kind}: windows {sorted(before)} became {sorted(back)} after closing it")
            self.check(what + " closed", back, bounds(list(self.pids.values())))

    def shortcut(self, kind, key):
        pid = str(self.pids[kind])
        return any(subprocess.run([AX, "press", pid, k]).returncode == 0 for k in (key.upper(), key))

    def run(self):
        kinds = GROUPS[self.name]
        self.mode = "-"
        (self.work / "heavy.html").write_text(PAGE)
        (self.work / "long.txt").write_text("The quick brown fox jumps over the lazy dog. " * 4000)
        fill = self.work / "fill.command"
        fill.write_text("#!/bin/sh\ni=0; while [ $i -lt 120 ]; do printf '\\033[3%dm%s\\033[0m\\n' $((i % 7 + 1)) "
                        "'The quick brown fox jumps over the lazy dog, again and again.'; i=$((i+1)); done\nexec sleep 600\n")
        fill.chmod(0o755)
        for kind in dict.fromkeys(kinds):
            self.app(kind)
        time.sleep(2.5)
        self.start_daemon()
        for i, kind in enumerate(kinds):
            if kind in kinds[:i]:
                self.app(kind)
                time.sleep(1.2)
        time.sleep(1.5)
        got = self.clients()
        print(f"  windows: {[(self.kind_of(c), c['rect'], 'floating' if c['floating'] else 'tiled') for c in got.values()]}", flush=True)
        for kind, pid in self.pids.items():
            if kind != "testwin":
                print(f"  {kind} {pid}: {subprocess.check_output([AX, 'windows', str(pid)], text=True).strip()}", flush=True)
        if len(got) != len(kinds):
            self.bug("start", f"{len(got)} managed windows, expected {len(kinds)}")
        for mode in MODES * ROUNDS:
            self.run_mode(mode, kinds)
        if OUT:
            Path(OUT, f"{self.name}-{os.getpid()}.json").write_text(json.dumps({"rows": self.rows, "bugs": [[*k, v] for k, v in self.bugs.items()]}))

    def close(self):
        if self.watch and self.watch.poll() is None:
            self.watch.kill()
        if self.daemon:
            try:
                self.ask("kill")
                self.daemon.wait(3)
            except (OSError, subprocess.TimeoutExpired):
                self.daemon.kill()
        pids = self.app_pids()
        for pid in self.pids.values():
            if alive(pid):
                os.kill(pid, signal.SIGTERM)
        end = time.time() + 4
        while any(map(alive, pids)) and time.time() < end:
            for p in self.procs:
                p.poll()
            time.sleep(0.05)
        for pid in filter(alive, pids):
            os.kill(pid, signal.SIGKILL)


def report(rows):
    """One line per app and scenario: medians, and the worst case where it matters."""
    print(f"  {'live':5} {'scenario':11} {'app':8} {'pos/s':>5} {'size/s':>6} {'sizes':>5} {'gap':>5} {'worst':>5} {'lag':>5} {'settle':>6} {'worst':>6} {'back':>5} {'late':>4}")
    med = lambda xs: statistics.median(xs) if xs else float("nan")
    keys = dict.fromkeys((r["mode"], r["scenario"], r["app"]) for r in rows if r["app"] != "*")
    for mode, scenario, app in keys:
        g = [r for r in rows if (r["mode"], r["scenario"], r["app"]) == (mode, scenario, app)]
        v = lambda k: [r[k] for r in g if r[k] is not None]
        print(f"  {mode:5} {scenario:11} {app:8} {med(v('pos_rate')):5.0f} {med(v('size_rate')):6.0f} {med(v('sizes')):5.0f} {med(v('gap')):5.0f} "
              f"{max(v('gap')):5.0f} {med(v('lag')):5.0f} {med(v('settle')):6.0f} {max(v('settle')):6.0f} {max(v('back')):5.0f} {sum(v('late')):4}")
    print(f"  {'live':5} {'scenario':11} {'overlap':>7} {'for ms':>6} {'fps':>5} {'dropped':>7} {'worst ms':>8} {'tick p99 us':>11} {'daemon cpu':>10} {'app cpu ms':>10}")
    for mode, scenario in dict.fromkeys((r["mode"], r["scenario"]) for r in rows):
        g = [r for r in rows if (r["mode"], r["scenario"], r["app"]) == (mode, scenario, "*")]
        p = [r["pacing"] for r in g]
        print(f"  {mode:5} {scenario:11} {max(r['overlap'] for r in g):7.0f} {max(r['covered'] for r in g):6.0f} {med([x['fps'] for x in p]):5.1f} {sum(x['dropped_frames'] for x in p):7} "
              f"{max(x['worst_interval_ns'] for x in p) / 1e6:8.0f} {max(r['frame_time']['p99_ns'] for r in g) / 1e3:11.0f} "
              f"{med([r['daemon_cpu'] for r in g]) * 1000:7.0f} ms {med([r['app_cpu'] for r in g]) * 1000:10.0f}")


def inside(name):
    """One group, already running under aero-off."""
    while others():
        time.sleep(1)
    # A socket path has a 104 byte limit, so the folder name stays short.
    work = Path(tempfile.mkdtemp(prefix="hmra."))
    g = Group(name, work)
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    print(f"== {name}", flush=True)
    try:
        g.run()
    except Exception as e:
        print(f"  ERROR  {type(e).__name__}: {e}", flush=True)
        return 1
    finally:
        g.close()
        if g.rows:
            report(g.rows)
        for kind, mode in sorted({k[:2] for k in g.bugs}):
            hits = {k[2]: v for k, v in g.bugs.items() if k[:2] == (kind, mode)}
            print(f"  {kind:8} live_resize={mode:5} in {', '.join(f'{n} ({len(v)})' for n, v in hits.items())}. First: {next(iter(hits.values()))[0]}")
        if g.disturbed:
            print(f"  {g.disturbed} measurements left out: another live test or AeroSpace was active.")
        shutil.rmtree(work, ignore_errors=True)
    return 0


def main():
    names = sys.argv[1:] or list(GROUPS)
    if names[0] == "--inside":
        return inside(names[1])
    unknown = [n for n in names if n not in GROUPS]
    if unknown:
        print(f"Unknown group: {', '.join(unknown)}. Groups: {', '.join(GROUPS)}", file=sys.stderr)
        return 2
    subprocess.run([ROOT / "tools/build.sh"], check=True)
    subprocess.run(["xcrun", "clang", "-O2", "-fobjc-arc", "-Wall", "-framework", "AppKit", ROOT / "scripts/realapps.m", "-o", AX], check=True)
    subprocess.run(["xcrun", "clang", "-O2", "-fobjc-arc", "-framework", "AppKit", ROOT / "tools/testwin/testwin.m", "-o", TESTWIN], check=True)
    aero = AERO_OFF if AERO_OFF.exists() else ROOT / "scripts/aero-off"
    status = 0
    for name in names:
        # One turn per group, so other live tests get the screen in between.
        status |= subprocess.run([aero, sys.executable, __file__, "--inside", name]).returncode
    return status


if __name__ == "__main__":
    sys.exit(main())
