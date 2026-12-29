#!/usr/bin/env python3
"""Build the Apple Device Tree (ADT) the xnu kernel boots with on ocean
(Moto G7 Power, SDM632).

    tools/mkadt_ocean.py OUT.adt [--eight-cores] [--dump | --mg-hash]

--eight-cores (or OCEAN_EIGHT_CORES=1): /cpus lists all eight cores for the
4 KiB-page kernel (CI pages=4k, TOPAZ_4K=1; docs/eight-cores.md): the four
Gold cores first (boot CPU 0x100, cluster-type 'P'), then the four Silver
cores (MPIDR 0x0-0x3, cluster-type 'E'). Never with the 16 KiB kernel: the
Silver cores have no 16 KiB granule. Default: the four Gold cores only, as
before (one SMP cluster).

--mg-hash prints (stdout, one line) the hash of the ADT parts MobileGestalt
reads (mg_hash()); tools/mkboot-xnu.sh passes it as boot-arg oceanmg=, and the
dev payload's "mgcache" line moves MobileGestalt's cache aside when it changes
(docs/mobilegestalt.md).

Node set follows what the ios-sweet / ios-topaz kernel reads during boot
(/chosen, /cpus, /arm-io/gic, /arm-io/disp0, /sweet-fbcon, /pram, ...); every
address below was measured on this phone (device-info/README.md,
PORTING-PLAN.md). Serialisation: tools/third_party/ios-sweet/adt.py (MIT).

Memory: xnu gets ONE contiguous range with no reserved region inside it, as
sweet/topaz do. On ocean the largest clean range lies between the splash
buffer (0x90001000-0x91400000) and the TZ-log / wdog / ramoops carve-outs
(0xeefa1000-0xef0c0000): 0x91400000-0xeee00000, about 1.46 GB; xnu starts
at the first 32 MB boundary in it, 0x92000000 (about 1.45 GB). Everything
the device tree marks no-map (TZ, hypervisor, modem, ADSP, WCNSS firmware)
lies outside it, so xnu can never map, or speculate into, those regions.
"""
import hashlib
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'third_party', 'ios-sweet'))
import adt  # noqa: E402

# ---- memory ----
PHYS_BASE = 0x92000000           # 32 MB aligned (16K-granule L2 block): start.s maps the
                                 # kernel with 32 MB blocks that drop the PA's low bits, so an
                                 # unaligned base shifts every KVA (first boot died there).
                                 # 0x91400000-0x92000000 (above the splash buffer) stays unused.
PHYS_END = 0xeee00000            # 2 MB aligned, below tzlog_dump_mem_region (0xeefa2000)
PANIC_LOG_SIZE = 0x100000        # carved from the top, exposed as /pram

# ---- MMIO (ocean live FDT) ----
SOC_BASE = 0x01000000            # /arm-io children are relative to this (must be != 0)
GICD, GICD_SIZE = 0x0b000000, 0x1000   # qcom,msm-qgic2 distributor
GICC, GICC_SIZE = 0x0b002000, 0x1000   # CPU interface
VTIMER_INTID = 20                # arm,armv8-timer PPI 4 (verified from the shim)
TIMEBASE = 19200000

# ---- display: the shim switches LK's RGB0 pipe to XRGB8888 before boot ----
FB, FB_SIZE = 0x90001000, 0x13ff000
FB_W, FB_H, FB_STRIDE = 720, 1520, 720 * 4

# ---- Linux ramoops console zone (same address the shim logs to) ----
PSTORE_CONSOLE, PSTORE_SIZE = 0xef020000, 0x40000

# ---- CPUs: xnu boots on Gold cpu4 (MPIDR 0x100), as topaz's kernel requires ----
GOLD_MPIDRS = (0x100, 0x101, 0x102, 0x103)
GOLD_HZ = 1800000000
# Silver (Kryo 250 Silver, Cortex-A53 class): no 16 KiB granule, 4 KiB kernel only.
# ABL leaves their RCG (0xb111050) on GPLL0/1 (cfg 0x401, read by patch 2026's
# probe): 800 MHz. The clock is left as it is; the value here is descriptive.
SILVER_MPIDRS = (0x000, 0x001, 0x002, 0x003)
SILVER_HZ = 800000000
EIGHT_CORES = os.environ.get('OCEAN_EIGHT_CORES', '0') == '1' or '--eight-cores' in sys.argv

# Real D22AP device tree, unwrapped from the user's IPSW (tools/im4p.py); not in git.
D22AP_ADT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'build', 'ipsw-x', 'd22ap.adt')

