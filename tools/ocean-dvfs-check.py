#!/usr/bin/env python3
"""Check a GPU DVFS run (xnu patches 2087-2089) in a USB live log.

    tools/ocean-dvfs-check.py LOG [LOG ...] [--tol PCT] [--warn-c C] [--max-c C]

Reads the "OCEAN GPUFREQ:" and "OCEAN RPM:" lines and prints a compact
PASS / WARN / FAIL report per log. The mode comes from what the kernel
printed (the boot-args line is often cut by interleaved USB output):

  sweep  (oceangpufreq=2)    every step's self-test and triangle ok, each
                             level's "measured" within --tol % (default 1)
                             of the table, every RPM vote ACKed, the GPLL3
                             first-use /2 checks ok, "sweep done"
  hold   (oceangpufreq=3NN)  the hold check ok, measured within --tol, the
                             level kept (or capped only by a thermal line)
  gov    (oceangpufreq=4)    "gov: on", level changes / wakes / slumbers
                             with result 0, never faster than the cap,
                             the 10 s summaries, thermal events
  probe  (oceangpufreq=1)    the two probe lines

For every mode: no NACK, no "no ACK", no "refused" / "FAILED" / "did NOT
lock" / "WRONG" / "stopped" line, nothing above the stock DT ceiling
(725 MHz, CX 0x180, GPLL3 VCO 2000 MHz), no level change whose CX vote is
below the table's need, TSENS 15 below --warn-c (90 C: WARN) and --max-c
(95 C: FAIL). GPU recoveries / hangs during the run are a WARN.
Exit status: 0 all PASS (WARNs allowed), 1 any FAIL, 2 no DVFS lines.
"""
import argparse
import re
import sys

# the kernel's table (ocean_gpu.c OG_LEVELS): Hz, CX need (before the NOM floor)
LVL_HZ = [725000000, 650000000, 560000000, 510000000, 400000000, 320000000, 200000000, 133333333, 19200000]
LVL_CX = [0x180, 0x180, 0x140, 0x100, 0x0c0, 0x080, 0x040, 0x040, 0x040]
CX_FLOOR, CX_MAX, MAX_HZ, MAX_VCO_MHZ = 0x100, 0x180, 725000000, 2000

