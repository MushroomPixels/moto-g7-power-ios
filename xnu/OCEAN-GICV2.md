# GICv2 for ocean: design notes

The ios-sweet base (in the ios-topaz stack) drives a **GICv3** through system registers,
on top of XNU's own VMAPPLE GIC code. ocean has a **GICv2** (`qcom,msm-qgic2`), which
has no `ICC_*` system registers: everything goes through two MMIO blocks. Verified
from our shim on the phone (2026-12-24): GICC_IIDR `0x20070` (arch v2, Qualcomm),
GICD_TYPER `0x4ea` (352 IRQs, 8 CPU interfaces, security extensions), LK leaves
GICD_CTLR = 1 and GICC_CTLR = 1, PMR 0xf0, all readable from non-secure EL1.

| | GICv3 (sweet today) | GICv2 (ocean) |
|---|---|---|
| Distributor | GICD (MMIO) | GICD `0x0b000000` |
| Per-CPU SGI/PPI config | GICR redistributor (`GICR_ISENABLER0`, `GICR_IPRIORITYR0`) | banked GICD regs: `GICD_ISENABLER0` 0x100, `GICD_IPRIORITYR` 0x400 |
| CPU interface | `ICC_*_EL1` sysregs | GICC `0x0b002000` |
| Acknowledge | `ICC_IAR1_EL1` | `GICC_IAR` 0x0c (INTID = bits 9:0) |
| End of interrupt | `ICC_EOIR1_EL1` | `GICC_EOIR` 0x10 |
| Priority mask | `ICC_PMR_EL1` | `GICC_PMR` 0x04 |
| Binary point | `ICC_BPR1_EL1` | `GICC_BPR` 0x08 |
| Enable | `ICC_IGRPEN1_EL1` + GICD_CTLR Grp1 | `GICC_CTLR` bit 0 + `GICD_CTLR` bit 0 (non-secure views) |
| Send IPI | `ICC_SGI1R_EL1` with MPIDR affinity | `GICD_SGIR` 0xf00 = target-list<<16 \| INTID; target list is the **CPU interface bitmask**, not the MPIDR |
| Spurious | 1020-1023 | 1022-1023 |

## Changes, all under a new `OCEAN_GICV2` switch in our patch

1. **`pexpert/pexpert/arm64/SWEET.h`**: `OCEAN_GICV2 1`, `HAS_GIC_V3 0`; GICD/GICC bases
   come from the ADT, as the GICv3 bases do now.
2. **`pexpert/arm/pe_fiq.c` `pe_init_fiq()`** (runs on every CPU):
   - priorities for SGIs/PPIs in the banked `GICD_IPRIORITYR0-7` (0xa0)
   - enable the timer PPI and the IPI SGI in banked `GICD_ISENABLER0`
   - `GICC_BPR = 0`, `GICC_PMR = 0xff`, `GICC_CTLR |= 1`, `GICD_CTLR |= 1`
   - record this CPU's interface bit: low byte of banked `GICD_ITARGETSR0` (per CPU)
3. **`osfmk/arm64/sleh.c` `sleh_irq()`**: same dispatch as sweet, but read `GICC_IAR`
   and write `GICC_EOIR` (MMIO through the kernel's mapping of GICC).
4. **`iokit/Kernel/arm/SweetCPU.cpp` signal path**: `GICD_SGIR = (cpu_if_mask << 16) | SGI`,
   with the mask recorded in step 2 for the target CPU.

## Timer interrupt number differs

ocean's DT: `arm,armv8-timer` interrupts `<1 2 ..> <1 3 ..> <1 4 ..> <1 1 ..>`, i.e. PPIs
2/3/4/1 = INTIDs **18** (secure phys), **19** (non-secure phys), **20** (virtual),
**17** (hyp). sweet hardcodes `SWEET_VTIMER_INTID` = 27 (the GICv3 convention).
ocean must use **20** for the virtual timer, or 19 if XNU uses the physical one.

## Open questions to settle on the phone (shim first)
- Does a write to `GICD_ISENABLER0` from non-secure EL1 stick for PPI 20? (Group 1 PPIs
  are non-secure on msm8953 Linux, so it should.)
- Take one virtual-timer interrupt in the shim through GICC_IAR/EOIR before touching XNU.
