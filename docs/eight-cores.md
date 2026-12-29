# All eight cores: the 4 KiB-page kernel

Status: written and built in CI, **not booted yet**.

The 16 KiB kernel (the default) runs on the four Gold cores only (`cpus=4`).
The four Silver cores (Kryo 250 Silver, Cortex-A53 class, MPIDR 0x0-0x3) have
no 16 KiB translation granule (ID_AA64MMFR0 0x1122), so they can only run a
kernel built with 4 KiB pages. ios-topaz already has that build behind
`TOPAZ_4K=1`:
- 0140: 4 KiB pages, compact kernel VA (links at 0xfffffff007004000), and the
  16 KiB-signed iOS shared cache accepted.
- 0141: Gold is the P cluster (boot, pset0) and Silver the E cluster
  (`__ARM_AMP__`, Edge scheduler, two clusters).
- 0142: the early console.

topaz runs iOS 16 that way on all eight cores of its SD685, which has the
same A73/A53 pairing. What ocean adds is listed below.

## What changed

| Where | Change |
|---|---|
| `.github/workflows/xnu.yml` | New `workflow_dispatch` input `pages` = `16k` (default) / `4k`. With `4k` it builds with `TOPAZ_4K=1` in make's environment, keeps its own ccache (`ccache-DEVELOPMENT-4k-...`), compiles `.s` without ccache (the generated `assym.s` offsets change with TOPAZ_4K + AMP, and ccache does not track them), checks that `__TEXT` is at 0xfffffff007004000, and uploads artifact **`xnu-kernel-4k`**. Pushes and the 16k build are unchanged. |
| `xnu/patches/2160-ocean-4k-early-console.patch` | The 4 KiB base maps the Redmi splash buffer at 0x5c000000 (VA=PA, Normal-NC), which is not RAM on ocean. It also never mapped `OCEAN_EARLY_FB_BOOT_VA`, which 2004's early console draws through, so the first breadcrumb after the MMU comes on would have faulted. The 4 KiB build now makes the same TTBR0 and KVA aliases as the 16 KiB build, from 2 MB blocks: three blocks for the splash buffer (0x90000000-0x905fffff, Normal-NC) and the block 0xef000000 with the ramoops zone (Device). The 16 KiB code is unchanged. |
| `xnu/patches/2161-ocean-4k-gpu-user-pages.patch` | On the 4 KiB kernel a 64-bit task's vm_map still uses 16 KiB pages (`mach_loader.c`), so `OGPU_ALLOC` now rounds and aligns to the larger of PAGE_SIZE and the caller's page size (otherwise `OGPU_MAP` would show a task the physical memory next to a 4 KiB buffer). It also fixes TopazAdreno's `table_alloc` (`gpu=1` only), whose 16 KiB-only counter start meant no table chunk was ever allocated on 4 KiB. `ocean_rpm` / `ocean_wcnss` use `trunc_page` instead of a 16 KiB mask. The 16 KiB build gets the same sizes as before. |
| `xnu/patches/2162-ocean-eight-cores-topology-log.patch` | Logging only. SweetCPU prints one `SWEET CPU: topology cpu=` line per CPU and one `SWEET CPU: cluster` line per cluster. `initCPU` adds MIDR_EL1. The GICv2 interface table is `MAX_CPUS` long. |
| `tools/mkadt_ocean.py --eight-cores` (or `OCEAN_EIGHT_CORES=1`) | `/cpus` lists cpu0-3 = Gold 0x100-0x103, `cluster-type` 'P', `l2-cache-id` 0, cpu0 `running`; then cpu4-7 = Silver 0x0-0x3, 'E', `l2-cache-id` 1, `clock-frequency` 800 MHz (descriptive). Without the option the ADT is byte-identical to before (same MobileGestalt hash). |
| `tools/mkboot-xnu.sh` | Boot-arg `cpus=8`, or `OCEAN_EIGHT_CORES=1` (which also turns the default `cpus=4` into `cpus=8`), builds the eight-core ADT. The script refuses a kernel whose `__TEXT` is not at 0xfffffff0... (a 16 KiB kernel would hang the first Silver core). |