N = r"(-?\d+)"
H = r"(0x[0-9a-f]+|0)"
RX = {
    "fastest": re.compile(r"OCEAN GPUFREQ: fastest level (\d+) \((\d+) MHz\)"),
    "level": re.compile(r"OCEAN GPUFREQ: level (\d+) -> (\d+): (\d+)\.(\d+) MHz cfg " + H +
                        r" \((?:rcg|clock) " + N + r" us\) cx " + H + r" acc (\d) \(reg " + H +
                        r"\) bimc (\d+) kHz \((\d+) us total\)"),
    "measured": re.compile(r"OCEAN GPUFREQ: measured (\d+)\.(\d+) MHz at level (\d+) \(table (\d+)\.(\d+)"),
    "step": re.compile(r"OCEAN GPUFREQ: (sweep (\d+)(?:/(\d+))?(?: \(votes only\))?|hold) level (\d+) "
                       r"\((\d+)\.(\d+) MHz\): self-test (\S+), triangle (\S+) \((\d+) orange\), (\d+) submits "
                       r"(\d+) us each \(min (\d+) max (\d+)\), tsens15 " + N + r"\.(\d) C"),
    "sweep_hdr": re.compile(r"OCEAN GPUFREQ: sweep: RPM votes at 19\.2 MHz, then levels (.*?) \("),
    "sweep_done": re.compile(r"OCEAN GPUFREQ: sweep done: ([\d.]+)-(\d+) MHz all passed"),
    "holding": re.compile(r"OCEAN GPUFREQ: holding level (\d+) for user space"),
    "hold_tick": re.compile(r"OCEAN GPUFREQ: hold level (\d+): tsens15 " + N + r"\.(\d) C( \(not valid\))?"
                            r"(?:, cap (\d+))?"),
    "gpll3": re.compile(r"OCEAN GPUFREQ: gpll3 -> (\d+) MHz \(VCO (\d+)\): L " + H + r" .*?"
                        r"(locked|did NOT lock): calibration " + N + r" us, update " + N + r" us, lock " + N),
    "gpll3_chk": re.compile(r"OCEAN GPUFREQ: gpll3 check for level (\d+): RCG /2 measured (\d+)\.(\d+) MHz, want "
                            r"(\d+)\.(\d+) \(\+-3 %\): (ok|WRONG)"),
    "gov_on": re.compile(r"OCEAN GPUFREQ: gov: on: levels (\d+)-(\d+)"),
    "gov": re.compile(r"OCEAN GPUFREQ: gov: load (\d+)% \(busy (\d+) of (\d+) us, (\d+) submits\) level (\d+) -> "
                      r"(\d+)(.*?): (\d+) MHz \(cap (\d+), " + N + r"\.(\d) C\): " + N),
    "wake": re.compile(r"OCEAN GPUFREQ: idle: wake to level (\d+) \((\d+) MHz\) in (\d+) us: " + N),
    "slumber": re.compile(r"OCEAN GPUFREQ: idle: soft slumber after (\d+) ms: level (\d+) -> (\d+) .*?: " + N),
    "summary": re.compile(r"OCEAN GPUFREQ: gov: 10 s: ms at 725 (\d+), 650 (\d+), 560 (\d+), 510 (\d+), 400 (\d+), "
                          r"320 (\d+), 200 (\d+), 133 (\d+), 19\.2 (\d+); (\d+) changes \((\d+) lines not logged\), "
                          r"(\d+) wakes, (\d+) slumbers; level (\d+)( \(asleep\))?, cap (\d+) \(([^)]*)\), "
                          r"tsens15 " + N + r"\.(\d) C( \(not valid\))?"),
    "therm_cap": re.compile(r"OCEAN GPUFREQ: thermal: tsens15 " + N + r"\.(\d) C: cap level (\d+) -> (\d+)"),
    "therm_lvl": re.compile(r"OCEAN GPUFREQ: thermal: level (\d+) -> (\d+) \(asked (\d+), cap (\d+)\): " + N),
    "therm_bad": re.compile(r"OCEAN GPUFREQ: thermal: TSENS 15 not valid"),
    "probe": re.compile(r"OCEAN GPUFREQ: probe: "),
    "rpm_cx": re.compile(r"OCEAN RPM: cx (?:vlvl " + H + r"|swen 1) (ack|NACK) \((\d+) us\)"),
    "rpm_bimc": re.compile(r"OCEAN RPM: bimc client (\d+) ab (\d+) ib (\d+): bw (\d+) (ack|NACK|unchanged) "
                           r"\((\d+) us\), clk2 (\d+) kHz (ack|NACK|unchanged|not sent)"),
    "tsens_any": re.compile(r"tsens15 (?:0x[0-9a-f]+ = )?" + N + r"\.(\d) C(?! \(not valid)"),
    "recovery": re.compile(r"OCEAN GPU: (recovery \d+ \([^)]*\)|M4 submit \d+ .*?(?:timed out|failed with an error"
                           r" interrupt))"),
}
# a line that is always bad in a DVFS run (GPUFREQ / RPM lines only)
BAD = re.compile(r"NACK|no ACK|refused|FAILED|did NOT lock|WRONG|stopped|not understood|mapping failed|"
                 r"not switched|did not|no thread call|off the table|GPLL3 failed|not started|no room|"
                 r"failed its check|busy counter did not move")
BENIGN_BAD = re.compile(r"(ack|unchanged) \(\d+ us\), clk2 \d+ kHz (ack|unchanged)")


def mhz(a, b):
    return int(a) + int(b) / 1000.0


def dc(a, b):
    v = abs(int(a)) + int(b) / 10.0
    return -v if a.startswith("-") else v


class Report:
    def __init__(self):
        self.rows = []

    def add(self, status, what, detail=""):
        self.rows.append((status, what, detail))

    def ok(self, cond, what, good, bad, warn=False):
        self.add("PASS" if cond else ("WARN" if warn else "FAIL"), what, good if cond else bad)

    @property
    def verdict(self):
        s = {r[0] for r in self.rows}
        return "FAIL" if "FAIL" in s else "PASS"


