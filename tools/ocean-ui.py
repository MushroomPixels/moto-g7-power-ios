#!/usr/bin/env python3
"""Drive the phone's UI from the PC: touches and keys over the USB link (xnu patch 2095).

    tools/ocean-ui.py tap X Y [HOLD_MS]
    tools/ocean-ui.py swipe X1 Y1 X2 Y2 [MS [HOLD_MS]]
    tools/ocean-ui.py key power|volup|voldown|home [press|down|up] [HOLD_MS]
    tools/ocean-ui.py shot [OUT.png] [--scale N]
    tools/ocean-ui.py grab [OUT.png] [--count K] [--skip F] [--scale N]
    tools/ocean-ui.py run [SCENARIO] [--out DIR] [--set NAME=VALUE ...] [--dry-run]

Commands go to the phone's UDP command port (192.168.7.2:5141, the one
tools/ocean-screenshot.py and tools/ocean-usblog.sh use) as one datagram
each: "tap X Y [HOLD]", "swipe X1 Y1 X2 Y2 MS [HOLD]", "key NAME down|up".
The kernel answers "OK <seq>" or "ERR <why>" to this socket's port and plays
them on the touch/key HID path; it logs each one as "OCEAN INPUT: #seq ...".
Coordinates are panel pixels, 720x1520, origin top left. "key NAME press"
sends down, waits HOLD_MS (default 120), sends up.

run plays a scenario file (default tools/ocean-ui-default.txt; format in
that file) and writes into DIR (default device-info/ui-runs/<time>/):
NN-step-label.png screenshots and report.txt, which has per step the
commands and answers, the screenshots, and the kernel log lines that
arrived during the step from the newest device-info/logs/live-*.txt
(tools/ocean-usblog.sh must be running): driver frame stats (--stats
REGEX, default OceanMetal frame/stats lines and SWEET FPS), the
OCEAN INPUT lines, and anything that looks like a panic or a crash.

Needs tools/ocean-usblog.sh to have set up 192.168.7.1 on the phone's USB
Ethernet interface. --phone HOST:PORT and --local ADDR change the
addresses (e.g. 127.0.0.1 for a fake phone in tests); --logdir the logs.
"""
import argparse
import glob
import importlib.util
import os
import re
import shlex
import socket
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PANEL_W, PANEL_H = 720, 1520
KEYS = ("power", "volup", "voldown", "home")
# OceanMetal's frame line (tools/oceanmetal/cmdbuf.c, OCEANMETAL_FRAMELOG_S), its guard line, SWEET FPS
DEFAULT_STATS = r"oceanmetal\[[^]]*\]: (guard: )?frames: |OCEANMETAL.*frame stats|SWEET FPS:"
ALERT = (r"\bpanic\(|Kernel trap|Debugger called|^CRASH |\bSIG(ABRT|SEGV|BUS|ILL)\b|EXC_BAD_ACCESS|"
         r"(backboardd|SpringBoard).*\b(exited|terminated|crashed)\b|jetsam.*\bkill")

_shot_mod = None


def shot_module():
    global _shot_mod
    if _shot_mod is None:
        spec = importlib.util.spec_from_file_location("ocean_screenshot", os.path.join(ROOT, "tools", "ocean-screenshot.py"))
        _shot_mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(_shot_mod)
    return _shot_mod


