#!/usr/bin/env python3
"""Per-step frame budget from a USB live log and a tools/ocean-ui.py run report.

    tools/ocean-frame-budget.py LOG [--report REPORT] [--md] [--fixed-frac F[,F...]] [--swapend none]
    tools/ocean-frame-budget.py --compare LOG:REPORT:MHZ --compare LOG:REPORT:MHZ [...] [--md]

LOG is a device-info/logs/live-*.txt; REPORT the report.txt of the ocean-ui
run that played during it (device-info/ui-runs/<time>/report.txt). The report
maps each step to its OCEAN INPUT numbers; a step's log window runs from the
first input of the step to the first input of the next one (a step without
inputs, such as "lock screen", gets the window before the next step's first
input, starting at the first OceanMetal frame line). Without --report every
input starts a window of its own.

Per window it sums the lines this project logs (docs/m9-bringup.md section 6):
- oceanmetal "frames:" lines (tools/oceanmetal/cmdbuf.c fl_emit), weighted by
  their frame counts. Failed command buffers ("errors") submit nothing and count
  ~0.1 ms of GPU time, so GPU and submit time are given per completed frame:
  (avg * N - 0.1 * errors) / (N - errors). Encode is per frame including the
  failed ones (they paid the encode).
- kernel "SWEET FPS:" lines (swaps per second, late frames, longest gap, how
  long after the vsync tick the frame came) and "OCEAN FB: ... frames by CPU
  copy" lines (present latency, the CPU copy, SwapEnd time).
- failure counters: command buffer / stream full, texture table, completed
  handlers dropped, GPU handle exhaustion (ENOSPC), fc-miss.

Then a budget: the render thread per frame (encode + submit ioctl + the share
of blocking commitAndWaitUntilSubmitted waits + SwapEnd from the nearest OCEAN
FB line), the GPU per frame and the present path per frame (CPU copy + ~1 ms
cache invalidate), each against 16.67 ms. "bound" is the largest; "vsync fps"
is 60 / ceil(bound / 16.67), what CA's display-link frame clock can reach if the
stages overlap (asynchronous submit, present on completion, xnu 2102).

--fixed-frac F prints the GPU time per completed frame at each stock DVFS level
for a model T(f) = T400 * (F + (1 - F) * 400 / f): F is the share of the time at
400 MHz that does not scale with the core clock (memory traffic in sysmem
bypass mode, completion latency, the post-GPU invalidate). ca-swap (boot 92:
4.3 ms at 400 MHz, 19.1 ms at 19.2 MHz) fits F = 0.83; the per-screen F comes
from holding levels 4, 5 and 6 (docs/60fps-plan.md section 4).

Read-only; standard library only.
"""

import argparse
import math
import re
import sys

PERIOD = 1000.0 / 60.0
FAILED_GPU_MS = 0.1
LEVELS = [(725, 0), (650, 1), (560, 2), (510, 3), (400, 4), (320, 5), (216, 6), (133.3, 7)]

RE_INPUT = re.compile(r"OCEAN INPUT: #(\d+)")
RE_FRAMES = re.compile(
    r"oceanmetal\[\d+ backboardd\]: frames: (\d+) in (\d+) s \([\d.]+ fps\); GPU avg ([\d.]+) max ([\d.]+) ms; "
    r"encode avg ([\d.]+) max ([\d.]+) ms; submit ioctl avg ([\d.]+) ms; draws/frame (\d+); "
    r"wait avg ([\d.]+) max ([\d.]+) ms \((\d+) waits\); fallback draws (\d+); errors (\d+)")
RE_SWEET = re.compile(r"SWEET FPS: (\d+) frames in (\d+) ms, longest gap (\d+) ms, (\d+) late; .*came (\d+) us after the tick")
RE_FB = re.compile(r"OCEAN FB: (\d+) frames by (CPU|GPU) copy: present latency avg (\d+) max (\d+) us.*?copy avg (\d+) max (\d+) us"
                   r".*?SwapEnd avg (\d+) us")