# /product values that differ from D22AP (docs/mobilegestalt.md has the audit of
# what MobileGestalt reads from this tree; each override has an OCEAN_* variable
# that restores the iPhone X value). MobileGestalt caches most of these answers:
# the dev payload's "mgcache" line rebuilds the cache when they change.
#
# artwork-display-gamut: D22AP says "P3". MobileGestalt's CIF10 answer
# (obfuscated key Aixt/MEN2O2B7f+8m4TxUA) is "this value == P3", and
# CoreAnimation's CADeviceUseCIF10 then makes backboardd ask for 'b3a8'
# (10-bit XR, separate alpha plane) swap surfaces. SweetSurface makes those as
# one-plane 'BGRA', CA's pool sees a different pixel format and makes a new
# surface every frame (docs/m9-bringup.md section 14). The panel is 8-bit sRGB.
# OCEAN_ARTWORK_GAMUT=P3 restores the iPhone X value.
#
# oled-display: D22AP says 1 (OLED). MobileGestalt OLEDDisplay; CoreAnimation's
# CADeviceHasLCDPanel is its inverse (an AppleDisplay flag, HDR tone mapping),
# CoreBrightness, libEDR and CoreMedia read it too. The panel is a CSOT LCD.
# supports-burnin-mitigation (an OLED feature) goes with it. OCEAN_OLED=1
# restores both.
OLED = os.environ.get('OCEAN_OLED', '0') == '1'
PRODUCT_OVERRIDES = {
    'artwork-display-gamut': os.environ.get('OCEAN_ARTWORK_GAMUT', 'sRGB').encode() + b'\0',
    'oled-display': struct.pack('<I', 1 if OLED else 0),
    'supports-burnin-mitigation': struct.pack('<I', 1 if OLED else 0),
}

# display-corner-radius (/product, absent in D22AP): MobileGestalt
# DeviceCornerRadius = num / den points from <u32 num, u32 den>; without it
# libMobileGestalt falls back to the iPhone X's 39 points. UIKit,
# SpringBoardFoundation, UIKitServices and QuartzCore use it for the screen
# corner masks, switcher cards, etc. The glass corners measure about 48 px
# (docs/display-scaling.md 2.2), so radius = 48 px / display-scale points.
# OCEAN_CORNER_RADIUS_PX=0 leaves the property out (the 39-point fallback).
CORNER_RADIUS_PX = int(os.environ.get('OCEAN_CORNER_RADIUS_PX', '48'))

# /product/camera "flash" (MobileGestalt camera-flash) for the torch (docs/flashlight.md)
CAMERA_FLASH = os.environ.get('OCEAN_CAMERA_FLASH', '0') == '1'

# /chosen display-scale (docs/display-scaling.md). OCEAN_DISPLAY_SCALE=3 restores the
# iPhone X value (240x506 points on the 720x1520 panel).
DISPLAY_SCALE = int(os.environ.get('OCEAN_DISPLAY_SCALE', '2'))
if DISPLAY_SCALE not in (1, 2, 3):
    sys.exit('OCEAN_DISPLAY_SCALE must be 1, 2 or 3')

# Qualcomm firmware from the phone (see build()); not in git.
FIRMWARE_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'build', 'firmware')
FIRMWARE_FILES = ('a506_zap.mdt', 'a506_zap.b00', 'a506_zap.b01', 'a506_zap.b02', 'a530_pm4.fw', 'a530_pfp.fw')
# The WCNSS (Wi-Fi/Bluetooth) firmware, ~4.2 MB, from the phone's modem partition
# (/vendor/firmware_mnt/image/wcnss.*): only with OCEAN_FW_WCNSS=1, for
# bsd/dev/ocean_wcnss.c (boot-arg oceanwcnss >= 2, docs/wifi-bluetooth.md).
if os.environ.get('OCEAN_FW_WCNSS') == '1':
    FIRMWARE_FILES += ('wcnss.mdt',) + tuple('wcnss.b%02d' % i for i in range(32))

# iOS root: extent map of the pinned file /data/iosroot.img in userdata, as
# printed by tools/pinfile ("EXT logical physical length flags", bytes).
IOSROOT_EXTENTS = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'build', 'iosroot.extents')
IOSROOT_PARTITION = 'userdata'


