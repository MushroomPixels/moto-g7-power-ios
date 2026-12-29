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
| `xnu/patches/2163-ocean-4k-amp-cluster-type.patch` | **The fix for the 4 KiB UI stall.** On the AMP kernel (`__AMP__`, TOPAZ_4K only), a CPU with no ADT `cluster-type` is P, not SMP. Without it the Edge scheduler gave a workqueue width of 0 for every QoS (see the 4 KiB stall section below). |
| `xnu/patches/2164-ocean-workq-width-log.patch` | If a workqueue width is still 0, it falls back to the CPU count, which is never needed on 16 KiB. The kernel prints the widths once (`OCEAN WQ: cpus=...`). Failed workqueue stack or thread creations are logged, rate-limited. |
| `tools/mkadt_ocean.py --eight-cores` (or `OCEAN_EIGHT_CORES=1`) | `/cpus` lists cpu0-3 = Gold 0x100-0x103, `cluster-type` 'P', `l2-cache-id` 0, cpu0 `running`; then cpu4-7 = Silver 0x0-0x3, 'E', `l2-cache-id` 1, `clock-frequency` 800 MHz (descriptive). Without the option the ADT is byte-identical to before (same MobileGestalt hash). |
| `tools/mkboot-xnu.sh` | Boot-arg `cpus=8`, or `OCEAN_EIGHT_CORES=1` (which also turns the default `cpus=4` into `cpus=8`), builds the eight-core ADT. The script refuses a kernel whose `__TEXT` is not at 0xfffffff0... (a 16 KiB kernel would hang the first Silver core). |

### Unchanged on purpose

- **Boot.** The shim still starts xnu on Gold 0x100 with PSCI CPU_ON and turns its own Silver cpu0 off. xnu starts the Silver cores with PSCI CPU_ON from SweetCPU, exactly like the Gold secondaries.
- **Clocks and voltages.** Nothing new is written. Silver keeps the clock ABL left: its RCG (0xb111050/54) reads cfg 0x401 = GPLL0/1 = 800 MHz, as patch 2026's probe logs (`OCEAN CPU: c0 RCG cmd ... cfg ...`). (2165 adds an opt-in Silver PLL step, see "Silver clock" below.)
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

- Since 2163 the 4 KiB kernel never prints `type=SMP`. A CPU without a cluster type in the ADT is P. So with the 4-CPU ADT (step A) all four Gold CPUs print `type=P` too. If Silver CPUs show `type=P`, the eight-core ADT was not used.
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
- **DVFS readings.** 2155's thermal thread and `ocean_cpu_mhz()` time the PMU cycle counter on whatever core they run on. With eight cores the `OCEAN CPU: ... core clock X MHz (cpu N)` / `OCEAN GOLD THERM` MHz value can come from a Silver core (800 MHz) and look like a Gold failure. Check `cpu N` (4-7 = Silver) before acting on it. The probe path is unchanged by 2165; only the deferred `OCEAN SILVER` lines are bound to a cluster.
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

## The 4 KiB stall: a workqueue width of 0 (2163, 2164)

**What the logs show.** In the sampler log of a 4 KiB boot (live log 2026-12-29 09:16), SpringBoard and lsd each
have only two threads: the main thread and one idle workqueue thread parked in `__workq_kernreturn`.
On 16 KiB, SpringBoard has 14 threads. lsd's main thread waits forever in `dispatch_sync` on
`_LSPreferences`' queue. SpringBoard waits for backboardd. Nothing panics or crashes.

**Cause** (high confidence, from the code and the boot log):
1. TOPAZ_4K defines `__ARM_AMP__`, so this kernel runs the Edge scheduler.
2. The Edge scheduler's `qos_max_parallelism()` counts E + P CPUs (only E CPUs for BG and MT).
3. Step A boots with the 4-CPU ADT, which has no `cluster-type`. So `ml_parse_cpu_topology()` leaves
   all four Gold CPUs `CLUSTER_TYPE_SMP`. Our log shows it: `SWEET CPU: topology cpu=0 ... type=SMP`.
   E + P is then 0.
4. The workqueue's `wq_max_parallelism[]` is 0 for every QoS. `workq_constrained_allowance()`
   therefore never admits a constrained (non-overcommit) thread request.
5. Overcommit and manager requests still get a thread. That is the one idle thread in each sampled
   process.