COUNTERS = [
    ("cb full", re.compile(r"command buffer will fail: command (buffer|stream) full")),
    ("tex table", re.compile(r"command buffer will fail: no memory for the texture table")),
    ("handlers dropped", re.compile(r"addCompletedHandler/addScheduledHandler: more than 16: dropped")),
    ("ENOSPC", re.compile(r"OGPU_ALLOC failed .*ENOSPC")),
    ("fc-miss", re.compile(r"oceanmetal\[\d+ backboardd\]: fc-miss:")),
]
RE_STEP = re.compile(r"^== (\d+) (.+)$")
RE_RSTEP_INPUT = re.compile(r"OCEAN INPUT: #(\d+)")


def read_report(path):
    """[(name, [input numbers])] in report order"""
    steps = []
    with open(path, errors="replace") as f:
        for line in f:
            m = RE_STEP.match(line.rstrip("\n"))
            if m:
                steps.append(("%s %s" % (m.group(1), m.group(2)), []))
                continue
            m = RE_RSTEP_INPUT.search(line)
            if m and steps:
                n = int(m.group(1))
                if n not in steps[-1][1]:
                    steps[-1][1].append(n)
    return steps


class Window:
    def __init__(self, name):
        self.name = name
        self.fr = []
        self.sw = []
        self.fb = []
        self.cnt = {k: 0 for k, _ in COUNTERS}

    def frames(self):
        n = sum(x["n"] for x in self.fr)
        e = sum(x["err"] for x in self.fr)
        return n, e

    def stats(self):
        n, e = self.frames()
        ok = n - e
        s = {"n": n, "err": e, "ok": ok, "secs": sum(x["secs"] for x in self.fr)}
        if n:
            s["enc"] = sum(x["enc"] * x["n"] for x in self.fr) / n
            s["enc_max"] = max(x["enc_max"] for x in self.fr)
            s["draws"] = sum(x["draws"] * x["n"] for x in self.fr) / n
            nw = sum(x["nwait"] for x in self.fr)
            s["nwait"] = nw
            s["wait"] = sum(x["wait"] * x["nwait"] for x in self.fr) / nw if nw else 0.0
            s["wait_share"] = sum(x["wait"] * x["nwait"] for x in self.fr) / n
            s["fallback"] = sum(x["fb"] for x in self.fr)
        if ok > 0:
            s["gpu"] = max(0.0, (sum(x["gpu"] * x["n"] for x in self.fr) - FAILED_GPU_MS * e) / ok)
            s["gpu_max"] = max(x["gpu_max"] for x in self.fr)
            s["sub"] = sum(x["sub"] * x["n"] for x in self.fr) / ok
        if self.sw:
            fr = sum(x[0] for x in self.sw)
            ms = sum(x[1] for x in self.sw)
            s["swaps_fps"] = fr * 1000.0 / ms if ms else 0
            s["late_pct"] = 100.0 * sum(x[3] for x in self.sw) / fr if fr else 0
            s["gap_max"] = max(x[2] for x in self.sw)
            s["after_tick"] = sum(x[4] for x in self.sw) / len(self.sw) / 1000.0
        return s


