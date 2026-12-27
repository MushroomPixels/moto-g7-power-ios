# Adreno 506 GPU SMMU: facts for the translation step (not implemented yet)

Collected 2026-12-27 from mainline Linux `qcom_iommu.c`, `arm-smmu.h`, `io-pgtable-arm.c`,
`qcom_scm.c`, `msm8953.dtsi` and downstream kgsl (LineageOS sdm632) — facts only.

## Topology
- Context banks: CB0 `gfx3d_user` at 0x1c48000 (ASID 0, context-fault SPI 225), CB2
  `gfx3d_secure` at 0x1c4a000 (TZ). Global registers belong to TrustZone; don't touch them.
- TZ device id 18 (GPU): `restore_sec_cfg(18, 0)` before programming CB0 — already done at M1.
- CB0 FSR reads 0x200: FORMAT=01, AArch32 long-descriptor (LPAE). Mainline uses
  ARM_32_LPAE_S1 here; never call the SCM page-table-format change.

## CB registers (offsets from 0x1c48000)
SCTLR 0x000, ACTLR 0x004, RESUME 0x008, TCR2 0x010, TTBR0 0x020/0x024, TTBR1 0x028/0x02c,
TCR 0x030, CONTEXTIDR 0x034, MAIR0 0x038, MAIR1 0x03c, PAR 0x050, FSR 0x058, FSRRESTORE 0x05c,
FAR 0x060/0x064, FSYNR0 0x068, FSYNR1 0x06c, TLBIVA 0x600, TLBIASID 0x610, TLBIALL 0x618,
TLBIVAL 0x620, TLBSYNC 0x7f0, TLBSTATUS 0x7f4 (bit0 SACTIVE), ATS1PR 0x800, ATSR 0x8f0.

## Programming (CPU, GPU idle, before or between submits)
1. SCTLR = 0; FAR = 0; FSR = 0xffffffff (write-1-to-clear).
2. TCR2 = 0x00038002 (PASIZE 40-bit, SEP 7).
3. TCR = 0x80002000 (EAE, TG0 4K, SH0 outer, walks non-cacheable, T0SZ 0 = 32-bit input;
   Linux writes 0x80002020, same meaning).
4. TTBR0 = level-1 table physical address (ASID 0); TTBR1 = 0; CONTEXTIDR = 0.
5. MAIR0 = 0xf404ff44 (idx0 Normal NC, idx1 Normal WB, idx2 Device, idx3 inner NC/outer WB);
   MAIR1 = 0.
6. TLBIALL = 1; DSB; TLBSYNC = 0; poll TLBSTATUS bit0 clear.
7. SCTLR = 0x00001127 for polled terminate mode (M, TRE, AFE, CFRE, HUPCF, ASIDPNE; CFIE off
   without an interrupt handler). kgsl's value with the interrupt is 0x00001167; mainline uses
   stall mode 0x000010e7.

## Page tables (32-bit LPAE, 4 KB granule)
- Level 1: 4 entries x 1 GB (VA[31:30]), 32-byte table; level 2: 512 x 2 MB (VA[29:21]);
  level 3: 512 x 4 KB (VA[20:12]); 4 KB tables, 4 KB aligned.
- Table descriptor = next table PA | 0b11. Page (L3) = PA | 0b11; block (L1/L2) = PA | 0b01.
- Leaf attributes: AttrIndx [4:2], AP[1] bit6 (unprivileged OK), AP[2] bit7 (read-only),
  SH [9:8], AF bit10, nG bit11, PXN bit53, XN bit54.
- GPU memory as kgsl/mainline map it (non-coherent): Normal NC, outer shareable:
  page = PA | 0xe43, 2 MB block = PA | 0xe41; read-only +0x80; kgsl also sets XN (high word
  0x00600000).
- Tables must be cleaned to PoC (walks are not coherent) before TLB invalidate / enable.

## What must be mapped
The CP's own memory: ring, fence/memstore page, RPTR scratch, the PM4/PFP microcode buffers
(A5xx fetches microcode from memory), plus everything a stream touches: IBs, shaders, render
targets (including the panel framebuffer), CCU flush / timestamp scratch.

## Faults
FSR: TF bit1 (unmapped), PF bit3 (permission), EF bit4, MULTI bit31, SS bit30 (stall mode).
FAR = faulting GPU address; FSYNR0 bit4 WNR (write). In terminate mode the access is dropped
(reads 0) or aborted (CFRE); the CP may then hang — recovery needs a GPU soft reset. A static
CPU-programmed table is enough on A5xx (no CP_SMMU_TABLE_UPDATE needed). CP_PROTECT(17)
already blocks command streams from writing the SMMU window.