### Unchanged on purpose

- **Boot.** The shim still starts xnu on Gold 0x100 with PSCI CPU_ON and turns its own Silver cpu0 off. xnu starts the Silver cores with PSCI CPU_ON from SweetCPU, exactly like the Gold secondaries.
- **Clocks and voltages.** Nothing new is written. Silver keeps the clock ABL left: its RCG (0xb111050/54) reads cfg 0x401 = GPLL0/1 = 800 MHz, as patch 2026's probe logs (`OCEAN CPU: c0 RCG cmd ... cfg ...`). `sweet_cpufreq.c` (2155) is untouched.
- **Physical base and memory.** The base stays 0x92000000. It is 32 MB aligned, so also 2 MB aligned (4 KiB start.s maps 2 MB blocks), and the ADT memory range is the same.
- **Shim and boot image.** The 16 KiB boot_args alignment in `shim/xnu_boot.c` and mkpayload's 32 MB `virt_base` and 16 KiB rounding are multiples of 4 KiB and work as they are.
- **Dev payload.** Its 16 KiB-multiple images work as they are.
- **Userland and SweetSurface.** Userland still sees 16 KiB pages (commpage `USER_PAGE_SHIFT_64` = 14, task maps 16 KiB). So `tools/oceanmetal`'s 16 KiB constants and SweetSurface's `SWEET_UPAGE` (16 KiB on TOPAZ_4K) stay right.

## Audit (16 KiB assumptions, all ocean patches + tools)

**Fine on both page sizes:**
- Every `ml_io_map` in the ocean drivers covers the registers it is used for. io_map rounds to 4 KiB, and no access goes past its mapping: GPU, SMMU, eMMC, keys, torch, touch, backlight, SPMI, cpufreq, wcnss, rpm, GICv2.
- The SMMU tables and imports are already 4 KiB-granular. The framebuffer import at 0x90001000 needs only 4 KiB alignment.
- eMMC is PIO, with no DMA. The USB `UD_SIZE 0x4000` is a fixed layout from `kmem_alloc_contig`.
- WCNSS and zap firmware buffers are `round_page` + contiguous.
- The swap file and compressor use PAGE_SIZE.
- The 32 MB alignment rule (Lessons) is satisfied by 0x92000000.

**Fixed:** 2160 and 2161 above.

## Build

GitHub Actions, workflow `xnu`, Run workflow, `pages` = `4k`:

```
gh workflow run xnu.yml -f pages=4k
gh run download <RUN> -n xnu-kernel-4k -D build/xnu/out-4k-<RUN>/xnu-kernel-4k
```

## Boot recipe

The main session boots; one step at a time.

**Step A: 4 KiB kernel on the Gold cores only.** This separates the page-size risk from the Silver risk:

```
K=build/xnu/out-4k-<RUN>/xnu-kernel-4k/kernel.development.sweet
tools/mkboot-xnu.sh "$K" build/ocean-xnu-4k-gold.img          # default args, cpus=4, 4-CPU ADT
tools/ocean-boot.sh build/ocean-xnu-4k-gold.img
```

**Step B: all eight cores:**

```
OCEAN_EIGHT_CORES=1 tools/mkboot-xnu.sh "$K" build/ocean-xnu-4k-8core.img   # default args with cpus=8
tools/ocean-boot.sh build/ocean-xnu-4k-8core.img
```

- Equivalent: pass your own boot-args with `cpus=8` as the third argument. The ADT switches to `--eight-cores` automatically.
- Keep the `oceangold=` value the main session currently uses. 2155's DVFS is not changed here.

**Fallback (16 KiB, Gold only, as today):**

```
tools/mkboot-xnu.sh build/xnu/out-<N>/xnu-kernel/kernel.development.sweet   # default args, cpus=4
```

The 16 KiB kernel must never get `cpus=8`, and mkboot-xnu refuses it.

The ADT changes only with eight cores. MobileGestalt's ADT hash (`oceanmg=`) then changes, so the dev payload's `mgcache` line rebuilds the cache once. Going back to the 4-CPU ADT changes it back.