def parse(log, steps):
    wins = []
    first_input = {}
    if steps:
        for i, (name, ins) in enumerate(steps):
            for n in ins:
                first_input.setdefault(n, i)
        wins = [Window(name) for name, _ in steps]
    cur = None
    started = False
    fbs = []        # (line index, dict) for the SwapEnd / copy numbers
    with open(log, "rb") as f:
        for raw in f:
            line = raw.decode("utf-8", "replace")
            m = RE_INPUT.search(line)
            if m:
                n = int(m.group(1))
                if steps:
                    i = first_input.get(n)
                    if i is not None and (cur is None or i > cur):
                        cur = i
                else:
                    wins.append(Window("input #%d" % n))
                    cur = len(wins) - 1
            m = RE_FRAMES.search(line)
            if m:
                if not started and steps and cur is None:
                    # frames before the first input: the first step without inputs, if any
                    pre = [i for i, (_, ins) in enumerate(steps) if not ins and i < (min(first_input.values()) if first_input else 1)]
                    cur = pre[0] if pre else None
                started = True
                if cur is not None:
                    g = m.groups()
                    wins[cur].fr.append({"n": int(g[0]), "secs": int(g[1]), "gpu": float(g[2]), "gpu_max": float(g[3]),
                                         "enc": float(g[4]), "enc_max": float(g[5]), "sub": float(g[6]),
                                         "draws": int(g[7]), "wait": float(g[8]), "wait_max": float(g[9]),
                                         "nwait": int(g[10]), "fb": int(g[11]), "err": int(g[12])})
                continue
            if cur is None:
                m = RE_FB.search(line)
                if m:
                    fbs.append(m)
                continue
            m = RE_SWEET.search(line)
            if m:
                wins[cur].sw.append(tuple(int(x) for x in m.groups()))
            m = RE_FB.search(line)
            if m:
                wins[cur].fb.append(m)
                fbs.append(m)
            for k, r in COUNTERS:
                if r.search(line):
                    wins[cur].cnt[k] += 1
    return wins, fbs


def fb_numbers(w, fbs):
    """(copy ms, SwapEnd ms) from the window's own OCEAN FB line, else the boot's average"""
    src = w.fb or fbs
    src = [m for m in src if m.group(2) == "CPU"]
    if not src:
        return None, None
    return (sum(int(m.group(5)) for m in src) / len(src) / 1000.0,
            sum(int(m.group(7)) for m in src) / len(src) / 1000.0)


def fmt(v, d=1):
    return "-" if v is None else ("%.*f" % (d, v))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("log", nargs="?")
    ap.add_argument("--report")
    ap.add_argument("--md", action="store_true", help="markdown tables")
    ap.add_argument("--fixed-frac", default="0.5,0.83", help="GPU model: share of the 400 MHz time that does not scale")
    ap.add_argument("--swapend", choices=("log", "none"), default="log",
                    help="'none' models xnu 2102 (SwapEnd no longer waits for the GPU)")
    ap.add_argument("--compare", action="append", default=[], metavar="LOG:REPORT:MHZ",
                    help="fit GPU time = a + b / f per step over runs at held GPU clocks (oceangpufreq=3NN); "
                         "give two or more, e.g. the 400 MHz run (304) and the 320 / 200 MHz runs (305 / 306)")
    a = ap.parse_args()
    if a.compare:
        return compare(a.compare, a.md)
    if not a.log:
        ap.error("LOG is needed (or --compare)")
    steps = read_report(a.report) if a.report else None
    wins, fbs = parse(a.log, steps)

    sep = " | " if a.md else "  "

    def row(cells):
        if a.md:
            print("| " + " | ".join(str(c) for c in cells) + " |")
        else:
            print(sep.join(str(c) for c in cells))

    hdr = ["step", "frames ok/err", "draws", "encode ms (max)", "submit ms", "GPU ms (max)", "waits n x ms",
           "swaps/s", "late %", "gap max ms", "after tick ms", "failures"]
    row(hdr)
    if a.md:
        row(["---"] * len(hdr))
    budget = []
    for w in wins:
        s = w.stats()
        fails = ", ".join("%s %d" % (k, v) for k, v in w.cnt.items() if v)
        row([w.name, "%d/%d" % (s["ok"], s["err"]) if s["n"] else "-",
             fmt(s.get("draws"), 0), "%s (%s)" % (fmt(s.get("enc")), fmt(s.get("enc_max"), 0)) if s["n"] else "-",
             fmt(s.get("sub"), 2), "%s (%s)" % (fmt(s.get("gpu")), fmt(s.get("gpu_max"), 0)) if s.get("ok") else "-",
             "%d x %s" % (s["nwait"], fmt(s["wait"])) if s["n"] else "-",
             fmt(s.get("swaps_fps")), fmt(s.get("late_pct"), 0), fmt(s.get("gap_max"), 0), fmt(s.get("after_tick")),
             fails or "-"])
        budget.append((w, s))

    print()
    hdr = ["step", "render thread ms", "GPU ms", "present ms", "bound ms", "stage", "vsync fps"]
    row(hdr)
    if a.md:
        row(["---"] * len(hdr))
    for w, s in budget:
        if not s["n"]:
            continue
        copy, swapend = fb_numbers(w, fbs)
        if a.swapend == "none":
            swapend = 0.0
        rt = s["enc"] + s.get("sub", 0) + s["wait_share"] + (swapend or 0)
        gpu = s.get("gpu")
        pres = (copy + 1.0) if copy is not None else None
        stages = [("render thread", rt), ("GPU", gpu), ("present", pres)]
        stages = [(k, v) for k, v in stages if v is not None]
        k, b = max(stages, key=lambda x: x[1])
        note = "" if s["ok"] else " (no frame completed: GPU unknown)"
        row([w.name, "%.1f = enc %.1f + sub %.1f + wait %.1f + SwapEnd %.1f" % (rt, s["enc"], s.get("sub", 0), s["wait_share"], swapend or 0),
             fmt(gpu), fmt(pres), "%.1f" % b, k + note, "%.0f" % (60.0 / max(1, math.ceil(b / PERIOD - 1e-9)))])

    fracs = [float(x) for x in a.fixed_frac.split(",") if x]
    if fracs:
        print()
        hdr = ["step", "GPU @400"] + ["F=%.2f: %s" % (fr, "/".join("%g" % f for f, _ in LEVELS[:4])) for fr in fracs] + \
              ["lowest level <= 14 ms (F=%.2f)" % fr for fr in fracs]
        row(hdr)
        if a.md:
            row(["---"] * len(hdr))
        for w, s in budget:
            g = s.get("gpu")
            if not g:
                continue
            cells = [w.name, "%.1f" % g]
            need = []
            for fr in fracs:
                t = [g * (fr + (1 - fr) * 400.0 / f) for f, _ in LEVELS[:4]]
                cells.append("/".join("%.1f" % x for x in t))
                ok = [f for f, _ in sorted(LEVELS) if g * (fr + (1 - fr) * 400.0 / f) <= 14.0]
                need.append("%g MHz" % ok[0] if ok else "none (>14 at 725)")
            row(cells + need)
    return 0