6. Work on a global queue, or on a queue that targets one, never runs. Every `dispatch_sync`, XPC
   reply or MobileGestalt answer behind such work waits forever. This also explains boots 157-159
   (launchd bootstrap and MobileGestalt replies that never come).
7. `bsdthread_ctl(QOS_MAX_PARALLELISM)` also reported 0 to libdispatch.
8. The 16 KiB kernel is not AMP. It runs Clutch, where the width is the number of logical CPUs, so it
   never saw this.

Thread stacks and page sizes were checked and are fine:
- libpthread's `workq_create_threadstack`, `stack_addr_hint` and the guard and `pthread_t` sizes use
  `vm_map_page_size` / `vm_map_page_mask` of the task map, so they are 16 KiB-correct on the 4 KiB
  kernel.
- Its `mach_vm_map` alignment mask is the 4 KiB `page_size - 1`. That is harmless, because the map
  rounds to its own page size.

**Fix.**
- **2163:** on the AMP kernel, a CPU with no (or an unknown) `cluster-type` is P. pset creation
  already treated every non-E CPU as `PSET_AMP_P`. The eight-core ADT and the 16 KiB build are
  unchanged.
- **2164:** a second guard. If a width is still 0, the workqueue uses the CPU count. It also adds
  logging (below).

**What the next 4 KiB boot (step A, cpus=4) should show:**
- `SWEET CPU: topology cpu=0 mpidr=0x100 cluster=0 type=P ...` (not `type=SMP`), and
  `SWEET CPU: cluster 0 type=P cpus=4`.
- Once, at launchd's first `workq_open`:
  `OCEAN WQ: cpus=4 max parallelism UI IN DF UT BG MT 4 4 4 4 0 0 constrained=... max_threads=...`.
  BG and MT are E-only on Edge, so with no E cluster they print
  `OCEAN WQ: qos 1 max parallelism 0, using 4 CPUs` (and qos 2) first and then show 4. If every QoS
  prints such a line, 2163 did not take effect.
- On 16 KiB: `OCEAN WQ: cpus=4 max parallelism ... 4 4 4 4 4 4`, and no fallback lines.
- No `OCEAN WQ: <proc>[pid] thread stack alloc failed` / `thread create failed` lines. If they
  appear, thread creation is a second, separate problem.
- With `sweetsample=SpringBoard,lsd,backboardd`, SpringBoard should have about as many threads as on
  16 KiB (more than 10), and lsd's main thread should no longer sit in `_dispatch_sync_f_slow`.
- After that, the remaining slow MobileGestalt `UniqueDeviceID` lookups (above) are the same as on
  16 KiB.

**Other page-size mismatches where user maps are touched (audit; none is a cause here):**
- `host_page_size()` (osfmk/kern/host.c) returns the kernel PAGE_SIZE, 4 KiB. libSystem's
  `vm_page_size` comes from the commpage `USER_PAGE_SHIFT_64` = 14, which is right.
  `vm_kernel_page_size` is 4 KiB, which is true.
