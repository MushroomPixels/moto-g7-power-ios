#!/usr/bin/env python3
"""Adjust a mounted iOS root (from tools/mkiosroot-ocean.sh) for ocean.

    sudo python3 -I tools/ocean-root-tweaks.py MOUNTED_ROOT [--dry-run] [--ogpu-test=BIN]
                                               [--oceanmetal=DIR] [--devpayload=BIN]
                                               [--devpayload-ext=NAME]... [--remove-job=LABEL]...
                                               [--mg-cache-reset] [--ogpu-only]

Mount the image read-write first (fsck.hfsplus -fy IMG; mount -t hfsplus
-o loop,force IMG DIR). Safe to run again. ios-topaz reached the iOS 16.7
home screen on its Redmi with this set of changes (documented in its
notes); this is an independent implementation of them:

  launchd.plist   jobs marked _PanicOnCrash no longer panic the kernel when
                  they crash (key renamed); CommCenter removed (no modem: it
                  crash-loops and Setup waits on CoreTelephony)
  containers      /private/var/containers/... skeleton (normally on the data
                  volume, which this single-volume root does not have)
  preferences     Preferences/ByHost for mobile and root (cfprefsd cannot
                  write per-host preferences without it, see boot 24)
  migration       LastSystemVersion set, so DataMigration does not run (for
                  up to an hour) on every boot
  activation      mobileactivationd data ark marked activated / migrated,
                  when its system container exists (created on first boot)
  audio           VirtualAudio HAL plug-in moved aside, MediaToolbox
                  recorder server off (both crash mediaserverd without a GPU)
  SpringBoard     no watchdogs (one slow CPU), no cloud-configuration UI
  Setup           marked done, mini-buddies off
  --ogpu-test=BIN optional: BIN (tools/oceangpu/build.sh) installed as
                  /usr/local/bin/ogpu-test and run once at boot as root by
                  launchd job com.ocean.ogpu-test; output to /dev/console
                  (GPU milestone M4: needs boot-arg oceangpu=5)
  --oceanmetal=DIR optional: DIR (tools/oceanmetal/build.sh, default output
                  build/oceanmetal) holds OceanMetal.bundle and mtl-probe;
                  the bundle goes to /System/Library/Extensions/OceanMetal.bundle
                  (the logging-stub Metal driver, M6 step 1) and the probe to
                  /usr/local/bin/mtl-probe, run once at boot as root by launchd
                  job com.ocean.mtl-probe (after 60 s); output to /dev/console.
                  Metal only loads the bundle by itself when the kernel's
                  IOAcceleratorES publishes MetalPluginName = OceanMetal; the
                  probe also loads it directly when it does not. The bundle
                  only registers its device in mtl-probe unless boot-arg
                  oceanmetal=2 (then in every process, backboardd too).
                  Removing the bundle directory turns the driver off again.
  --devpayload=BIN optional, one-time: BIN (tools/oceandev/build.sh, default
                  output build/oceandev/ocean-devload) installed as
                  /usr/local/bin/ocean-devload, run once at boot as root by
                  launchd job com.ocean.devpayload; mount point
                  /private/var/ocean/dev. When the boot image carries a dev
                  payload (tools/mkboot-xnu.sh --devpayload=IMG) it mounts it
                  there read-only and runs the jobs in its devpayload.conf;
                  without one it does nothing (docs/dev-payload.md)
  --devpayload-ext=NAME optional, repeatable: /System/Library/Extensions/NAME.bundle
                  becomes a symlink to /private/var/ocean/dev/Extensions/NAME.bundle,
                  so the copy in the boot image's payload is the one Metal / GL
                  load; an existing bundle is moved to /private/var/ocean/orig/.
                  Boots without a payload then have no NAME bundle (driver off)
  --remove-job=LABEL optional, repeatable: drop the launchd job LABEL (e.g.
                  com.ocean.mtl-probe once the payload runs the probe instead)
  --mg-cache-reset optional, one-time: MobileGestalt's answer cache
                  (/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.
                  mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist)
                  moved to /private/var/ocean/orig/com.apple.MobileGestalt.plist.<n>.
                  It holds main-screen-scale; without it libMobileGestalt computes
                  the answers again from the device tree (/chosen display-scale,
                  docs/display-scaling.md) and writes a new cache
  --ogpu-only     with --ogpu-test, --oceanmetal, --devpayload, --devpayload-ext,
                  --remove-job and/or --mg-cache-reset: do only those, change
                  nothing else

The image contains Apple's software: keep it in build/, never publish it.
"""
import glob
import os
import plistlib
import shutil
import sys