def compare(specs, md):
    """least-squares fit of GPU ms per completed frame = a + b / f for each step name"""
    per = {}
    order = []
    for spec in specs:
        log, rep, mhz = spec.rsplit(":", 2)
        wins, _ = parse(log, read_report(rep))
        for w in wins:
            s = w.stats()
            if s.get("ok", 0) >= 5 and s.get("gpu"):
                if w.name not in per:
                    per[w.name] = []
                    order.append(w.name)
                per[w.name].append((float(mhz), s["gpu"], s.get("sub", 0.0)))
    hdr = ["step", "points (MHz: GPU ms)", "a ms (fixed)", "b ms*MHz", "F at 400", "T 510/560/650/725", "lowest level <= 14 ms"]
    if md:
        print("| " + " | ".join(hdr) + " |")
        print("| " + " | ".join(["---"] * len(hdr)) + " |")
    else:
        print("  ".join(hdr))
    for name in order:
        pts = per[name]
        if len(set(p[0] for p in pts)) < 2:
            continue
        xs = [1.0 / p[0] for p in pts]
        ys = [p[1] for p in pts]
        mx, my = sum(xs) / len(xs), sum(ys) / len(ys)
        b = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / sum((x - mx) ** 2 for x in xs)
        a0 = my - b * mx
        t = lambda f: a0 + b / f
        ok = [f for f, _ in sorted(LEVELS) if t(f) <= 14.0]
        cells = [name, ", ".join("%g: %.1f" % (p[0], p[1]) for p in sorted(pts)), "%.1f" % a0, "%.0f" % b,
                 "%.2f" % (a0 / t(400.0)), "/".join("%.1f" % t(f) for f in (510, 560, 650, 725)),
                 ("%g MHz" % ok[0]) if ok else "none (>14 at 725)"]
        print(("| " + " | ".join(cells) + " |") if md else "  ".join(cells))
    return 0


if __name__ == "__main__":
    sys.exit(main())