class Phone:
    def __init__(self, phone, local, timeout=2.0, dry=False):
        self.addr = phone
        self.local = local
        self.timeout = timeout
        self.dry = dry
        self.s = None

    def _sock(self):
        if self.s is None:
            self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            self.s.bind((self.local, 0))
        return self.s

    def send(self, cmd):
        """Send one command datagram; returns the phone's answer ("OK n", "ERR ...") or None."""
        if self.dry:
            return "DRY"
        s = self._sock()
        s.settimeout(0)
        try:                    # drop stale answers
            while True:
                s.recvfrom(256)
        except (BlockingIOError, socket.timeout):
            pass
        s.sendto(cmd.encode("ascii"), self.addr)
        # the kernel checks its socket every 100 ms; no resend (it would repeat the input)
        end = time.monotonic() + self.timeout
        while time.monotonic() < end:
            s.settimeout(max(0.01, end - time.monotonic()))
            try:
                d, _ = s.recvfrom(256)
            except socket.timeout:
                break
            if d.startswith(b"OK") or d.startswith(b"ERR"):
                return d.decode("ascii", "replace").strip()
        return None

    def shot(self, out, scale=2):
        if self.dry:
            return "%s: (dry run)" % out
        m = shot_module()
        m.PHONE = self.addr
        m.LOCAL = self.local
        t = time.monotonic()
        w, h, rgb, lost = m.shot(scale)
        m.png(out, w, h, rgb)
        return "%s: %dx%d in %.1f s, %d pieces lost" % (out, w, h, time.monotonic() - t, lost)

    def grab(self, out, count=1, skip=0, scale=2):
        """whole presented frames (xnu patch 2150): OUT, or OUT-00.png ... for COUNT > 1; a line per frame"""
        if self.dry:
            return ["%s: (dry run, grab %d frame(s) after %d)" % (out, count, skip)]
        m = shot_module()
        m.PHONE = self.addr
        m.LOCAL = self.local
        t = time.monotonic()
        frames = m.grab(scale, skip, count)
        base, ext = os.path.splitext(out)
        lines = []
        for k, (w, h, rgb, lost, meta) in enumerate(frames):
            name = out if len(frames) == 1 and count == 1 else "%s-%02d%s" % (base, k, ext)
            m.png(name, w, h, rgb)
            mm = meta or {}
            fl = mm.get("flags", 0)
            lines.append("%s: %dx%d, %d pieces lost, swap %s, +%.1f ms (%.1f ms after its SwapEnd)%s%s" % (
                name, w, h, lost, mm.get("swap", "?"), mm.get("at_us", 0) / 1000.0, mm.get("age_us", 0) / 1000.0,
                " TORN" if fl & 1 else "", " (still screen)" if fl & 2 else ""))
        lines.append("%d of %d frame(s) in %.1f s" % (len(frames), count, time.monotonic() - t))
        return lines


def check_xy(x, y):
    if not (0 <= x < PANEL_W and 0 <= y < PANEL_H):
        raise ValueError("%d,%d is off the %dx%d panel" % (x, y, PANEL_W, PANEL_H))


def input_commands(verb, args):
    """Turn a tap/swipe/key request into (datagram, seconds to wait after it) pairs."""
    a = list(args)
    if verb == "tap":
        if len(a) not in (2, 3):
            raise ValueError("tap X Y [HOLD_MS]")
        x, y = int(a[0]), int(a[1])
        check_xy(x, y)
        hold = int(a[2]) if len(a) > 2 else 80
        if not 10 <= hold <= 5000:
            raise ValueError("tap hold 10..5000 ms")
        cmd = "tap %d %d" % (x, y) + (" %d" % hold if len(a) > 2 else "")
        return [(cmd, hold / 1000 + 0.1)]
    if verb == "swipe":
        if len(a) not in (4, 5, 6):
            raise ValueError("swipe X1 Y1 X2 Y2 [MS [HOLD_MS]]")
        x1, y1, x2, y2 = (int(v) for v in a[:4])
        check_xy(x1, y1)
        check_xy(x2, y2)
        ms = int(a[4]) if len(a) > 4 else 300
        hold = int(a[5]) if len(a) > 5 else 0
        if not 10 <= ms <= 5000 or not 0 <= hold <= 5000:
            raise ValueError("swipe MS 10..5000, HOLD 0..5000")
        cmd = "swipe %d %d %d %d %d" % (x1, y1, x2, y2, ms) + (" %d" % hold if hold else "")
        return [(cmd, (ms + hold) / 1000 + 0.1)]
    if verb == "key":
        if not a or a[0] not in KEYS:
            raise ValueError("key %s [press|down|up] [HOLD_MS]" % "|".join(KEYS))
        what = a[1] if len(a) > 1 else "press"
        if what in ("down", "up"):
            return [("key %s %s" % (a[0], what), 0.05)]
        if what != "press":
            raise ValueError("key NAME press|down|up")
        hold = int(a[2]) if len(a) > 2 else 120
        return [("key %s down" % a[0], hold / 1000), ("key %s up" % a[0], 0.2)]
    raise ValueError("unknown input %r" % verb)