## What to look for in the first boot log

**1. Early console (2160).**
- The stage-0 band and breadcrumbs 1-20 on the panel and in pstore, as on 16 KiB.
- If the screen stays black after the shim hand-off and pstore has nothing past `>> handing over to xnu on gold cpu 0x100`, the 4 KiB start.s / early mapping is the first suspect. Compare `debug=` output with the 16 KiB boot.

**2. Page size.** The `TOP` lines (2023/2038) use PAGE_SIZE, so the memory totals should match the 16 KiB boot. `vm_page_size` related lines would show 4096.

**3. CPU topology (2162), before the secondaries start:**

```
SWEET CPU: requested=8 selected=8 (limit=8)
SWEET CPU: topology cpu=0 mpidr=0x100 cluster=0 type=P core=0 l2=0 (boot)
...  cpu=3 mpidr=0x103 ... type=P
SWEET CPU: topology cpu=4 mpidr=0x0 cluster=1 type=E core=0 l2=1
...  cpu=7 mpidr=0x3 ... type=E
SWEET CPU: cluster 0 type=P cpus=4 mask=0xf first=0
SWEET CPU: cluster 1 type=E cpus=4 mask=0xf0 first=4
```

- `type=SMP` would mean the ADT has no cluster types: the eight-core ADT was not used.
- Then for each CPU 1-7:
  - `SWEET CPU: cpu=N CPU_ON target=0x... entry_pa=...` and `PSCI CPU_ON rc=0`
  - `SWEET CPU: cpu=N entered initCPU mpidr=0x... midr=0x...` (Gold 0x51af8002; Silver is a different part number)
  - `came alive; SGI1 OK`
- Finally `SWEET CPU: 8/8 CPUs initialized, SGI1 verified`.

**4. Scheduler.** Later lines from `ml_processor_register` read `cluster_id N cpu_number M is type T`. Every Silver CPU should have its own GICv2 CPU interface bit: the per-CPU GIC init of 2002 runs on each core.

**First panic candidates, most likely first:**

1. **`SWEET CPU: cpu=4 startup timeout (reset/MMU/GIC/SGI)`** or **`PSCI CPU_ON rc=-4/-2`** on the first Silver core.
   - rc -4 (ALREADY_ON) for 0x0 would mean the shim's cpu0 did not finish CPU_OFF.
   - A timeout means the core started but did not reach initCPU. Possible causes: a MMU/TCR value it cannot take, a cache or coherency setting, or its GIC interface not answering SGIs.
   - Next step: `cpus=5` to test one Silver core.
2. **A hang or panic right after the MMU comes on (4 KiB start.s).** An early breadcrumb stops, or pstore ends after the hand-off.
   - 2160's aliases go into the V=P L2 table of L1 index 2. If that table is absent, nothing is mapped and the early console would fault.
   - The topaz 0142 KVA slot check could also fail: the console then turns off quietly at stage 9.
3. **Userland on 4 KiB VM pages.** 0140 turns off code-signing enforcement for the shared region so the 16 KiB-signed cache runs. Look for `disallowing unsupported code signature page shift`, CS_KILLED of launchd or SpringBoard, or `vm_map` / `pmap` panics in `pmap_enter` or `pmap_nest` (shared region nesting on 4 KiB twig sizes).
4. **GPU / OceanMetal (oceangpu).** The SMMU side is 4 KiB already; 2161 covers OGPU_ALLOC. To isolate it, boot with GPU off first.
5. **Scheduling and perf on Silver.** The Edge scheduler with no CLPC keeps work on P and spills to E. A thread pinned to "cpu 0" assumptions should still be on Gold. Silver runs at 800 MHz.

## Risks