BUILD = '20H392'
VERSION = '16.7.16'
MOBILE = 501            # mobile uid/gid
INSTALLD = 33           # _installd

DRY = '--dry-run' in sys.argv


def log(*a):
    print(('[dry] ' if DRY else '') + ' '.join(str(x) for x in a))


def read_plist(path):
    with open(path, 'rb') as f:
        return plistlib.load(f)


def write_plist(path, value, uid, gid, mode, fmt=plistlib.FMT_BINARY):
    if DRY:
        return
    tmp = path + '.ocean-tmp'
    with open(tmp, 'wb') as f:
        plistlib.dump(value, f, fmt=fmt)
    os.chown(tmp, uid, gid)
    os.chmod(tmp, mode)
    os.replace(tmp, path)


def rewrite_in_place(path, change, fmt=plistlib.FMT_BINARY):
    """Load PATH, let CHANGE edit it, write it back with the same owner/mode."""
    st = os.stat(path)
    value = read_plist(path)
    note = change(value)
    write_plist(path, value, st.st_uid, st.st_gid, st.st_mode & 0o7777, fmt)
    return note


def launch_daemons(root):
    def change(plist):
        jobs = plist['LaunchDaemons']
        panics = 0
        for job in jobs.values():
            if '_PanicOnCrash' in job:
                job['_PanicOnCrasX'] = job.pop('_PanicOnCrash')
                panics += 1
        gone = [name for name, job in jobs.items() if job.get('Label') == 'com.apple.CommCenter']
        for name in gone:
            del jobs[name]
        return f'{panics} panic-on-crash jobs defused, {len(gone)} CommCenter job(s) removed'
    log('launchd.plist:', rewrite_in_place(os.path.join(root, 'System/Library/xpc/launchd.plist'), change))


def container_skeleton(root):
    for rel, owner in (('Bundle', INSTALLD), ('Data/System', 0),
                       ('Shared/SystemGroup', 0), ('Temp', 0)):
        d = os.path.join(root, 'private/var/containers', rel)
        if os.path.isdir(d):
            continue
        log('mkdir', os.path.relpath(d, root))
        if not DRY:
            os.makedirs(d)
            os.chown(d, owner, owner)
            os.chmod(d, 0o755)


def preference_dirs(root):
    """ByHost preference directories. cfprefsd writes per-host preferences
    there through a temporary file; without the directory mkstemp fails with
    ENOENT, the domain stays dirty, cfprefsd retries forever and lsd (waiting
    on it) never finishes seeding its database, so SpringBoard never draws."""
    for rel, owner in (('private/var/mobile/Library/Preferences/ByHost', MOBILE),
                       ('private/var/root/Library/Preferences/ByHost', 0)):
        d = os.path.join(root, rel)
        if os.path.isdir(d):
            continue
        log('mkdir', rel)
        if not DRY:
            os.makedirs(d)
            os.chown(d, owner, owner)
            os.chmod(d, 0o755)


def system_container(root, identifier):
    pattern = os.path.join(root, 'private/var/containers/Data/System/*',
                           '.com.apple.mobile_container_manager.metadata.plist')
    for meta in glob.glob(pattern):
        if read_plist(meta).get('MCMMetadataIdentifier') == identifier:
            return os.path.dirname(meta)
    return None


def activation_ark(root):
    c = system_container(root, 'com.apple.mobileactivationd')
    if c is None:
        log('activation: no mobileactivationd container yet (first boot makes it); skipped')
        return
    d = os.path.join(c, 'Library/internal')
    if not DRY:
        os.makedirs(d, exist_ok=True)
        os.chown(d, MOBILE, MOBILE)
        os.chmod(d, 0o755)
    write_plist(os.path.join(d, 'data_ark.plist'), {
        '-ActivationState': 'Activated',
        '-BrickState': False,
        '-BuildVersion': BUILD,
        '-ProductVersion': VERSION,
        '-DataMigrationCompleted': True,
        '-PreSydroDataMigrationCompleted': True,
    }, MOBILE, MOBILE, 0o600)
    log('activation: data ark in', os.path.relpath(d, root))