def iosroot_node(path=IOSROOT_EXTENTS):
    """/ocean-emmcroot for xnu patch 2008, or None without an extent map."""
    if not os.path.exists(path):
        return None
    pairs, logical = [], 0
    for line in open(path):
        f = line.split()
        if not f or f[0] != 'EXT':
            continue
        lo, ph, ln = int(f[1]), int(f[2]), int(f[3])
        if lo != logical or ph % 512 or ln % 512:
            raise SystemExit(f'{path}: extents not contiguous/aligned at {line.strip()}')
        pairs += [ph // 512, ln // 512]
        logical += ln
    if not pairs:
        raise SystemExit(f'{path}: no extents')
    print(f'iosroot: {len(pairs) // 2} extents, {logical >> 20} MiB in {IOSROOT_PARTITION}', file=sys.stderr)
    return node('ocean-emmcroot', [('partition', cstr(IOSROOT_PARTITION)), ('extents', u64(*pairs))])


OCEAN_ECID = 0x4f4345414e000001  # 'OCEAN' + 1, synthetic (not the phone's)
BOOT_MANIFEST_HASH = hashlib.sha384(b'ocean boot manifest').digest()

u32 = lambda *v: struct.pack('<%dI' % len(v), *v)
u64 = lambda *v: struct.pack('<%dQ' % len(v), *v)
cstr = lambda s: s.encode() + b'\0'


def node(name, props=(), children=()):
    n = adt.Node()
    n.props = [('name', 0, cstr(name))] + [(k, 0, v) for k, v in props]
    n.children = list(children)
    return n


def build(seed=None):
    mem_size = PHYS_END - PHYS_BASE - PANIC_LOG_SIZE
    panic_base = PHYS_BASE + mem_size
    seed = seed if seed is not None else os.urandom(64)
    phandle = iter(range(1, 1000))
    ph = lambda: ('AAPL,phandle', u32(next(phandle)))

    chosen = node('chosen', [
        ph(),
        ('dram-base', u64(PHYS_BASE)),
        ('dram-size', u64(mem_size)),
        ('random-seed', seed),
        ('debug-enabled', u32(1)),
        ('embedded-panic-log-size', u32(PANIC_LOG_SIZE)),
        ('firmware-version', cstr('ocean-shim')),
        ('system-firmware-version', cstr('ocean-shim')),
        ('boot-manifest-hash', BOOT_MANIFEST_HASH),
        ('crypto-hash-method', cstr('sha2-384')),
        # UI scale: MobileGestalt's main-screen-scale (CoreAnimation's display scale, UIScreen
        # scale). 2: the 720x1520 panel (sweetfb_native=1) is 360x760 points, 1:1 pixels
        # (docs/display-scaling.md; MobileGestalt caches the value, see there)
        ('display-scale', u32(DISPLAY_SCALE)),
        ('unique-chip-id', u64(OCEAN_ECID)),
        ('chip-id', u32(0x8015)),        # A11, as the iPhone X userland expects
        ('certificate-production-status', u32(0)),
        ('effective-production-status-ap', u32(0)),
        ('certificate-security-mode', u32(1)),
        ('effective-security-mode-sep', u32(1)),
        # Fixed, made-up, locally administered (02:...) Wi-Fi and Bluetooth addresses.
        # MobileGestalt builds UniqueDeviceID from WifiAddress/BluetoothAddress; without
        # these it waits ~5 s per lookup for an IONetworkController that never appears
        # (no Wi-Fi driver) and does not cache the miss, so LaunchServices rebuilds
        # crawl (docs/eight-cores.md, boots 158-160).
        ('mac-address-wifi0', bytes([0x02, 0x00, 0x4f, 0x43, 0x45, 0x01])),
        ('mac-address-bluetooth0', bytes([0x02, 0x00, 0x4f, 0x43, 0x45, 0x02])),
    ], [node('memory-map', [ph()]),
        node('asmb', [ph(), ('lp-sip0', u64(0x6f)), ('lp-sip1', u32(1))])])

    # Default: the four Gold cores as one SMP cluster (cluster-type 0), 16 KiB kernel.
    # EIGHT_CORES: Gold then Silver; cluster-type is read as an integer and
    # compared with 'P' / 'E' (ml_parse_cpu_topology). Gold, the boot cluster,
    # must come first: SweetCPU wants logical CPU 0 = MPIDR 0x100.
    cores = [(m, 'P' if EIGHT_CORES else None, GOLD_HZ, 0) for m in GOLD_MPIDRS]
    if EIGHT_CORES:
        cores += [(m, 'E', SILVER_HZ, 1) for m in SILVER_MPIDRS]
    cpu_nodes = []
    for i, (mpidr, ctype, hz, l2) in enumerate(cores):
        cpu_nodes.append(node(f'cpu{i}', [
            ph(),
            ('device_type', cstr('cpu')),
            # 'qcom,kryo470' is what SweetCPU's IONameMatch looks for
            ('compatible', cstr('qcom,kryo250') + cstr('qcom,kryo470') + cstr('ARM,v8')),
            ('reg', u32(mpidr)),             # real MPIDR Aff1:Aff0
            ('cpu-id', u32(i)),
            ('cluster-id', u32(l2)),         # descriptive (xnu derives it from cluster-type)
            ('cluster-type', u32(ord(ctype) if ctype else 0)),
            ('die-cluster-id', u32(0)),
            ('cluster-core-id', u32(mpidr & 0xff)),
            ('l2-cache-id', u32(l2)),        # one L2 per cluster
            ('l3-cache-id', u32(0)),
            ('state', cstr('running' if i == 0 else 'stopped')),
            ('timebase-frequency', u32(TIMEBASE)),
            ('clock-frequency', u32(hz)),
            ('bus-frequency', u32(100000000)),
            ('memory-frequency', u32(933000000)),
            ('peripheral-frequency', u32(TIMEBASE)),
            ('fixed-frequency', u32(TIMEBASE)),
        ]))
    cpus = node('cpus', [ph(), ('#address-cells', u32(1)), ('#size-cells', u32(0))], cpu_nodes)

    gic = node('gic', [
        ph(),
        ('compatible', cstr('arm,gic-v2') + cstr('qcom,msm-qgic2')),
        ('interrupt-controller', b''),
        ('virtual-timer-intid', u32(VTIMER_INTID)),
        # GICv2: distributor + CPU interface (our patch 2002 reads both)
        ('reg', u64(GICD - SOC_BASE, GICD_SIZE, GICC - SOC_BASE, GICC_SIZE)),
    ])
    arm_io = node('arm-io', [
        ph(),
        ('device_type', cstr('sweet-io')),
        ('compatible', cstr('sweet-io') + cstr('arm-io')),
        ('#address-cells', u32(2)),
        ('#size-cells', u32(2)),
        ('ranges', u64(0, SOC_BASE, 0x100000000 - SOC_BASE)),
    ], [gic,
        node('wdt', [ph(), ('no-pmu', u32(1))]),
        node('disp0', [
            ph(),
            ('device_type', cstr('display-subsystem')),
            ('compatible', cstr('sweet,display')),
            ('canvas-width', u32(FB_W)),
            ('canvas-height', u32(FB_H)),
        ])])

    fbcon = node('sweet-fbcon', [
        ph(),
        ('reg', u64(FB, FB_SIZE)),
        ('width', u32(FB_W)),
        ('height', u32(FB_H)),
        ('stride', u32(FB_STRIDE)),
    ])
    defaults = node('defaults', [ph(), ('no-effaceable-storage', u32(1))])
    buttons = node('buttons', [
        ph(),
        ('button-names', cstr('volup') + cstr('voldown') + cstr('hold')),
        ('home-button-type', u32(2)),        # iPhone X (D22AP): no Home button, gesture UI
    ])
    pram = node('pram', [ph(), ('reg', u64(panic_base, PANIC_LOG_SIZE))])
    # xnu patch 2003: console mirrored into Linux's ramoops console zone, so the
    # log can be read from Android after the next reset (shim/pstore.h).
    pstore = node('ocean-pstore', [ph(), ('reg', u64(PSTORE_CONSOLE, PSTORE_SIZE))])

    # 'xiaomi,sweet' stays only for SweetPlatformExpert's IONameMatch; no
    # 'xiaomi,topaz' / 'qcom,khaje': nothing SD685-specific may match ocean.
    # /product of the real D22AP device tree (MobileGestalt: device class,
    # artwork, ...), when it has been extracted from the user's IPSW into
    # build/ (Apple firmware, never committed). Optional.
    # PRODUCT_OVERRIDES replaces D22AP values that are wrong for this panel.
    product = []
    # OCEAN_CAMERA_FLASH=1 (tools/mkboot-xnu.sh sets it for boot-arg oceantorch=N, N != 0):
    # /product/camera with only "flash", whose presence is MobileGestalt camera-flash
    # (handler 0x19c563598): +[AVFlashlight hasFlashlight] and the Control Center
    # FlashlightModule (UIRequiredDeviceCapabilities camera-flash). The other
    # /product/camera keys stay absent (false), as without the node. docs/flashlight.md.
    camera = [node('camera', [ph(), ('flash', u32(1))])] if CAMERA_FLASH else []
    if os.path.exists(D22AP_ADT):
        r, _ = adt.parse(open(D22AP_ADT, 'rb').read())
        for c in r.children:
            if dict((k, v) for k, f, v in c.props).get('name') == b'product\0':
                props = [(k, PRODUCT_OVERRIDES.get(k, v)) for k, f, v in c.props
                         if not f and k not in ('name', 'AAPL,phandle')]
                if CORNER_RADIUS_PX > 0 and 'display-corner-radius' not in dict(props):
                    props.append(('display-corner-radius', u32(CORNER_RADIUS_PX, DISPLAY_SCALE)))
                product = [node('product', [ph()] + props, camera)]
    else:
        print(f'note: {D22AP_ADT} missing, no /product node', file=sys.stderr)

    r = iosroot_node()
    root = [r] if r is not None else []

    # Qualcomm firmware copied from the phone's own /vendor partitions into
    # build/firmware (git-ignored, never committed): the GPU zap shader
    # (TrustZone PAS 13) and the A5xx CP microcode. xnu reads them from
    # /ocean-firmware (bsd/dev/ocean_gpu.c), and with OCEAN_FW_WCNSS=1 the
    # WCNSS firmware (bsd/dev/ocean_wcnss.c). Optional.
    fw = []
    fw_files = [f for f in FIRMWARE_FILES if os.path.exists(os.path.join(FIRMWARE_DIR, f))]
    if fw_files:
        fw = [node('ocean-firmware', [ph()] + [(f, open(os.path.join(FIRMWARE_DIR, f), 'rb').read())
                                                for f in fw_files])]
    else:
        print(f'note: no firmware in {FIRMWARE_DIR}, no /ocean-firmware node', file=sys.stderr)

    # iPhone X identity (iPhone10,3 / D22AP): the userland is the iPhone X
    # 16.7.16 IPSW, and topaz's kernel (kern_mib.c, SweetPlatformExpert)
    # expects it.
    return node('device-tree', [
        ph(),
        ('compatible', cstr('D22AP') + cstr('iPhone10,3') + cstr('motorola,ocean') +
         cstr('xiaomi,sweet') + cstr('qcom,sdm632') + cstr('AppleARM')),
        ('model', cstr('iPhone10,3')),
        ('target-type', cstr('D22')),
        ('target-sub-type', cstr('D22AP')),
        ('manufacturer', cstr('Apple Inc.')),
        ('#address-cells', u32(2)),
        ('#size-cells', u32(2)),
    ], [chosen, defaults, cpus, arm_io, fbcon, buttons, pram, pstore] + product + fw + root)


# ADT parts left out of mg_hash(): the per-build random seed and nodes no
# MobileGestalt handler reads (docs/mobilegestalt.md section 2): firmware
# blobs, the root image's extent map (changes when iosroot.img is re-pinned),
# the console/panic RAM and the boot framebuffer address.
MG_HASH_SKIP_NODES = ('/ocean-firmware', '/ocean-emmcroot', '/ocean-pstore', '/pram', '/sweet-fbcon')
MG_HASH_SKIP_PROPS = {('/chosen', 'random-seed')}


def mg_hash(root, extra=''):
    """16 hex digits over every node and property of the tree except the
    MG_HASH_SKIP_* ones, in tree order, plus EXTRA (boot-args that change what
    the kernel reports to MobileGestalt, from tools/mkboot-xnu.sh)."""
    h = hashlib.sha256(b'ocean-mg-hash 1\0' + extra.encode() + b'\0')

    def walk(n, path):
        props = [(k, v) for k, f, v in n.props]
        name = dict(props).get('name', b'').rstrip(b'\0').decode()
        path = '' if path is None else path + '/' + name
        if path in MG_HASH_SKIP_NODES:
            return
        h.update(b'N' + (path or '/').encode() + b'\0')
        for k, v in props:
            if k == 'AAPL,phandle' or ((path or '/'), k) in MG_HASH_SKIP_PROPS:
                continue
            h.update(b'P' + k.encode() + b'\0' + struct.pack('<I', len(v)) + v)
        for c in n.children:
            walk(c, path)
    walk(root, None)
    return h.hexdigest()[:16]


if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    tree = build()
    blob = adt.serialize(tree)
    open(sys.argv[1], 'wb').write(blob)
    if '--dump' in sys.argv:
        adt.dump(adt.parse(blob)[0])
    if '--mg-hash' in sys.argv:
        print(mg_hash(tree, os.environ.get('OCEAN_MG_HASH_EXTRA', '')))
    print(f'{sys.argv[1]}: {len(blob)} bytes, {len(tree.children[2].children)} cpus, dram {PHYS_BASE:#x}+{PHYS_END - PHYS_BASE - PANIC_LOG_SIZE:#x}',
          file=sys.stderr)