def do_input(phone, verb, args, log=print, wait=True):
    """WAIT False (a scenario line ending in "&"): no wait after the last datagram, so that a
    grab can follow while the kernel still plays the gesture"""
    ok = True
    cmds = input_commands(verb, args)
    for k, (cmd, after) in enumerate(cmds):
        ans = phone.send(cmd)
        log("  > %-34s %s" % (cmd, ans if ans else "no answer"))
        if not ans or ans.startswith("ERR"):
            ok = False
        if not phone.dry and (wait or k < len(cmds) - 1):
            time.sleep(after)     # the kernel plays it in the background: let it finish
    return ok


def nowait(args):
    """(args without a trailing "&", whether it was there)"""
    return (list(args[:-1]), True) if args and args[-1] == "&" else (list(args), False)


class LiveLog:
    """Follows the newest device-info/logs/live-*.txt (tools/ocean-usblog.sh)."""

    def __init__(self, logdir):
        self.logdir = logdir
        self.path = self._newest()
        self.pos = os.path.getsize(self.path) if self.path else 0
        self.held = []          # lines read early (waitlog) that still belong to the step

    def _newest(self):
        files = glob.glob(os.path.join(self.logdir, "live-*.txt"))
        return max(files) if files else None     # live-YYYYmmdd-HHMMSS: the newest boot

    @staticmethod
    def _read(path, pos):
        try:
            with open(path, "rb") as f:
                f.seek(pos)
                data = f.read()
        except OSError:
            return [], pos
        cut = data.rfind(b"\n") + 1        # a partial last line waits for next time
        return data[:cut].decode("utf-8", "replace").splitlines(), pos + cut

    def take(self):
        """Lines added since the last call, and a note if the log file changed (a new boot)."""
        lines, self.held, note = self.held, [], None
        newest = self._newest()
        if newest != self.path:
            if self.path:
                lines += self._read(self.path, self.pos)[0]
            note = "log moved to %s (the phone rebooted?)" % (os.path.basename(newest) if newest else "nothing")
            self.path, self.pos = newest, 0
        if self.path:
            got, self.pos = self._read(self.path, self.pos)
            lines += got
        return lines, note


FPS_RE = re.compile(r"SWEET FPS: (\d+) frames in (\d+) ms")
OM_RE = re.compile(r"oceanmetal\[[^]]*\]: frames: \d+ in [\d.]+ s \(([\d.]+) fps\)(?:; GPU avg ([\d.]+))?")


def summarize(lines, stats_re, show):
    """Report lines for one step's log."""
    out = []
    stats = [l for l in lines if stats_re.search(l)]
    inputs = [l for l in lines if "OCEAN INPUT:" in l]
    alerts = [l for l in lines if ALERT_RE.search(l) and "OCEAN INPUT" not in l]
    fps = [int(m.group(1)) * 1000.0 / max(1, int(m.group(2))) for m in map(FPS_RE.search, lines) if m]
    out.append("  log: %d lines, %d input, %d stats, %d alerts" % (len(lines), len(inputs), len(stats), len(alerts)))
    if fps:
        out.append("  SWEET FPS: %d samples, mean %.1f, min %.1f, max %.1f fps" % (len(fps), sum(fps) / len(fps), min(fps), max(fps)))
    om = [m for m in map(OM_RE.search, lines) if m]
    if om:
        f = [float(m.group(1)) for m in om]
        g = [float(m.group(2)) for m in om if m.group(2)]
        out.append("  OceanMetal: %d frame lines, %.1f fps mean (min %.1f)%s" % (
            len(om), sum(f) / len(f), min(f), ", GPU avg %.2f ms" % (sum(g) / len(g)) if g else ""))
    for l in inputs:
        out.append("    " + l.strip())
    if stats:
        out.append("  stats (last %d of %d):" % (min(show, len(stats)), len(stats)))
        for l in stats[-show:]:
            out.append("    " + l.strip())
    for l in alerts[:10]:
        out.append("  ALERT " + l.strip())
    return out, len(alerts)


ALERT_RE = re.compile(ALERT, re.I | re.M)
VAR_RE = re.compile(r"\$(\w+)|\$\{(\w+)\}")


