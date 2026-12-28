#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""After a boot: OceanMetal's function-constant cache misses from every boot log -> the
accumulated variants file -> a rebuilt shader cache (docs/metal-ca-variants.md sections 8, 9).

    python3 -I tools/ocean-variants-update.py [--logs DIR] [--variants FILE] [--cache FILE]
                                              [--no-build] [--rebuild] [LOG...] [-- MKCACHE OPTION...]

1. Reads every DIR/live-*.txt (default device-info/logs; in a git worktree without one,
   $OM_RE_ROOT/device-info/logs) and each LOG given (e.g. a copy of the phone's
   /private/var/tmp/oceanmetal-fc-misses.txt), keeps the "fc-miss:" lines.
2. tools/metalsh/fc-misses.py deduplicates them and checks every set against QuartzCore's
   default.metallib (mkcache.py's parser must give the digest the driver logged).
3. Merges them into the accumulated file (default build/metalsh/ca-misses.variants). It is
   only ever added to: sets whose logs were deleted stay. Apple-derived constant values: it
   lives in build/ and is never committed.
4. Rebuilds the cache (tools/oceanmetal/mkcache-m11.sh CACHE --variants FILE, default
   build/metalsh/ocean-shaders.cache: CA's recorded and predicted sets plus the file) when a
   set is not in it yet, or always with --rebuild; never with --no-build. Options after
   "--" go to mkcache.py.
5. Checks that every accumulated set is in the cache's .ca-variants (mkcache.py writes the
   --variants sets there too, so tools/oceanmetal/check.sh's fc-host checks library.c's
   digest of them), and reports the new sets, by log and with a pipelines.desc-like label.

Exit status 1 when a logged set has another digest than mkcache.py computes, or a set did
not make it into the cache. Then: tools/oceanmetal/build.sh (copies the cache into the
bundle) and tools/oceanmetal/check.sh.
Environment: OM_APPLE_SHADERS (default build/metalre-sh, as mkcache-m11.sh), OM_RE_ROOT.
"""
import glob
import importlib.util
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
METALSH = os.path.join(HERE, 'metalsh')
sys.path.insert(0, METALSH)
import cavariants  # noqa: E402

_spec = importlib.util.spec_from_file_location('fc_misses', os.path.join(METALSH, 'fc-misses.py'))
fcm = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fcm)


def read_sets(path, only_misses=False):
    """{(function, ((name, value), ...)): line} of a variants file or a log"""
    out = {}
    if not os.path.exists(path):
        return out
    for ln in open(path, errors='replace'):
        if only_misses and 'fc-miss: ' not in ln:
            continue
        r = fcm.parse(ln)
        if r:
            out.setdefault((r[0], tuple((k.split(':')[0], v) for k, v in r[1])), ln if ln.endswith('\n') else ln + '\n')
    return out


def rel(p):
    p = os.path.abspath(p)
    return os.path.relpath(p, ROOT) if p.startswith(ROOT + os.sep) else p


def label(key):
    fn, kvs = key
    return cavariants.short_label(fn, dict(kvs))


def main(argv):
    logs_dir, acc, cache, build, rebuild, extra, mk = None, None, None, True, False, [], []
    i = 1
    while i < len(argv):
        a = argv[i]
        if a in ('--logs', '--variants', '--cache'):
            v = argv[i + 1]
            if a == '--logs':
                logs_dir = v
            elif a == '--variants':
                acc = v
            else:
                cache = v
            i += 2
        elif a == '--no-build':
            build, i = False, i + 1
        elif a == '--rebuild':
            rebuild, i = True, i + 1
        elif a == '--':
            mk, i = argv[i + 1:], len(argv)
        elif a in ('-h', '--help'):
            print(__doc__)
            return 0
        else:
            extra.append(a)
            i += 1
    if logs_dir is None:
        logs_dir = os.path.join(ROOT, 'device-info/logs')
        if not glob.glob(os.path.join(logs_dir, 'live-*.txt')) and os.environ.get('OM_RE_ROOT'):
            logs_dir = os.path.join(os.environ['OM_RE_ROOT'], 'device-info/logs')
    acc = acc or os.path.join(ROOT, 'build/metalsh/ca-misses.variants')
    cache = cache or os.path.join(ROOT, 'build/metalsh/ocean-shaders.cache')
    apple = os.environ.get('OM_APPLE_SHADERS', os.path.join(ROOT, 'build/metalre-sh'))
    lib = os.path.join(apple, 'QuartzCore-default.metallib')
    if not os.path.exists(lib):
        sys.exit(f'{lib} missing (OM_APPLE_SHADERS)')
    logs = sorted(glob.glob(os.path.join(logs_dir, 'live-*.txt'))) + extra
    if not logs:
        sys.exit(f'no logs: {logs_dir}/live-*.txt is empty and no LOG given')

    # 1-2. the logs' misses, deduplicated and digest-checked by fc-misses.py
    first_log, nlines, nlogs = {}, 0, 0
    for p in logs:
        s = read_sets(p, only_misses=True)
        nlines += sum(1 for ln in open(p, errors='replace') if 'fc-miss: ' in ln)
        nlogs += bool(s)
        for k in s:
            first_log.setdefault(k, os.path.basename(p))
    with tempfile.TemporaryDirectory() as tmp:
        fresh_path = os.path.join(tmp, 'fresh.variants')
        r = subprocess.run([sys.executable, '-I', os.path.join(METALSH, 'fc-misses.py'), '-o', fresh_path,
                            '--check', lib] + logs, capture_output=True, text=True)
        sys.stderr.write(r.stderr)
        if r.returncode:
            print('ocean-variants-update: fc-misses.py --check failed: nothing written')
            return 1
        fresh = read_sets(fresh_path)

    # 3. merge into the accumulated file (only ever added to)
    old = read_sets(acc)
    new = [k for k in fresh if k not in old]
    merged = dict(old)
    merged.update(fresh)        # fresh counts and processes for the sets still in the logs
    os.makedirs(os.path.dirname(os.path.abspath(acc)), exist_ok=True)
    with open(acc + '.tmp', 'w') as f:
        f.write(f'# OceanMetal function-constant cache misses, accumulated by tools/ocean-variants-update.py '
                f'({len(merged)} sets; Apple-derived values: build/ only, never commit)\n')
        for k in sorted(merged):
            f.write(merged[k])
    os.replace(acc + '.tmp', acc)

    # 4. the cache
    cached = read_sets(cache + '.ca-variants')
    missing = [k for k in merged if k not in cached]
    built = False
    if build and (rebuild or missing or not os.path.exists(cache)):
        cmd = [os.path.join(HERE, 'oceanmetal/mkcache-m11.sh'), cache, '--variants', acc] + mk
        print('ocean-variants-update: ' + ' '.join(rel(c) if os.sep in c else c for c in cmd), flush=True)
        r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
        tail = [ln for ln in r.stderr.splitlines() if 'entries' in ln or 'FAIL' in ln or 'error' in ln.lower()]
        for ln in tail[-6:]:
            print('  ' + ln)
        if r.returncode:
            sys.stdout.write(r.stderr[-2000:])
            print('ocean-variants-update: mkcache failed')
            return 1
        built = True
        cached_before = cached
        cached = read_sets(cache + '.ca-variants')
    else:
        cached_before = cached
    still = [k for k in merged if k not in cached]

    # 5. report
    print(f'ocean-variants-update: {nlines} fc-miss lines in {nlogs} of {len(logs)} logs ({logs_dir}), '
          f'{len(fresh)} distinct sets; {len(merged)} accumulated in {rel(acc)} '
          f'({len(new)} new this run)')
    for k in sorted(new, key=lambda k: (first_log.get(k, ''), label(k))):
        d = dict(k[1])
        how = 'in the cache before this run' if k in cached_before else 'new to the cache'
        dig = merged[k].split('digest=')[1][:16] if 'digest=' in merged[k] else '?'
        print(f'  new: {label(k):40s} {k[0]} digest {dig}  first in {first_log.get(k, "?")}; {how}'
              + (' (generic set)' if d.get('fc_generic') else ''))
    hdr = ''
    if os.path.exists(cache):
        with open(cache, 'rb') as f:
            b = f.read(20)
        hdr = f'{int.from_bytes(b[16:20], "little")} entries, {os.path.getsize(cache)} bytes'
    print(f'ocean-variants-update: cache {rel(cache)}: {hdr}; '
          f'{"rebuilt" if built else "not rebuilt" + ("" if build else " (--no-build)")}; '
          f'{len(cached)} CA sets in its .ca-variants; {len(merged) - len(still)}/{len(merged)} accumulated sets in it')
    for k in still:
        print(f'  NOT IN THE CACHE: {label(k)} {k[0]}' + (' (run without --no-build)' if not build else
                                                           ' (see the .txt report: FAIL lines)'))
    if built:
        print('ocean-variants-update: next: tools/oceanmetal/build.sh && tools/oceanmetal/check.sh')
    return 1 if (still and build) else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
