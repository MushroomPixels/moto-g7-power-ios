# GPU security: isolating /dev/oceangpu clients, access control, and the bring-up hacks

Status 2026-12-28. The kernel patches **2096** (per-client GPU page tables, CP_PROTECT, read-only CP
pages, two self-tests) and **2097** (allowlist hardening, isolation required for non-root) are in
`xnu/patches/`. They are syntax-checked only: XNU cannot be built on Linux, and they have not been
booted. Facts about the hardware come from mainline Linux (`a5xx_gpu.c`, `adreno_gpu.h`,
`qcom_iommu.c`) and downstream kgsl (`adreno_a5xx.c`, `kgsl_iommu.c`). No code was copied from them.
Register and packet names come from Mesa's `a5xx.xml` and `adreno_pm4.xml` (MIT, `build/mesa`).
Labels: **[HW]** seen on this phone, **[src]** from those sources, **[UNVERIFIED]** still to be
checked on the phone. This note supersedes the paragraph "No isolation on the GPU" and the allowlist
rules in docs/gpu-uapi.md "Access and clients", which describe kernels before 2096.

## 1. What was wrong before 2096

Found by reading `bsd/dev/ocean_gpu.c` and `ocean_gpudev.c` at 2094.

| # | Finding | Consequence |
| --- | --- | --- |
| F1 | **CP_PROTECT was never programmed.** No write to 0x880-0x8a0 anywhere, and the zap shader does not set it either (it would not survive `og_recover`'s soft reset anyway). | An IB could `PKT4` any GPU register. That includes the GPU SMMU's context bank 0, whose registers sit at dword 0x12000 of the GPU register space (0x1c48000) [src: kgsl protects 0x10000 + 0x8000 for exactly this reason]. Rewriting TTBR0 or clearing SCTLR.M gives the GPU all of RAM. Also: CP_RB_BASE, the microcode base, RBBM_SW_RESET, the interrupt mask. |
| F2 | **One shared table.** Every client's buffers and imports were identity-mapped (or VA-mapped) into CB0's single table. | Any client's command buffer could read and write every other client's buffers and IOSurfaces (backboardd's frames, for example), and the kernel's GPU buffers. docs/gpu-uapi.md said so. |
| F3 | **The ring and the microcode were mapped writable** in that table. | `CP_MEM_WRITE` into the PM4/PFP microcode, or into ring dwords the CP has not fetched yet, runs the attacker's code in the CP's privileged context. With F1 that is the same as kernel memory access. |
| F4 | The allowlist accepted any platform binary with an allowlisted identifier, and on this port every signed binary on the root filesystem is a platform binary. **/private/var is on the root filesystem** (no data volume: `mount: data volume missing` in every boot log [HW]). | User `mobile` can write a binary to `/private/var/mobile`, ad-hoc sign it as `com.apple.backboardd` (or as `ogpu-api2`: with `oceangpuallow=1` the test identifiers counted too) and open the GPU. |
| F5 | SWEET AMFI allows every `DYLD_` variable (`SWEET_AMFI_DYLD_ALLOW_ALL`). | `mobile` can run the genuine `/usr/libexec/backboardd` with its own `DYLD_INSERT_LIBRARIES`, so identifier, signature and path are all right while the code is the attacker's. |
| F6 | SWEET AMFI attaches the entitlements of every signature, ad-hoc ones included, without checking who signed it. | `com.ocean.gpu` is not a security boundary on this port: anyone who can sign a binary can give it the entitlement. |

F1-F3 are fixed in 2096. F4 and F5 are fixed for the allowlist in 2097. F6 is documented. Fixing it
needs a trust cache or a signer check in SWEET AMFI (section 4.3).

## 2. Threat model

**Assets.** Kernel memory and all of RAM. Other processes' GPU buffers and IOSurfaces, among them the
compositor's frames and what is on the screen. The integrity of the GPU itself: the CP microcode, the
ring and the SMMU configuration.

**Who can reach /dev/oceangpu.** Root, the `com.ocean.gpu` entitlement, and with `oceangpuallow=1`
backboardd (sections 4 and 5).

**Attacker.** Code running as a non-root user, for example `mobile`. Two cases:
1. Code that got into an allowed client, such as a bug in backboardd's CoreAnimation path exploited
   through a crafted layer, or a library loaded into it.
2. Code that tries to become a client (sections 1 F4-F6, 4).

**Goals, in order.**
1. A GPU client must never get memory access beyond its own buffers and imports. That rules out
   other clients' memory, the kernel's memory, the CP's microcode, ring and registers, and the SMMU.
   This holds whoever the client is, so a mistake in access control costs GPU access, not the
   kernel. **2096 provides this when the boot has `oceansmmu=1` and the default `oceangpuiso`.**
2. Only intended clients get access. **2097 provides this for the allowlist. The entitlement rule is
   still as weak as SWEET AMFI (F6).**
3. Denial of service (hanging the GPU, filling the global buffer limits) is **out of scope**. Any
   client can hang the GPU. Recovery (`oceanrecover=1`) then aborts every client's in-flight work.

**Trusted.** Root, which by design gets everything (it can write `kern.exec_inject`, load boot-args
and so on). The kernel. TrustZone, which owns the SMMU's global registers and context bank 2.

## 3. Design (patch 2096)

### 3.1 Choice: hardware page tables, not command-stream validation

The goal offered two options: per-client page tables, or validating every GPU address in a submit
(the IB and its relocations). **Validation was rejected.**
- A PM4 stream does not list its addresses. They are in packets (`CP_MEM_WRITE`, `CP_EVENT_WRITE`,
  `CP_INDIRECT_BUFFER`, `CP_SET_DRAW_STATE` groups that point at more IBs, `CP_LOAD_STATE4` sources),
  in register values (RB_MRT base, VSC/LRZ buffers, the UCHE trap base), in memory the stream only
  points at (texture, sampler, UBO and SSBO descriptors), and in shader code (`ldg`/`stg`, bindless
  access).
- The stream can also change itself: `CP_MEM_TO_REG`, `CP_REG_RMW`, conditional execution, and IB2s
  written by an earlier IB or by a shader.
- A kernel parser would have to understand all of that and keep every buffer the stream depends on
  from changing between the check and the execution.
- Relocation lists would mean trusting userland to report its addresses, which is exactly what an
  attacker would lie about.
- The SMMU is the only enforcement point that sees every GPU memory access, whatever produced the
  address.

### 3.2 Per-client page tables, switched by the CPU

- **Tables.** `ocean_gpu_pt_create` builds a 32-bit LPAE table per open (same format and PTE bits as
  docs/gpu-smmu-notes.md). The level-2 and level-3 tables are found through their physical addresses
  (`phystokv`), so a table is a small struct.
  - The kernel's table `og_ptk` holds the ring, the fence page, the microcode, the kernel self-tests'
    buffers and the display copy's IB slots and framebuffer import.
  - A client table holds the CP's pages plus that client's own buffers and imports, and nothing else.
    `od_buf[].pt` records which table a buffer is in. The reap unmaps it from there.
- **Switch.** The CPU points CB0's TTBR0 at one table at a time (`og_pt_cur`).
  - Before a submit whose table is not the current one, `og_pt_switch_locked` waits until every queued
    submit has passed its fence.
  - It then waits until the hardware is idle: `CP_RB_RPTR == WPTR` and `RBBM_STATUS` showing nothing
    but HI_BUSY (bit 0), which is mainline's idle test [src].
  - Then it writes TTBR0, runs TLBIALL and polls TLBSYNC.
  - The ring then gets `UCHE_CACHE_INVALIDATE_MIN/MAX = 0, UCHE_CACHE_INVALIDATE = 0x12` (the sequence
    every M5-style stream starts with, `0x480e9185 0 0 0 0 0x12`) before the new table's first IB, so
    no cache line tagged with the previous table's addresses is used.
  - A recovery leaves the CP running nothing (`og_reset_clean`), so no wait is needed after one.
- **Why the CPU switches and not the CP.** kgsl switches tables from the ring with
  `CP_SMMU_TABLE_UPDATE` (opcode 0x53), wrapped in `CP_SET_PROTECTED_MODE` 0/1 [src]. That was not
  used here, for three reasons:
  - On this SoC TrustZone owns the SMMU's global space, and mainline drives this GPU's SMMU with
    `qcom_iommu`, which has no per-process tables at all.
  - Mesa documents the packet's TTBR operand for the AArch64 table format, while CB0 here reports
    AArch32 LPAE (FSR FORMAT = 01 [HW]).
  - Whether the A530 microcode can write CB0 through the GPU's own AHB path on this phone is unknown.
  
  A wrong guess hangs the CP inside the ring, where recovery cannot tell whose fault it was. The CPU
  switch uses only register writes that boots 79-104 already make. Its cost is a drain each time the
  table changes. Section 7 has the upgrade path.
- **Fences are not trusted for the switch.** The fence page must be writable in every table, because
  the CP writes `CACHE_FLUSH_TS` through the current table. A client's IB can therefore write a later
  fence value and keep running. A switch on the fence alone would then run that IB with the next
  client's table. So the switch also requires the hardware to be idle. An IB still busy 100 ms after
  its fence is handled as a hang (`og_hang_decode`, then recovery or the GPU marked hung).
- **Lifetime.** At close, the client's buffers go to the zombie list as before, and its table goes to
  `od_ptz` with the last queued sequence number. `od_reap` frees the table once that number has
  retired and no buffer is mapped in it any more. If TTBR0 still points at it, the kernel's table goes
  in first (after the idle wait). A hung GPU keeps everything, as before.
- **The VA window** (0x10000000-0x3fffffff) is still one numbering across tables: no two live imports
  share an address, which keeps FREE/reap simple. It is now handed out next-fit, so a range given back
  is not reused at once.
- **Read-only CP pages** (`oceangpuiso` bit 1). The ring and both microcode buffers get AP[2]
  (`PTE | 0x80`) in every table, the kernel's included. The CP only reads them: the ring has no RPTR
  shadow (`CP_RB_CNTL` bit 27 set [HW]). The fence page stays writable, and so do the kernel's scratch
  words in it (+0x40, +0x200: self-tests only).
- **The display's GPU copy (2092).** The copy has to read a client's imported surface, which is now
  mapped only in that client's table. So the copy runs with the surface owner's table, and
  `od_fbc_bind` maps the copy's IB slots and the framebuffer into that one table.
  - That client's IBs can then write those slots and the framebuffer. This gives it nothing new: the
    copy runs with its own table, and the compositor draws the screen anyway.
  - Only one table holds them at a time. A copy for a second client's surface gets EBUSY, so the
    display uses the CPU copy for it, until the first client's table is freed. The first client
    therefore cannot rewrite an IB that runs with another client's table.
  - In steady state (backboardd only) the copy and backboardd's frames share a table, so the display
    path never waits for a switch.

### 3.3 CP_PROTECT (`og_protect_set`, in `og_cp_regs`, so again after every soft reset)

Entry format [src, mainline and kgsl agree]: `TRAP_READ << 30 | TRAP_WRITE << 29 | log2(len) << 24 |
(dword << 2) & 0xfffff`, the range aligned to its length. `CP_PROTECT_CNTL` (0x8a0) is set to 7.
- Mesa's `adreno_cp_protect` documents BASE_ADDR as bits 16:0 instead [UNVERIFIED which one is right].
- Both Linux drivers run on this hardware, so `<< 2` is used. Self-test 1 settles the question.

| entry | dwords | what |
| --- | --- | --- |
| 0-5 | 0x004-0x0bf | RBBM: soft reset 0x43, interrupt mask/clear 0x37/0x38, clock and power control |
| 6 | 0xf800-0xf80f | RBBM_SECVID_TSB (trusted base / size / control) |
| 7 | 0xf400-0xf401 | RBBM_SECVID_TRUST_CNTL |
| 8 | 0x800-0x83f | CP: RB base / control / pointers, ME/PFP control, microcode bases |
| 9 | 0x840-0x847 | CP |
| 10 | 0x880-0x89f | CP_PROTECT[0..31] themselves |
| 11 | 0xaa0 | CP |
| 12, 13 | 0xcc0, 0xcf0-0xcf1 | RB |
| 14, 15 | 0xe68-0xe7f | VPC |
| 16 | 0xe80-0xe8f | UCHE: address mode, trap base, GMEM range (set once by `og_cp_regs`) |
| 17 | 0x10000-0x17fff | the GPU SMMU (0x1c40000-0x1c5ffff), context banks included |
| 18 | 0x8a0 | **CP_PROTECT_CNTL itself**: not in the stock list, which covers 0x880-0x89f only. Added because an IB that clears it would switch all protection off |

- **Stream audit.** Every register that our command streams write was decoded:
  - `ocean_tri_stream.h` (the M5 stream) packet by packet;
  - `od_fbc_emit` (the display copy);
  - the 156 `REG5_*` registers of `tools/metalsh/ocean_a5xx_regs.h`, which OceanMetal's emitters use;
  - every literal register in `tools/oceanmetal` and `tools/oceangpu`.
  
  None falls in a protected range. The UCHE writes the streams do make (0xe91-0xe95, the cache
  invalidate) are just past entry 16. `CP_REG_TO_MEM` / `CP_MEM_TO_REG` / `CP_REG_RMW` are not used.
  So OceanMetal and the kernel's streams should run unchanged [UNVERIFIED until booted]. A stream
  that does hit a range faults with `CP protected register` in the hang decode and is recovered.
- **Kernel writes** go over AHB from the CPU and are not affected. The ring's own privileged packets
  (`CP_ME_INIT`, `CP_SET_SECURE_MODE`) run as microcode, as in kgsl, which sets protection before
  them too.
- **Boot log:** `OCEAN GPU: CP_PROTECT: 19 ranges (...), CP_PROTECT_CNTL 0x7, 0 entries read back
  wrong`.

### 3.4 Boot-arg `oceangpuiso` (default 7)

| bit | meaning |
| --- | --- |
| 0 (1) | per-client GPU page tables (needs `oceansmmu=1`) |
| 1 (2) | ring and microcode read-only for the GPU |
| 2 (4) | CP_PROTECT |
| 3 (8) | protection self-test at boot (needs `oceanrecover=1`) |

`oceangpuiso=0` gives the behaviour before 2096. It is the escape hatch if something regresses:
`oceangpuiso=5` drops only the read-only CP pages, `=3` only CP_PROTECT. Without bits 0 and 2 the
kernel refuses non-root clients (2097) unless `oceangpuallow` bit 2 is set too.

### 3.5 Self-tests

- **Protection** (`oceangpuiso` bit 3, `oceanrecover=1`; `ocean_gpu_protect_test`). Two kernel IBs
  try to write CP_PROTECT[30], an unused entry. The value they write would protect only register
  0x8a1, so it is harmless if it lands. The first IB writes directly. The second first issues
  `CP_SET_PROTECTED_MODE(0)` (opcode 0x5f), the packet kgsl puts in the ring around its table switch.
  Each test passes when the entry still reads 0, normally with a protect fault and a recovery. Test 2
  is the one that matters for goal 1: if an IB could leave protected mode, CP_PROTECT would be worth
  nothing [UNVERIFIED].
- **Isolation** (`oceansmmu=3`, next to the old fault test; `od_isotest`). Tables A and B. An IB in A
  `CP_MEM_WRITE`s into a page mapped only in B, then into its own page. Expected result: a translation
  fault at B's page, B unchanged, A's marker written. Then an IB in B writes B's page. The fault test
  of boot 81 showed that such a fault drops the write and lets the submit finish [HW].

## 4. Access control (patch 2097)

### 4.1 Rules, in order (`od_access`)

1. **Root**: always. Root can already do anything to the kernel.
2. **Isolation gate**: everyone else needs `ocean_gpu_iso_on() && ocean_gpu_protect_on()`, i.e.
   `oceansmmu=1` and `oceangpuiso` bits 0 and 2. `oceangpuallow` bit 2 (value 4) lifts this, for
   **bring-up only**. Every open admitted that way logs `NO GPU isolation (oceangpuallow&4)`.
3. **Entitlement** `com.ocean.gpu`: unchanged. On this port it only keeps out code that cannot sign
   itself (F6).
4. **Allowlist** (`oceangpuallow` bit 0): `com.apple.backboardd` only. All of these must hold:
   - the identifier from the code directory (`csproc_get_identity`);
   - a valid signature (`CS_VALID`);
   - a platform binary;
   - the executable (`proc_getexecutablevnode` + `vn_getpath`) must be `/usr/libexec/backboardd`,
     a regular file owned by root and not writable by group or others. This closes F4: a copy
     under `/private/var` has another path;
   - the process must have been **spawned by launchd** (`proc_original_ppid == 1`, which unlike
     `p_ppid` does not change when the parent dies). This closes F5 for backboardd: mobile can exec
     backboardd with its own `DYLD_INSERT_LIBRARIES`, but cannot make launchd do it. `launchctl` is
     not on the image, and the payload's `kern.exec_inject` is a root-only sysctl.
5. **TEST ONLY** (`oceangpuallow=3`, bit 1): `mtl-probe`, `ogpu-test`, `ogpu-api2`, `ogpu-pipe`,
   from any path and any signature. Anyone who can sign a binary can claim these names.
   - The boot line says `TEST ONLY (oceangpuallow&2): any binary signed as ... from anywhere`.
   - Every open line says `TEST CLIENT (oceangpuallow&2: any binary signed with this identifier
     gets in)`.
   - Never use this on a phone other people use.
   - Since 2097, `oceangpuallow=1` **refuses** these identifiers, also from the root filesystem.
     Before, it accepted them from any platform binary, which with F4 meant from anything mobile
     signed.

### 4.2 Can the allowlist still be abused?

- **Replacing /usr/libexec/backboardd**, or `launchd`'s plist for it, needs root, which is trusted.
- **Injecting into the real backboardd.**
  - Through the environment: only launchd sets it (the plist, or root's `kern.exec_inject`).
  - Through `task_for_pid` / `ptrace`: an ad-hoc binary can grant itself the `task_for_pid-allow`
    or `get-task-allow` style entitlements (F6), and backboardd runs as the same uid as mobile apps
    (501). So a mobile attacker with code execution can probably still take over backboardd's task
    [UNVERIFIED: depends on what our task_for_pid policy checks].
  - This is the main remaining hole in goal 2. It is also why goal 1 matters: even then, the
    attacker gets backboardd's own GPU memory (its frames and the screen), not the kernel's.
- **Hard links**: a hard link to the real binary is the real binary. One to another file has another
  vnode, whose path the check sees.
- **Path spoofing**: `vn_getpath` returns the name cache path of the text vnode itself, not
  something the process controls.
- **Forking after the open**: a child shares the descriptor and the client. That is by design, as
  before.

### 4.3 What it takes to make the entitlement real (proposal, not done)

- SWEET AMFI should honour entitlements only for code directories whose cdhash is in a kernel trust
  cache. Build the cache from our own signed binaries, the way `kern_trustcache.c` loads the static
  one. Alternatively, it can check a signer certificate we control.
- `SWEET_AMFI_DYLD_ALLOW_ALL` should become "DYLD_ variables only for processes started by root /
  launchd". The kernel's own `exec_inject` path stays.
- With that, the allowlist can go: backboardd gets its access from an entitlement that its real,
  trust-cached signature carries, the way Apple's GPU drivers check their IOGPU user-client
  entitlements (read the actual names from backboardd's entitlement blob).

## 5. Bring-up knobs on the `--m9` path, and their production replacements

Everything here is in `tools/ocean-devpayload.sh --m9`, `tools/oceandev/*`, `tools/oceanmetal/*` and
the M9 boot-args (docs/m9-bringup.md). The kernel needs none of these for 2096/2097.

| # | Hack (what it is) | Why it exists | Risk today | Production replacement |
| --- | --- | --- | --- | --- |
| H1 | **`kern.exec_inject` + `DYLD_INSERT_LIBRARIES`** (topaz 0919 in `kern_exec.c`): the kernel adds `DYLD_INSERT_LIBRARIES=/private/var/ocean/dev/lib/ocean-caenv.dylib` to backboardd's environment at exec | the only way to get environment variables into backboardd without changing the root (no launchctl, CFPreferences ignored on customer builds) | needs `SWEET_AMFI_DYLD_ALLOW_ALL` (F5): every process may be injected by whoever starts it | not needed once H2-H5 are gone. If an environment is still needed: `EnvironmentVariables` in backboardd's launchd plist on a signed system volume. Then restrict DYLD_ variables (4.3) |
| H2 | **`ocean-caenv.dylib`** `setenv`s CoreAnimation debug options in its constructor: `CA_FORCE_GENERIC_SHADERS` / `CA_DISABLE_GENERIC_SHADERS`, `CA_DISABLE_PRECOMPILED_PIPELINES`, `CA_DISABLE_TILE_SHADERS`, `CA_DISABLE_INPLACE_SHADERS`, `CA_DISABLE_FRAMEBUFFER_COMPRESSION`, `CA_FORCE_RESOURCE_SYNC`, `CA_DISABLE_DIRTY_REGIONS`, `CA_DISABLE_ACCELERATED_HDR`, `CA_DISABLE_HDR_PREWARM`, `CA_DISABLE_APL_FILTER`, `CA_DISABLE_TONEMAPPING` | CA picks paths that assume an Apple GPU (AGX pipelinelib, imageblocks, lossless compression, HDR/APL compute) | debug options in a production compositor. Behaviour comes from static analysis only | CA should pick the right paths itself from what the device reports: (a) OceanMetal's `MTLDevice` answers `supportsFamily:` / feature queries truthfully (no Apple families, no imageblocks or tile shaders, no lossless compression, no raster order groups), so CA never asks for them. (b) MobileGestalt capability answers for this device class (the GPU / HDR / display-capability keys that QuartzCore's init reads: identify them in the disassembly first) say "no HDR, no EDR, no extended range". (c) `FORCE_RESOURCE_SYNC` goes once the driver's hazard tracking and `finish_image` completion are proven. (d) `DISABLE_DIRTY_REGIONS` goes once CA reuses its swap surfaces (m9 section 13). (e) Generic vs specialised shaders goes once the shader cache covers CA's variant set (metalsh mkcache, fc-miss loop) |
| H3 | **CA's global feature flag poke**: `om_ca_runtime_pipelines` (objects.c) `dlsym`s `CARenderSetGlobalFeatureFlags` and ORs in 0x100000 ("compile pipelines at run time") at device creation and every `newCommandQueue` | without it CA's generic pipelines are nil without an AGX pipelinelib, and CA asserts (boot 94) | writes private CA state from a GPU driver, depends on the 20H392 layout | ship a pipeline library in the format CA loads (`load_pipeline_state`) for our device, built offline from default.metallib, so the normal path finds pipelines. Or find the supported switch that sets the flag on non-AGX devices, if there is one. Until then, keep the poke but only in the signed system plugin, not via injection |
| H4 | **The gate** `OCEANMETAL_ALLPROCS=1` (env, via H2) / boot-arg `oceanmetal=1` or `=2`: OceanMetal registers its `MTLDevice` only in mtl-probe and in processes that ask | keeps SpringBoard, UIKit and apps on the CPU while the driver is young | one CA client only | the device registers in every process. The kernel's isolation (2096) makes that safe for memory. Before that, per-process GPU clients need the IOKit user client (H8) and per-client limits (DoS) |
| H5 | **Dev payload**: md0 (HFS image) mounted read-only on `/private/var/ocean/dev`. `/System/Library/Extensions/OceanMetal.bundle` is a symlink into it. `OCEANMETAL_BUNDLE` env | no root-image rebuild per driver change | backboardd can win the race with the mount (m9 section 1). Code from a non-system volume in the compositor | the bundle on the system volume, signed and in the trust cache. Metal's own `MetalPluginName` lookup then finds it at first use, with no race |
| H6 | **`waitgpu` + `kickstart com.apple.backboardd`**: the loader waits for /dev/oceangpu, then SIGTERMs backboardd so launchd restarts it with the injection | the GPU comes up after launchd started backboardd (boot 94), and options are read once per process | a full display-server restart early in every boot; SpringBoard reconnects | bring the GPU up before userland: `ocean_gpu_start` runs in a kernel thread today; finish M3/M4 before launchd starts the display services, or have the IOKit service match only once the GPU is ready, so Metal's device list is right from the first start |
| H7 | **Crash guard** (`om_guard.c`): a record in `/private/var/tmp/oceanmetal-guard-backboardd.txt` (mode 0666, directory 1777), 2 early deaths per boot disable the device. **Loader watch**: 4 restarts in 15 min remove the injection | a broken driver must not lock the UI | world-writable state: any user can disable the GPU compositor (DoS) or clear the failure count | keep a guard, but with root-only state (e.g. a root-owned file under `/private/var/db`, or a kernel counter readable through the device). Long term the driver must not crash backboardd: errors become `MTLCommandBufferStatusError` |
| H8 | **`/dev/oceangpu` ioctls instead of an IOKit user client** (docs/gpu-uapi.md: `mmap` refuses character devices, and a user client means a new C++ class) | fast bring-up | no IOGPU-style surface sharing; Metal's standard `IOGPU` paths are not used | an `IOAccelerator` subclass on the `IOAcceleratorES` service (the plan in docs/metal-driver-plan.md) whose user clients are per task: `clientMemoryForType` for mappings, one GPU page table per user client (2096's `ocean_gpu_pt_*` already has that shape), access through the user client's entitlement check (4.3) |
| H9 | `oceangpuallow=1` allowlist (2086/2097) | backboardd cannot carry `com.ocean.gpu` | section 4.2 | entitlement from a trust-cached signature (4.3) or the H8 user client's own entitlement |
| H10 | `oceangpuallow=3` test identifiers, `oceangpuallow&4` no-isolation mode | tests as `mobile` from the dev payload; boots without the SMMU | anyone can sign as a test client | never in a release boot-arg set. `mkboot-xnu.sh` could refuse `oceangpuallow=3` without `--test` |
| H11 | `OCEANMETAL_DUMP=1`, `OCEANMETAL_FRAMELOG_S=10` in the M9 environment | observability | log volume, frame readback cost | off by default. Kept as debug options |
| H12 | other M9 boot-args that are not GPU: `sweetnull=SpringBoard`, `oceanlean=1`, `sweetnoexec=...`, `launchd_unsecure_cache=1`, `unentitled_ios_sim_launch=1`, `rootrw=1` | bring-up of the rest of iOS | outside this note | each needs its own exit plan (PORTING-PLAN.md) |

## 6. Residual risks of 2096/2097

1. **Not built, not booted.** Syntax-checked with stub headers on Linux only. It needs the CI build
   and boots A-C below.
2. **CP_SET_PROTECTED_MODE in an IB.** If self-test 2 fails, an IB can leave protected mode and write
   the SMMU, and CP_PROTECT protects nothing. The fix would then be to refuse that opcode, which needs
   stream parsing (3.1, impossible in general), or to rely on the microcode.
3. **CP_PROTECT base encoding** (Linux `<< 2` vs Mesa bits 16:0). Self-test 1 and the read-back
   check show it. If it is wrong, every entry protects the wrong range. Most likely symptom: a protect
   fault in the first M4 self-test (RBBM 0x04.. would become 0x01..).
4. **Read-only ring / microcode.** If the CP writes into either (unknown, not expected), the first
   submit after the SMMU turns on takes a permission fault. Boot with `oceangpuiso=5`.
5. **The switch costs a full drain** when the table changes. Two GPU clients alternating (backboardd
   plus mtl-probe) serialise. The display copy runs in backboardd's table, so steady state has no
   switches. `og_pt_switches` and the first 8 switches are logged.
6. **Fence forgery** by a client only affects ordering and liveness. A table switch needs hardware
   idle, and a buffer is unmapped and the TLB invalidated before its memory is freed. Left over: a
   write already translated and in flight at the moment of the TLB sync could still land in a page
   being freed. That needs the client's own buffer freed under a forged fence, and the window is
   tiny. A full fix is per-client fence slots plus the CP-side switch (section 7).
7. **GMEM and other on-chip state are not cleared** between clients. A client that reads GMEM
   without writing it first could see the previous client's tiles (an information leak, no write).
   kgsl has the same property [src]. Fix if needed: a GMEM clear blit on switch.
8. **UCHE invalidate only.** The CCU and the VFD/TP caches are flushed by each IB's `CACHE_FLUSH_TS`
   and by the streams themselves. The ring's invalidate is assumed to be enough [UNVERIFIED].
9. **The framebuffer and the copy's IB slots** are writable by the display client (by design,
   3.2).
10. **DoS**: GPU hangs, the global 256-handle / 128 MB limits, and the 8 minors are not per client.
11. **Path check**: if `vn_getpath` reports backboardd under another name (a firmlink, say), it is
    refused, and the refusal line names the path it saw. Fix the table entry then.
12. **Entitlements** (F6) and **task_for_pid** into backboardd (4.2) remain the weak points of goal 2.

## 7. Later: switching tables from the CP

To drop the drain, the ring would do the switch itself.
- The sequence: `CP_SET_PROTECTED_MODE(0)`, `CP_SMMU_TABLE_UPDATE` (TTBR0 lo, TTBR0 hi | ASID << 16,
  CONTEXTIDR, context bank), `CP_WAIT_FOR_ME`, a UCHE invalidate, `CP_SET_PROTECTED_MODE(1)`
  [src: kgsl's a5xx sequence; layout from Mesa].
- Then per-client ASIDs, so the TLB is not flushed every time.
- Experiments needed first, each with `oceanrecover=1`:
  1. Does the packet work with CB0 in AArch32 LPAE format? Test it with an identical copy of the
     kernel table.
  2. Does TrustZone let the GPU master write CB0?
  3. Is the packet refused from an IB? It must be.
- The CPU-switch code stays as the fallback.

## 8. Test steps (all on the phone; nothing here was run)

0. **Build**: CI with 2096 and 2097 on top of 2094. Check that `ocean_gpu.c` and `ocean_gpudev.c`
   compile. Watch for `phystokv` / `proc_getexecutablevnode` declarations, `KMA_NONE` and
   `kalloc_type`.
1. **Boot A, self-tests only** (no payload): `oceangpu=6 oceansmmu=3 oceanrecover=1 oceangpuiso=15
   oceanfbgpu=1`. Expect, in order:
   - `CP_PROTECT: 19 ranges ..., CP_PROTECT_CNTL 0x7, 0 entries read back wrong`
   - `SMMU: one GPU page table per /dev/oceangpu client, switched by the CPU between submits
     (oceangpuiso=0xf); ring and microcode read-only for the GPU`
   - the M4 and API 2 self-tests pass as before
   - `protection self-test 1 (...): ... PASS (refused, protect fault, recovered)`, the same for 2,
     then `2 of 2 passed`
   - import self-test PASS, the M5 triangle and the panel triangle, the fault test as before
   - `isolation self-test: ... PASS`, with `page-table switch` lines 0 -> A -> B, and `client table
     N freed` twice
   - `/dev/oceangpu isolation: one GPU page table per client, CP_PROTECT on; non-root clients
     allowed as above`
   - display copy self-test PASS
   
   A failure in any of them: boot again with `oceangpuiso=0` (old behaviour) to confirm it comes from
   2096, then bisect the bits: 1, 3, 5, 7.
2. **Boot B, M9** (docs/m9-bringup.md boot-args, default `oceangpuiso`). Expect:
   - `client N opened by pid P (backboardd, uid 501): allowed: allowlist (oceangpuallow=1):
     identifier com.apple.backboardd, platform binary at /usr/libexec/backboardd, spawned by
     launchd; ... GPU page table: its own`
   - with `oceanfbgpu=1`, one `GPU copy: IB slots ... mapped into the surface owner's GPU page table`
   - frames as before, frame times within noise of boot 104 (the switch must not show up in steady
     state)
3. **Boot C, refusals** (as root on the shell or the loader, with `oceangpuallow=1`):
   - copy `/usr/libexec/backboardd` to `/private/var/tmp/bb` and run it as mobile: refused with
     `executable /private/var/tmp/bb, not /usr/libexec/backboardd`;
   - run `/usr/libexec/backboardd` as mobile from a shell: refused with `not spawned by launchd`;
   - an `ogpu-api2` as mobile: refused with `test client: only with oceangpuallow=3`;
   - `oceangpuallow=3`: admitted with `TEST CLIENT`;
   - `oceangpuiso=0` with `oceangpuallow=1`: backboardd refused with `no GPU isolation`;
     `oceangpuallow=5`: admitted with `NO GPU isolation`.
4. **Two-client test** (a user-space version of the isolation self-test; to be written, for example as
   a mode of `tools/oceangpu/ogpu-api2.c`). Client A allocates and fills a buffer and prints its
   `gpu_addr`. Client B submits a `CP_MEM_WRITE` to that address. Expect an SMMU translation fault in
   B's submit (FAR = A's page), A's buffer unchanged, and both clients keep working. The same against
   an IOSurface import of A (VA window address) and against `og_mem`'s ring PA (permission fault,
   read-only).