def parse_scenario(path, overrides):
    """Lines of a scenario file -> list of (lineno, verb, args), after `set` and $VAR expansion."""
    vars_ = dict(overrides)     # --set wins over the file's `set`
    steps = []
    with open(path) as f:
        for n, raw in enumerate(f, 1):
            words = shlex.split(raw, comments=True)
            if not words:
                continue
            if words[0] == "set":
                if len(words) < 3:
                    raise ValueError("%s:%d: set NAME VALUE" % (path, n))
                vars_.setdefault(words[1], " ".join(words[2:]))
                continue

            def sub(m):
                k = m.group(1) or m.group(2)
                if k not in vars_:
                    raise ValueError("%s:%d: $%s is not set" % (path, n, k))
                return vars_[k]
            words = [VAR_RE.sub(sub, w) for w in words]
            if words[0] in ("tap", "swipe", "key"):
                words = " ".join(words).split()         # a $VAR may hold "X Y"
            steps.append((n, words[0], words[1:]))
    return steps


def check_scenario(steps, path):
    for n, verb, args in steps:
        try:
            if verb in ("tap", "swipe", "key"):
                input_commands(verb, nowait(args)[0])
            elif verb == "grab":
                if not 1 <= len(args) <= 4 or not all(x.isdigit() for x in args[1:]):
                    raise ValueError("grab LABEL [COUNT [SKIP [SCALE]]]")
                if len(args) > 3 and not 1 <= int(args[3]) <= 4:
                    raise ValueError("grab: SCALE 1..4")
            elif verb == "wait":
                float(args[0])
            elif verb == "waitlog":
                re.compile(args[0])
                if len(args) > 1:
                    float(args[1])
            elif verb not in ("step", "shot", "note"):
                raise ValueError("unknown command %r" % verb)
            if verb == "step" and not args:
                raise ValueError("step NAME")
        except (ValueError, IndexError, re.error) as e:
            raise ValueError("%s:%d: %s" % (path, n, e))


def rel(p):
    """p relative to the repository when it is inside it"""
    r = os.path.relpath(p, ROOT)
    return p if r.startswith("..") else r


def slug(s):
    return re.sub(r"[^A-Za-z0-9]+", "-", s).strip("-").lower()[:40] or "x"


