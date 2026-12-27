#!/usr/bin/env python3
"""Adjust a mounted iOS root (from tools/mkiosroot-ocean.sh) for ocean.

    sudo python3 -I tools/ocean-root-tweaks.py MOUNTED_ROOT [--dry-run] [--ogpu-test=BIN [--ogpu-only]]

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
                  (GPU milestone M4: needs boot-arg oceangpu=5); with
                  --ogpu-only nothing else is changed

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


def main():
    ogpu = [a.split('=', 1)[1] for a in sys.argv[1:] if a.startswith('--ogpu-test=')]
    only = '--ogpu-only' in sys.argv
    args = [a for a in sys.argv[1:] if a not in ('--dry-run', '--ogpu-only') and not a.startswith('--ogpu-test=')]
    if len(args) != 1 or not os.path.isdir(os.path.join(args[0], 'System/Library/xpc')):
        sys.exit(__doc__)
    root = args[0]
    if not DRY and os.geteuid() != 0:
        sys.exit('run as root (files are owned by root, mobile and _installd)')
    if only:
        if not ogpu:
            sys.exit('--ogpu-only needs --ogpu-test=BIN')
        for binary in ogpu:
            ogpu_test(root, binary)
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
    for binary in ogpu:
        ogpu_test(root, binary)


if __name__ == '__main__':
    main()