def audio(root):
    plugin = os.path.join(root, 'Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin')
    if os.path.exists(plugin):
        aside = os.path.join(root, 'Library/Audio/Plug-Ins/HAL.disabled')
        log('audio: VirtualAudio.plugin moved to HAL.disabled')
        if not DRY:
            os.makedirs(aside, exist_ok=True)
            shutil.move(plugin, aside)
    for conf in glob.glob(os.path.join(root, 'System/Library/Frameworks/MediaToolbox.framework',
                                       '*/SubServerConfiguration.plist')):
        rewrite_in_place(conf, lambda v: v.__setitem__('StartRecorderServer', False), plistlib.FMT_XML)
        log('audio: recorder server off in', os.path.relpath(conf, root))


def mobile_prefs(root, domain, values):
    path = os.path.join(root, 'private/var/mobile/Library/Preferences', domain + '.plist')
    current = read_plist(path) if os.path.exists(path) else {}
    current.update(values)
    write_plist(path, current, MOBILE, MOBILE, 0o600)
    log('prefs', domain + ':', ', '.join(sorted(values)))


def ogpu_test(root, binary):
    dst_dir = os.path.join(root, 'usr/local/bin')
    dst = os.path.join(dst_dir, 'ogpu-test')
    log('ogpu-test:', binary, '->', '/usr/local/bin/ogpu-test')
    if not DRY:
        os.makedirs(dst_dir, exist_ok=True)
        shutil.copyfile(binary, dst + '.ocean-tmp')
        os.chown(dst + '.ocean-tmp', 0, 0)
        os.chmod(dst + '.ocean-tmp', 0o755)
        os.replace(dst + '.ocean-tmp', dst)
    key = '/System/Library/LaunchDaemons/com.ocean.ogpu-test.plist'

    def change(plist):
        plist['LaunchDaemons'][key] = {
            'Label': 'com.ocean.ogpu-test',
            'Program': '/usr/local/bin/ogpu-test',
            'UserName': 'root',
            'RunAtLoad': True,
            'LaunchOnlyOnce': True,
            'StandardOutPath': '/dev/console',
            'StandardErrorPath': '/dev/console',
        }
        return 'job com.ocean.ogpu-test added'
    log('launchd.plist:', rewrite_in_place(os.path.join(root, 'System/Library/xpc/launchd.plist'), change))


def copy_file(src, dst, mode):
    if DRY:
        return
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copyfile(src, dst + '.ocean-tmp')
    os.chown(dst + '.ocean-tmp', 0, 0)
    os.chmod(dst + '.ocean-tmp', mode)
    os.replace(dst + '.ocean-tmp', dst)


def oceanmetal(root, build_dir):
    """OceanMetal.bundle (logging-stub Metal driver) + mtl-probe run once at boot."""
    src_bundle = os.path.join(build_dir, 'OceanMetal.bundle')
    src_probe = os.path.join(build_dir, 'mtl-probe')
    for f in (os.path.join(src_bundle, 'OceanMetal'), os.path.join(src_bundle, 'Info.plist'), src_probe):
        if not os.path.isfile(f):
            sys.exit(f'--oceanmetal: {f} missing (run tools/oceanmetal/build.sh)')
    ext = os.path.join(root, 'System/Library/Extensions')
    if not os.path.isdir(ext):
        sys.exit(f'--oceanmetal: {ext} missing: not an iOS root?')
    dst_bundle = os.path.join(ext, 'OceanMetal.bundle')
    if os.path.islink(dst_bundle):
        sys.exit(f'--oceanmetal: {dst_bundle} is a symlink (--devpayload-ext=OceanMetal): '
                 'put the bundle in the dev payload instead')
    log('oceanmetal:', src_bundle, '->', '/System/Library/Extensions/OceanMetal.bundle')
    if not DRY:
        os.makedirs(dst_bundle, exist_ok=True)
        os.chown(dst_bundle, 0, 0)
        os.chmod(dst_bundle, 0o755)
    copy_file(os.path.join(src_bundle, 'OceanMetal'), os.path.join(dst_bundle, 'OceanMetal'), 0o755)
    copy_file(os.path.join(src_bundle, 'Info.plist'), os.path.join(dst_bundle, 'Info.plist'), 0o644)
    # M8: the AOT shader cache (tools/metalsh/mkcache.py), if build.sh put one in the bundle
    cache = os.path.join(src_bundle, 'ocean-shaders.cache')
    if os.path.isfile(cache):
        copy_file(cache, os.path.join(dst_bundle, 'ocean-shaders.cache'), 0o644)
    else:
        log('oceanmetal: no ocean-shaders.cache in the bundle: pipelines with shader functions will fail')
    log('oceanmetal:', src_probe, '->', '/usr/local/bin/mtl-probe')
    copy_file(src_probe, os.path.join(root, 'usr/local/bin/mtl-probe'), 0o755)
    key = '/System/Library/LaunchDaemons/com.ocean.mtl-probe.plist'

    def change(plist):
        plist['LaunchDaemons'][key] = {
            'Label': 'com.ocean.mtl-probe',
            'ProgramArguments': ['/usr/local/bin/mtl-probe', '--delay=60'],
            'UserName': 'root',
            'RunAtLoad': True,
            'LaunchOnlyOnce': True,
            'StandardOutPath': '/dev/console',
            'StandardErrorPath': '/dev/console',
        }
        return 'job com.ocean.mtl-probe added'
    log('launchd.plist:', rewrite_in_place(os.path.join(root, 'System/Library/xpc/launchd.plist'), change))