def run(a, phone):
    path = a.scenario
    overrides = dict(kv.split("=", 1) for kv in a.set)
    steps = parse_scenario(path, overrides)
    check_scenario(steps, path)
    out = a.out or os.path.join(ROOT, "device-info", "ui-runs", time.strftime("%Y%m%d-%H%M%S"))
    os.makedirs(out, exist_ok=True)
    stats_re = re.compile(a.stats)
    log = LiveLog(a.logdir)
    report = ["ocean-ui run of %s, %s" % (rel(path), time.strftime("%Y-%m-%d %H:%M:%S")),
              "phone %s:%d, live log %s" % (phone.addr[0], phone.addr[1], log.path or "(none found in %s)" % a.logdir), ""]
    if not log.path:
        print("warning: no live log in %s: no stats (is tools/ocean-usblog.sh running?)" % a.logdir, file=sys.stderr)

    def say(s):
        print(s, flush=True)
        report.append(s)

    step_no, step_name, nshot, failures = 0, "start", 0, 0
    t_step = time.monotonic()

    def end_step():
        """the step's log summary; a reboot or alert lines count as a failure"""
        lines, note = log.take()
        bad = 0
        if step_no:
            if note:
                say("  NOTE " + note)
                bad += 1
            text, alerts = summarize(lines, stats_re, a.show)
            for l in text:
                say(l)
            bad += alerts > 0
            say("  (%.1f s)" % (time.monotonic() - t_step))
            say("")
        return bad

    for n, verb, args in steps:
        if verb == "step":
            failures += end_step()
            step_no += 1
            step_name = " ".join(args)
            nshot = 0
            t_step = time.monotonic()
            say("== %02d %s" % (step_no, step_name))
            continue
        if not step_no:         # commands before the first step
            step_no, step_name = 1, "start"
            say("== 01 start")
        if verb in ("tap", "swipe", "key"):
            iargs, nw = nowait(args)
            if not do_input(phone, verb, iargs, say, wait=not nw):
                failures += 1
        elif verb == "grab":
            label = slug(args[0])
            count = int(args[1]) if len(args) > 1 else 1
            skip = int(args[2]) if len(args) > 2 else 0
            scale = int(args[3]) if len(args) > 3 else a.scale
            name = "%02d-%s-%s.png" % (step_no, slug(step_name), label)
            try:
                for line in phone.grab(os.path.join(out, name), count, skip, scale):
                    say("  grab " + line.replace(os.path.join(out, ""), ""))
            except (OSError, RuntimeError) as e:
                say("  grab %s FAILED: %s" % (name, e))
                failures += 1
        elif verb == "wait":
            if not phone.dry:
                time.sleep(float(args[0]))
        elif verb == "note":
            say("  note: " + " ".join(args))
        elif verb == "waitlog":
            pat = re.compile(args[0])
            limit = float(args[1]) if len(args) > 1 else 10.0
            end = time.monotonic() + limit
            hit, held = None, []
            while time.monotonic() < end and not hit and not phone.dry:
                lines, note = log.take()
                held += lines
                hit = next((l for l in lines if pat.search(l)), None)
                if note:
                    say("  NOTE " + note)
                time.sleep(0.2)
            log.held = held + log.held
            say("  waitlog %s: %s" % (args[0], ("found: " + hit.strip()) if hit else "not seen in %.0f s" % limit))
            if not hit and not phone.dry:
                failures += 1
        elif verb == "shot":
            nshot += 1
            label = slug(" ".join(args)) if args else ("%d" % nshot)
            name = "%02d-%s-%s.png" % (step_no, slug(step_name), label)
            try:
                say("  shot " + phone.shot(os.path.join(out, name), a.scale).replace(os.path.join(out, ""), ""))
            except (OSError, RuntimeError) as e:
                say("  shot %s FAILED: %s" % (name, e))
                failures += 1
    failures += end_step()
    say("%d steps, %d failures" % (step_no, failures))
    with open(os.path.join(out, "report.txt"), "w") as f:
        f.write("\n".join(report) + "\n")
    print("report: %s" % rel(os.path.join(out, "report.txt")))
    return 1 if failures else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--phone", default="192.168.7.2:5141", help="HOST:PORT of the phone's command port")
    ap.add_argument("--local", default="192.168.7.1", help="this PC's address on the USB link")
    ap.add_argument("--timeout", type=float, default=2.0, help="seconds to wait for each answer")
    sub = ap.add_subparsers(dest="cmd", required=True)
    for verb in ("tap", "swipe", "key"):
        p = sub.add_parser(verb)
        p.add_argument("args", nargs="+")
    p = sub.add_parser("shot")
    p.add_argument("out", nargs="?", default=os.path.join(ROOT, "device-info", "screen.png"))
    p.add_argument("--scale", type=int, default=2, choices=(1, 2, 3, 4))
    p = sub.add_parser("grab")
    p.add_argument("out", nargs="?", default=os.path.join(ROOT, "device-info", "grab.png"))
    p.add_argument("--count", type=int, default=1)
    p.add_argument("--skip", type=int, default=0)
    p.add_argument("--scale", type=int, default=2, choices=(1, 2, 3, 4))
    p = sub.add_parser("run")
    p.add_argument("scenario", nargs="?", default=os.path.join(ROOT, "tools", "ocean-ui-default.txt"))
    p.add_argument("--out", help="output directory (default device-info/ui-runs/<time>)")
    p.add_argument("--set", action="append", default=[], metavar="NAME=VALUE", help="override a scenario `set`")
    p.add_argument("--logdir", default=os.path.join(ROOT, "device-info", "logs"))
    p.add_argument("--stats", default=DEFAULT_STATS, help="regex for the driver's stats lines")
    p.add_argument("--show", type=int, default=8, help="stats lines per step in the report")
    p.add_argument("--scale", type=int, default=2, choices=(1, 2, 3, 4))
    p.add_argument("--dry-run", action="store_true", help="check the scenario and print it, send nothing")
    a = ap.parse_args()
    host, _, port = a.phone.rpartition(":")
    phone = Phone((host, int(port)), a.local, a.timeout, dry=getattr(a, "dry_run", False))
    try:
        if a.cmd in ("tap", "swipe", "key"):
            return 0 if do_input(phone, a.cmd, a.args) else 1
        if a.cmd == "shot":
            print(phone.shot(a.out, a.scale))
            return 0
        if a.cmd == "grab":
            print("\n".join(phone.grab(a.out, a.count, a.skip, a.scale)))
            return 0
        return run(a, phone)
    except ValueError as e:
        print("error: %s" % e, file=sys.stderr)
        return 2
    except (OSError, RuntimeError) as e:
        print("failed: %s" % e, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