- `map_with_linking_np` (bsd/vm/vm_unix.c) rejects `mwli_page_size != PAGE_SIZE` with
  KERN_INVALID_ARGUMENT and no log. A 16 KiB dyld then takes its fallback path ("expected on some
  devices").
- mach_loader truncates the main thread's stack top with `mach_vm_trunc_page` (4 KiB). The stack
  mapping itself uses the map mask, and pthread's `stack_addr_hint` re-truncates to 16 KiB.
- libpthread `workq_create_threadstack` passes `page_size - 1` (4 KiB) as the `mach_vm_map` mask.
  This is harmless, as noted above.
- Already handled: topaz 0140 (commpage text leaf aligned to a VM page, shared region CS
  enforcement off, 16 KiB code directories accepted) and 2161 (OGPU_ALLOC).
- `hw.pagesize`, mmap/mprotect/msync/mlock, sysv shm segment sizes and the pthread stack paths all
  use `vm_map_page_size` / `vm_map_page_mask`.

## Silver clock (2165; v1 hung boot 179, v2 not booted yet)

**What boot 175 really shows.** All 8 CPUs run. The line
`OCEAN CPU: core clock 19 MHz (cpu 3); c1 RCG cmd 0x2 cfg 0 (src 0 div 0)` is **Gold**, not Silver:
"c1" is Linux cluster 1 = Gold (RCG 0xb011050, PLL 0xb016000), and the line is printed before 2155
switches Gold. Every boot since boot 32 prints the same line, 16 KiB boots included. ABL never clocks
Gold, so Gold sits on XO until our probe. The `c1 PLL 00..2c: 80000007 ... 5e` line is the Gold PLL
locked at L 94 after the switch. **Silver is c0**: RCG 0xb111050, `OCEAN CPU: c0 RCG cmd 0x2 cfg 0x401`
= GPLL0/1 = 800 MHz, as ABL leaves it. So Silver is most likely at 800 MHz, not 19.2. That has never been
measured on a Silver core, which 2165 now does. 800 MHz A53-class cores against 1804 MHz Gold still
explain the fps drop when the Edge scheduler spills work to E.

**Stock plan (device-info/ocean.dts, downstream clock-cpu-sdm632.c; facts only).**
- Speed bin 6: fuse 0xa4124 = 0x624, bits 10:8.
- Silver (c0, CPR4 thread 0 `apc0_pwrcl`), stock rate / CPR ceiling:

  | MHz | L | ceiling |
  |---|---|---|
  | 614.4 | 32 | 720 mV |
  | 883.2 | 46 | 790 mV |
  | 1036.8 | 54 | 865 mV |
  | 1363.2 | 71 | 865 mV |
  | 1536.0 | 80 | 920 mV |
  | 1670.4 | 87 | 990 mV |
  | 1804.8 | 94 | 1065 mV |

  msm_cpufreq table 0 lists the same seven rates. 800 MHz (GPLL0) is not a stock table rate. It is
  what ABL and the stock early init (cfg 0x401) leave the mux at, between corners 1 and 2.
- Gold (thread 1) has the same ceilings: 633.6/720 ... 1401.6/865, 1555.2/920, 1804.8/990.
- **One rail.** CPR4 threads 0 and 1 share `vdd-supply` (PM8953 S5+S6, VDD_APC), and `vdd-cci` is
  thread 0's regulator. So VDD_APC is shared by Silver, Gold and the CCI. With `oceangold=1804` it is
  at 990 mV, which covers Silver up to 1670.4 MHz. With `oceangold=1401` it is at 870 mV, which covers
  Silver up to 1363.2 MHz. 1804.8 MHz needs 1065 mV and is refused: 990 mV is the code's hard limit.
- c0 PLL 0xb116000: same offsets (MODE 0, L 8, ALPHA 0x10, USER_CTL 0x18, CONFIG_CTL 0x20/0x24, TEST_CTL
  0x30/0x34) and same init values (0x200d4828 / 6 / 0x1c000000 / 0x4000) as the Gold PLL. min 614.4 MHz.
  Mux source 5 = PLL, 4 = GPLL0. The stock boot rate is 1363.2 MHz for Silver and 1401.6 MHz for Gold.
- mem-acc: corners 3-6 use setting 2, the same as Gold's. The registers must read 0, as 2155 checks.
- Thermal: Silver has no per-core sensors. TSENS 13 (`cpuss0-usr` / `cpuss0-step`) is the cluster
  sensor; its stock passive trip is 105 C (15 C hysteresis) on Linux cpu0-3.

**CCI / L2.** The `cci RCG cfg 0x403` = GPLL0 with the half-integer divider 3 = /2 = 400 MHz. The stock
CCI table (speed 6) runs 307.2-787.2 MHz on thread 0's rail (403.2 MHz = corner 2, 790 mV), so 400 MHz at
990 mV is safe. It is below what the stock cpufreq->CCI map would pick for fast clusters (691.2 MHz at
Silver 1363.2, 787.2 MHz at Silver 1670.4 / Gold 1804.8), so it may limit cross-cluster and memory
traffic. Raising it needs the CCI alpha PLL (0xb1d0000) and is not done here; GPLL0/1 = 800 MHz would
exceed the stock CCI maximum. The L2s are clocked with their own cluster.

**2165 (v2, after boot 179).**

Boot 179 hung before USB came up and left no log. That boot used 2165 v1 with the default `park`, which
ran in the early probe:
- a cluster-bound measurement (`thread_bind` helper);
- a c0 PLL read at 0xb116000;
- a Silver measurement.

Boot 175, the same setup without 2165, reached the UI. The cause is not known. Suspects: the c0 PLL read
(unclocked or secure registers can hang the bus) and `thread_bind` that early.

v2 changes:
- **The probe path is 2155's again, byte for byte.** Gold measurements are inline, as before.
- **No `oceansilver=` arg means no Silver code at all.** There is no thread, no measurement and no
  register access. Mind the change from v1, where the default was `park`.
- **With the arg (eight-core ADT only):**
  - the probe only starts a thread (`OCEAN SILVER: oceansilver=X: deferred 30 s`);
  - after 30 s (UI, USB and the live log are up), that thread measures on a CPU bound to the Silver
    cluster (`ocean_cluster_mhz()`, 500 ms timeout);
  - it touches no Silver register unless that measurement ran on a Silver CPU;
  - before each new register it reads, it prints a line naming it, so a hang shows the last step.

| boot-arg | effect (30 s after the probe) |
|---|---|
| none (default) | nothing |
| `oceansilver=0` | Silver measurement, then c0 mux read (0xb111050, the register boot 175's probe already read), then c0 PLL dump (0xb116000). No writes |
| `oceansilver=park` | as `0` without the PLL dump; mux to GPLL0/1 only if it is not there already (today: no write) |
| `oceansilver=614\|883\|1036\|1363\|1536\|1670` | park, PLL dump, c0 PLL at that rate if VDD_APC (read back) ≥ its ceiling; then the same thread is the Silver thermal guard |

**Boot plan, one stage per boot.** Keep the boot-175 args (4 KiB kernel, `cpus=8`, `oceangold=1804`)
and change only `oceansilver`:

0. **S-1: no arg.** This must boot exactly like boot 175 and print no `OCEAN SILVER` line at all. If it
   hangs too, 2165 is not the cause of boot 179.
1. **S0: `oceansilver=0`.** In order, read:
   - `OCEAN SILVER: oceansilver=0: deferred 30 s` in the probe;
   - about 30 s later, `... start ..., measuring on a Silver CPU`;
   - `OCEAN SILVER: core clock ~800 MHz on cpu 4..7 (Silver); reading the c0 mux at 0xb111050`;
   - `as found: c0 mux cmd 0x2 cfg 0x401 (src 4 div 1); core clock ~800 MHz on cpu N (Silver)`;
   - `reading the c0 PLL at 0xb116000 (read only)`;
   - `c0 PLL as found 00..34: ...`, the state ABL left (MODE, L, CONFIG_CTL 0x200d4828?);
   - `nothing written`.

   If the log stops after `reading the c0 PLL`, the c0 PLL is not readable from here. Then stop: no PLL
   stages. If Silver measures 19 MHz, the next stage is `park`.
2. **S1: `oceansilver=1036`** (L 54, needs 865 mV). Expect:
   - `OCEAN SILVER: PLL L 54 locked (mode 0x80000007), mux on it after N us; VDD_APC 990 mV >= 865 mV needed`;
   - `on the PLL: ... cfg 0x501 ... core clock 1036 MHz on cpu N (Silver)`;
   - `OCEAN SILVER THERM: cpuss0 ...` every 30 s.
3. **S2: `oceansilver=1363`** (stock boot rate, 865 mV).
4. **S3: `oceansilver=1536`** (920 mV).
5. **S4: `oceansilver=1670`** (990 mV). Only with `oceangold=1804`, which holds VDD_APC at 990 mV.
   Otherwise the code refuses it with `PLL L 87 not started: needs 990 mV`.

Compare the UI fps at each step with boot 175 (12-38) and the 4-core boots (30-44).

**Stop conditions** (go back to the previous stage, or to no arg):
- any of these `OCEAN SILVER` lines: `no Silver CPU ran the counter`, `not started`, `did not lock`,
  `readback`, `mux did not take`, `NOT Silver`, `NOT MEASURED`;
- a log that ends right after an `OCEAN SILVER: reading ...` line;
- a measured rate more than ~3 % off the target;
- `OCEAN SILVER THERM: PARKED` (above 85 C), or a cpuss0 peak above 80 C;
- any panic, hang, watchdog, SError, or a CPU 4-7 that stops answering (e.g. `SGI` / IPI timeouts);
- UI fps lower than at the previous stage.