DEV_MOUNT = '/private/var/ocean/dev'


def make_dir(root, rel, mode=0o755):
    d = os.path.join(root, rel)
    if os.path.isdir(d):
        return
    log('mkdir', rel)
    if not DRY:
        os.makedirs(d)
        os.chown(d, 0, 0)
        os.chmod(d, mode)


def devpayload(root, binary):
    """One-time loader of the boot image's dev payload (docs/dev-payload.md)."""
    if not os.path.isfile(binary):
        sys.exit(f'--devpayload: {binary} missing (run tools/oceandev/build.sh)')
    log('devpayload:', binary, '->', '/usr/local/bin/ocean-devload')
    copy_file(binary, os.path.join(root, 'usr/local/bin/ocean-devload'), 0o755)
    make_dir(root, 'private/var/ocean')
    make_dir(root, DEV_MOUNT.lstrip('/'))
    key = '/System/Library/LaunchDaemons/com.ocean.devpayload.plist'

    def change(plist):
        plist['LaunchDaemons'][key] = {
            'Label': 'com.ocean.devpayload',
            'Program': '/usr/local/bin/ocean-devload',
            'UserName': 'root',
            'RunAtLoad': True,
            'LaunchOnlyOnce': True,
            'StandardOutPath': '/dev/console',
            'StandardErrorPath': '/dev/console',
        }
        return 'job com.ocean.devpayload added'
    log('launchd.plist:', rewrite_in_place(os.path.join(root, 'System/Library/xpc/launchd.plist'), change))


def devpayload_ext(root, name):
    """/System/Library/Extensions/NAME.bundle -> the dev payload's copy."""
    if not name or '/' in name or name.startswith('.') or name.endswith('.bundle'):
        sys.exit(f'--devpayload-ext: give the bundle name without .bundle, not {name!r}')
    ext = os.path.join(root, 'System/Library/Extensions')
    if not os.path.isdir(ext):
        sys.exit(f'--devpayload-ext: {ext} missing: not an iOS root?')
    link = os.path.join(ext, name + '.bundle')
    target = f'{DEV_MOUNT}/Extensions/{name}.bundle'
    rel = f'/System/Library/Extensions/{name}.bundle'
    if os.path.islink(link) and os.readlink(link) == target:
        log('devpayload-ext:', rel, '->', target, 'already')
        return
    if os.path.lexists(link):
        aside = os.path.join(root, 'private/var/ocean/orig', name + '.bundle')
        if os.path.lexists(aside):
            sys.exit(f'--devpayload-ext: {aside} exists; remove it or {link} first')
        make_dir(root, 'private/var/ocean')
        make_dir(root, 'private/var/ocean/orig')
        log('devpayload-ext:', rel, 'moved to /private/var/ocean/orig/' + name + '.bundle')
        if not DRY:
            shutil.move(link, aside)
    log('devpayload-ext:', rel, '->', target)
    if not DRY:
        os.symlink(target, link)
        os.lchown(link, 0, 0)


MG_CACHE = ('private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/'
            'Library/Caches/com.apple.MobileGestalt.plist')