def check(path, args):
    with open(path, "r", errors="replace") as f:
        lines = f.read().splitlines()
    rep = Report()
    ev = {k: [] for k in RX}
    bad, unparsed, temps = [], 0, []
    for no, line in enumerate(lines, 1):
        is_dvfs = "OCEAN GPUFREQ:" in line or "OCEAN RPM:" in line
        hit = False
        for k, rx in RX.items():
            for m in rx.finditer(line):
                ev[k].append((no, m))
                hit = hit or k not in ("tsens_any", "recovery")
        if is_dvfs:
            if BAD.search(line) and not BENIGN_BAD.search(line):
                bad.append((no, line.strip()))
            if not hit and "OCEAN RPM:" not in line:
                unparsed += 1
        if is_dvfs:
            for _, m in [(no, m) for m in RX["tsens_any"].finditer(line)]:
                temps.append((dc(m.group(1), m.group(2)), no))
    for no, m in ev["gov"]:
        t = dc(m.group(10), m.group(11))
        if t != 0.0:
            temps.append((t, no))

    n_dvfs = sum(1 for l in lines if "OCEAN GPUFREQ:" in l)
    if n_dvfs == 0:
        print(f"{path}: no OCEAN GPUFREQ lines (oceangpufreq absent or 0: DVFS off)")
        return 2

    mode = ("gov" if ev["gov_on"] or any("gov: not started" in l for _, l in bad) else
            "sweep" if ev["sweep_hdr"] else
            "hold" if ev["holding"] or ev["hold_tick"] or any("hold level" in l for _, l in bad) else
            "probe" if ev["probe"] else "unknown")
    cap = int(ev["fastest"][0][1].group(1)) if ev["fastest"] else None
    capstr = f"cap level {cap} ({LVL_HZ[cap] // 1000000} MHz)" if cap is not None else "cap not printed (2087: 4)"
    print(f"== {path}")
    print(f"   mode {mode}, {capstr}, {n_dvfs} GPUFREQ lines"
          + (f", {unparsed} not parsed" if unparsed else ""))
    if cap is None:
        cap = 4

    # ---- the ceiling and the votes, every mode ----
    over = []
    for no, m in ev["level"]:
        o, n, f, cx = int(m.group(1)), int(m.group(2)), mhz(m.group(3), m.group(4)), int(m.group(7), 16)
        if f * 1e6 > MAX_HZ + 1 or cx > CX_MAX:
            over.append(f"line {no}: {f:.3f} MHz cx {cx:#x}")
        if n < len(LVL_HZ):
            if abs(f * 1e6 - LVL_HZ[n]) > 2000:
                over.append(f"line {no}: level {n} at {f:.3f} MHz, table {LVL_HZ[n] / 1e6:.3f}")
            if cx < max(LVL_CX[n], CX_FLOOR):
                over.append(f"line {no}: level {n} with cx {cx:#x} < need {max(LVL_CX[n], CX_FLOOR):#x}")
    for no, m in ev["rpm_cx"]:
        if m.group(1) and int(m.group(1), 16) > CX_MAX:
            over.append(f"line {no}: cx vlvl {m.group(1)}")
    for no, m in ev["gpll3"]:
        if int(m.group(1)) * 1000000 > MAX_HZ or int(m.group(2)) > MAX_VCO_MHZ:
            over.append(f"line {no}: gpll3 {m.group(1)} MHz VCO {m.group(2)}")
    for no, m in ev["measured"]:
        if mhz(m.group(1), m.group(2)) * 1e6 > MAX_HZ * (1 + args.tol / 100):
            over.append(f"line {no}: measured {mhz(m.group(1), m.group(2)):.3f} MHz")
    for no, m in ev["gov"]:
        if int(m.group(6)) < int(m.group(9)):
            over.append(f"line {no}: gov level {m.group(6)} faster than cap {m.group(9)}")
    rep.ok(not over, "ceiling", f"<= 725 MHz, CX <= 0x180, each level's CX >= its need ({len(ev['level'])} changes)",
           "; ".join(over[:4]) + (f" (+{len(over) - 4})" if len(over) > 4 else ""))

    acks = sum(1 for _, m in ev["rpm_cx"] if m.group(2) == "ack") + \
        sum(1 for _, m in ev["rpm_bimc"] if m.group(5) != "NACK" and m.group(8) not in ("NACK", "not sent"))
    rep.ok(not bad, "no failure lines", f"{acks} RPM votes ACKed / unchanged, nothing refused or NACKed",
           f"{len(bad)}: " + " | ".join(f"{no}: {l[:110]}" for no, l in bad[:3]) +
           (f" (+{len(bad) - 3})" if len(bad) > 3 else ""))

    # measured vs table
    meas = [(no, int(m.group(3)), mhz(m.group(1), m.group(2)), mhz(m.group(4), m.group(5))) for no, m in ev["measured"]]
    if meas:
        off = [(no, l, f, t) for no, l, f, t in meas if abs(f - t) > t * args.tol / 100]
        worst = max(abs(f - t) / t * 100 for _, _, f, t in meas)
        rep.ok(not off, "measured clock", f"{len(meas)} levels within {args.tol:g} % (worst {worst:.3f} %)",
               "; ".join(f"line {no}: level {l} {f:.3f} vs {t:.3f}" for no, l, f, t in off[:4]))
    for no, m in ev["gpll3_chk"]:
        rep.ok(m.group(6) == "ok", f"gpll3 /2 check level {m.group(1)}",
               f"{mhz(m.group(2), m.group(3)):.3f} MHz (want {mhz(m.group(4), m.group(5)):.3f})",
               f"line {no}: {mhz(m.group(2), m.group(3)):.3f} MHz, want {mhz(m.group(4), m.group(5)):.3f}")
    locks = [m for _, m in ev["gpll3"]]
    if locks:
        good = [m for m in locks if m.group(4) == "locked"]
        rep.ok(len(good) == len(locks), "gpll3 lock",
               f"{len(good)} locks, worst lock {max(int(m.group(7)) for m in good) if good else '-'} us",
               f"{len(locks) - len(good)} of {len(locks)} did NOT lock")

    # ---- per mode ----
    if mode == "sweep":
        hdr = ev["sweep_hdr"][0][1].group(1)
        steps = ev["step"]
        want = None
        for _, m in steps:
            if m.group(3):
                want = int(m.group(3))
        notok = [(no, m) for no, m in steps if m.group(7) != "ok" or m.group(8) != "ok"]
        got = sorted({int(m.group(2)) for _, m in steps if m.group(2) is not None})
        complete = want is not None and got == list(range(0, want + 1))
        rep.ok(complete and not notok, "sweep steps",
               f"{len(steps)} of {want + 1 if want is not None else '?'} (levels {hdr}): self-test + triangle ok",
               (f"steps seen {got}" if not complete else "") +
               "; ".join(f"line {no}: level {m.group(4)} self-test {m.group(7)} triangle {m.group(8)}"
                         for no, m in notok[:3]))
        exp = [8] + list(range(7, cap - 1, -1)) + list(range(cap + 1, 9))
        seq = [int(m.group(4)) for _, m in steps]
        rep.ok(seq == exp, "sweep order", " ".join(map(str, seq)),
               f"levels {' '.join(map(str, seq))}, expected {' '.join(map(str, exp))}")
        if steps:
            per = ", ".join(f"{int(m.group(4))}:{m.group(11)}us" for _, m in steps)
            rep.add("INFO", "us per triangle submit", per)
        top = int(ev["sweep_done"][0][1].group(2)) if ev["sweep_done"] else None
        rep.ok(top is not None and top == LVL_HZ[cap] // 1000000, "sweep done",
               f"19.2-{top} MHz all passed, back at 19.2", "missing (sweep did not finish)" if top is None else
               f"top {top} MHz, cap {LVL_HZ[cap] // 1000000}")
        if cap < 4:
            need = set(range(cap, 4))
            seen = {int(m.group(1)) for _, m in ev["gpll3_chk"] if m.group(6) == "ok"}
            rep.ok(need <= seen, "gpll3 levels checked", f"levels {sorted(need)} passed /2",
                   f"missing /2 check for {sorted(need - seen)}")
    elif mode == "hold":
        hs = [m for _, m in ev["step"] if m.group(1) == "hold"]
        lvl = int(ev["holding"][0][1].group(1)) if ev["holding"] else (int(hs[0].group(4)) if hs else None)
        rep.ok(bool(hs) and hs[0].group(7) == "ok" and hs[0].group(8) == "ok" and bool(ev["holding"]),
               "hold check", f"level {lvl}: self-test ok, triangle ok, {hs[0].group(11) if hs else '?'} us/submit",
               "hold check missing or failed")
        ticks = ev["hold_tick"]
        moved = [(no, m) for no, m in ticks if lvl is not None and int(m.group(1)) != lvl]
        therm = len(ev["therm_cap"]) + len(ev["therm_lvl"])
        rep.ok(not moved or therm > 0, "level kept",
               f"{len(ticks)} temperature lines at level {lvl}" + (f", {therm} thermal steps" if therm else ""),
               f"level changed without a thermal line: line {moved[0][0] if moved else '?'}")
    elif mode == "gov":
        on = ev["gov_on"]
        rep.ok(bool(on), "governor on", f"levels {on[0][1].group(1)}-{on[0][1].group(2)}" if on else "",
               "no 'gov: on' line")
        gov, wk, sl = ev["gov"], ev["wake"], ev["slumber"]
        gerr = [(no, m) for no, m in gov if int(m.group(12)) != 0]
        werr = [(no, m) for no, m in wk if int(m.group(4)) != 0 or int(m.group(1)) < cap]
        serr = [(no, m) for no, m in sl if int(m.group(4)) != 0 or int(m.group(3)) != 8]
        ups = sum(1 for _, m in gov if int(m.group(6)) < int(m.group(5)))
        rep.ok(not gerr, "gov level changes", f"{len(gov)} logged ({ups} up, {len(gov) - ups} down), all 0",
               f"{len(gerr)} failed, first line {gerr[0][0] if gerr else ''}")
        wus = [int(m.group(3)) for _, m in wk]
        rep.ok(not werr, "wakes", f"{len(wk)} logged" + (f", worst {max(wus)} us" if wus else ""),
               f"{len(werr)} failed / below the cap, first line {werr[0][0] if werr else ''}")
        rep.ok(not serr, "slumbers", f"{len(sl)} logged, all to 19.2 MHz",
               f"{len(serr)} failed, first line {serr[0][0] if serr else ''}")
        sums = ev["summary"]
        if sums:
            tot = [0] * 9
            ch = wks = sls = quiet = 0
            for _, m in sums:
                for i in range(9):
                    tot[i] += int(m.group(1 + i))
                ch += int(m.group(10))
                quiet += int(m.group(11))
                wks += int(m.group(12))
                sls += int(m.group(13))
            names = ["725", "650", "560", "510", "400", "320", "200", "133", "19.2"]
            allms = sum(tot) or 1
            dist = ", ".join(f"{names[i]} {tot[i] * 100 / allms:.0f}%" for i in range(9) if tot[i])
            rep.add("PASS", "10 s summaries", f"{len(sums)}: {ch} changes ({quiet} not logged), {wks} wakes, "
                    f"{sls} slumbers; time {dist}")
        else:
            rep.add("WARN", "10 s summaries", "none (the thermal tick starts at the first wake: no submit yet?)")
    elif mode == "probe":
        rep.ok(len(ev["probe"]) >= 1, "probe", "probe lines present", "no probe line")
    else:
        rep.add("WARN", "mode", "no sweep / hold / governor / probe line found")

    # ---- thermal, every mode ----
    tc, tl = ev["therm_cap"], ev["therm_lvl"]
    if tc or tl or ev["therm_bad"]:
        terr = [(no, m) for no, m in tl if int(m.group(5)) != 0]
        rep.ok(not terr, "thermal events", f"{len(tc)} cap steps, {len(tl)} level moves"
               + (f", {len(ev['therm_bad'])} TSENS invalid" if ev["therm_bad"] else ""),
               f"{len(terr)} thermal moves failed, first line {terr[0][0] if terr else ''}")
    if temps:
        hi, hno = max(temps)
        lo = min(t for t, _ in temps)
        st = "PASS" if hi < args.warn_c else "WARN" if hi < args.max_c else "FAIL"
        rep.add(st, "TSENS 15", f"{lo:.1f}-{hi:.1f} C over {len(temps)} readings (max at line {hno})")
    else:
        rep.add("WARN", "TSENS 15", "no temperature reading")
    rec = ev["recovery"]
    rep.ok(not rec, "GPU hangs", "no recovery / timeout", f"{len(rec)}: line {rec[0][0] if rec else ''} "
           f"{rec[0][1].group(1)[:60] if rec else ''}", warn=True)

    w = max(len(r[1]) for r in rep.rows)
    for st, what, detail in rep.rows:
        print(f"   {st:4}  {what:<{w}}  {detail}")
    print(f"   => {rep.verdict}")
    return 0 if rep.verdict == "PASS" else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("logs", nargs="+")
    ap.add_argument("--tol", type=float, default=1.0, help="measured vs table, percent (default 1)")
    ap.add_argument("--warn-c", type=float, default=90.0, help="TSENS 15 WARN at or above (default 90)")
    ap.add_argument("--max-c", type=float, default=95.0, help="TSENS 15 FAIL at or above (default 95)")
    args = ap.parse_args()
    rc = 0
    for p in args.logs:
        rc = max(rc, check(p, args))
    sys.exit(rc)


if __name__ == "__main__":
    main()