- **Errata.** The kernel is built with `-mcpu=cortex-a53`, but nothing is known about Kryo 250 Silver-specific errata (A53 835769/843419 workarounds are not passed to clang/ld). topaz runs the same build on its A53s.
- **DVFS readings.** 2155's thermal thread and `ocean_cpu_mhz()` time the PMU cycle counter on whatever core they run on. With eight cores the `OCEAN CPU: ... core clock X MHz (cpu N)` / `OCEAN GOLD THERM` MHz value can come from a Silver core (800 MHz) and look like a Gold failure. Check `cpu N` (4-7 = Silver) before acting on it. Binding those measurements to a P core needs an edit of `sweet_cpufreq.c`, which is not done here.
- **Shared rail.** VDD_APC is shared by Silver, Gold and CCI. 2155 only raises it, to the Gold corner ceiling (at most 990 mV). That is within Silver's stock range and above what Silver at 800 MHz needs. Nothing here writes a voltage.
- **Thermal.** The thermal guard watches TSENS 5-8 (Gold) only. Silver at 800 MHz is low power.
- **Memory.** 4 KiB pages mean four times as many page-table and VM-page structures. The lean mode's 1.45 GB budget (2037) may be tighter, so watch the `TOP` memory lines and jetsam.
- **Fallback.** The 16 KiB Gold-only kernel and ADT are unchanged and stay the default.

## First boots of the 4 KiB kernel (2026-12-29, CI run 52475614653, Gold only, cpus=4)
- **Boot 157** (dev payload, GPU, `oceangold=1804`): the kernel works. 2160's early aliases hold, 4/4
  Gold CPUs start, 2155 raises VDD_APC to 990 mV and the PLL to 1804 MHz, launchd runs, no panic,
  no CS_KILLED. But the UI never draws: the restarted backboardd's main thread is stuck in
  `_xpc_dyld_image_callback` -> `_xpc_bootstrap_services` (a bundle's dlopen asks launchd for its
  XPC services; no reply), before OceanMetal is ever loaded. SpringBoard waits on backboardd in
  `BKSDisplayGetMainScreenInfo`. The system is idle (6.6 s CPU of 120 s x 4).
- **Boot 158** (default boot-args, software drawing, no payload): Apple logo only, 3 swaps in 12 min.
  SpringBoard's main thread waits on the LaunchServices context lock; its thread 1 waits on lsd
  (`_LSCopyServerStore`).
- **Boot 159** (as 158 + `sweetsample=SpringBoard,lsd,backboardd`): lsd's main thread is stuck in
  libMobileGestalt (a `dispatch_semaphore_wait` under `-[ISDefaults init]`, IconServices): an MG
  answer that never comes. Same idle system.
- So iOS userland stalls on the 4 KiB kernel independently of the GPU: services that wait on another
  process's reply (launchd bootstrap, MobileGestalt) never get it. Next: find which MG question lsd
  waits on (sample more processes, e.g. launchd and the MobileGestalt helper), compare with topaz's
  0150/0151 AMFI patches and its 4 KiB notes; then step B (cpus=8).
- **Boots 161-162 (16 KiB kernel again):** 161 also stalled at the spinner (SpringBoard on the
  LaunchServices lock, lsd in the same MobileGestalt path); 162 reached the lock screen, home and
  Settings normally, lsd idle in `_LSServerMain`. So the 4 KiB boots left persistent work behind
  (most likely a LaunchServices database rebuild), which finished during 161.
- **Why lsd crawls** (static analysis of 20H392, docs/mobilegestalt.md): `-[ISDefaults init]` asks
  MobileGestalt `UniqueDeviceID`. With no `/product udid-version`, MG builds the old-style UDID from
  `WifiAddress` / `BluetoothAddress`; our ADT has no `/chosen mac-address-wifi0` /
  `mac-address-bluetooth0` and no wlan node, so each lookup waits up to ~5 s for an
  IONetworkController match that never comes, and the NULL result is not cached. Every LS rebuild
  step that calls it pays that. Fix candidates: `/chosen mac-address-wifi0` + `mac-address-bluetooth0`
  (fixed locally administered values) in tools/mkadt_ocean.py, or `/product udid-version = 1`. Both
  change the ADT hash (the payload's mgcache step rebuilds the MG cache once) and the UDID.
- Still open for 4 KiB: whether the stall is only that slow rebuild (a longer 4 KiB boot would
  finish) or something 4 KiB-specific restarts it on every 4 KiB boot.