def mg_cache_reset(root):
    """Move MobileGestalt's answer cache aside (docs/display-scaling.md)."""
    cache = os.path.join(root, MG_CACHE)
    if not os.path.lexists(cache):
        log('mg-cache-reset: no', '/' + MG_CACHE, '(nothing to move)')
        return
    if os.path.islink(cache) or not os.path.isfile(cache):
        sys.exit(f'--mg-cache-reset: {cache} is not a regular file')
    make_dir(root, 'private/var/ocean')
    make_dir(root, 'private/var/ocean/orig')
    n = 0
    while os.path.lexists(os.path.join(root, f'private/var/ocean/orig/com.apple.MobileGestalt.plist.{n}')):
        n += 1
    aside = f'private/var/ocean/orig/com.apple.MobileGestalt.plist.{n}'
    log('mg-cache-reset:', '/' + MG_CACHE, 'moved to', '/' + aside)
    if not DRY:
        shutil.move(cache, os.path.join(root, aside))


def remove_job(root, label):
    def change(plist):
        jobs = plist['LaunchDaemons']
        gone = [k for k, job in jobs.items() if job.get('Label') == label]
        for k in gone:
            del jobs[k]
        return f'{len(gone)} job(s) {label} removed'
    log('launchd.plist:', rewrite_in_place(os.path.join(root, 'System/Library/xpc/launchd.plist'), change))


def main():
    def opt(name):
        return [a.split('=', 1)[1] for a in sys.argv[1:] if a.startswith(name + '=')]
    ogpu = opt('--ogpu-test')
    metal = opt('--oceanmetal')
    dev = opt('--devpayload')
    dev_ext = opt('--devpayload-ext')
    drop = opt('--remove-job')
    mg_reset = '--mg-cache-reset' in sys.argv
    only = '--ogpu-only' in sys.argv
    valued = ('--ogpu-test=', '--oceanmetal=', '--devpayload=', '--devpayload-ext=', '--remove-job=')
    args = [a for a in sys.argv[1:] if a not in ('--dry-run', '--ogpu-only', '--mg-cache-reset')
            and not a.startswith(valued)]
    if len(args) != 1 or not os.path.isdir(os.path.join(args[0], 'System/Library/xpc')):
        sys.exit(__doc__)
    root = args[0]
    if not DRY and os.geteuid() != 0:
        sys.exit('run as root (files are owned by root, mobile and _installd)')
    def extras():
        for binary in ogpu:
            ogpu_test(root, binary)
        for d in metal:
            oceanmetal(root, d)
        for binary in dev:
            devpayload(root, binary)
        for name in dev_ext:
            devpayload_ext(root, name)
        for label in drop:
            remove_job(root, label)
        if mg_reset:
            mg_cache_reset(root)
    if only:
        if not (ogpu or metal or dev or dev_ext or drop or mg_reset):
            sys.exit('--ogpu-only needs --ogpu-test, --oceanmetal, --devpayload, '
                     '--devpayload-ext, --remove-job and/or --mg-cache-reset')
        extras()
        return
    launch_daemons(root)
    container_skeleton(root)
    preference_dirs(root)
    activation_ark(root)
    audio(root)
    mobile_prefs(root, 'com.apple.migration', {
        'LastSystemVersion': BUILD,
        'DMUserDataDisposition': {'SyntheticDidUpgrade': False, 'buildVersion': BUILD},
    })
    mobile_prefs(root, 'com.apple.springboard', {
        'BKNoWatchdogs': True,
        'FBLaunchWatchdogExceptions': {'com.apple.purplebuddy': 100.0},
        'MCForceShowCloudConfigurationUI': False,
    })
    mobile_prefs(root, 'com.apple.purplebuddy', {
        'SetupDone': True, 'SetupFinishedAllSteps': True, 'SetupVersion': 11,
        'daemonizeNeedsToRun': False,
    })
    mobile_prefs(root, 'com.apple.purplebuddy.notbackedup', dict.fromkeys((
        'ShouldRunDiagnosticsMiniBuddy', 'ShouldRunHSA2MiniBuddy', 'ShouldRunKeychainSyncMiniBuddy',
        'ShouldRunMesaMiniBuddy', 'ShouldRunPaymentMiniBuddy', 'ShouldRunStandardMiniBuddy',
        'SilentICDPUpgrade'), False))
    mobile_prefs(root, 'com.apple.managedconfiguration.notbackedup', {
        'LockdownActivationIndicatesCloudConfigurationAvailable': False,
    })
    extras()


if __name__ == '__main__':
    main()
