# XNU for ocean (Moto G7 Power)

Kernel: xnu-8796 (macOS 13.5 / iOS 16 generation), built by
[.github/workflows/xnu.yml](../.github/workflows/xnu.yml) on GitHub's macOS runners.
XNU cannot be built on Linux (it needs Xcode 15 and Apple's Kernel Debug Kit).

Patch stack, in file-name order:

1. **ios-topaz** `xnu/patches/*` at commit `e4772911e116ab4ab6c4ac1f38e6106fefe8b483`,
   fetched by the workflow at build time. It is not copied here: the repository has no
   licence file, and part of it derives from HackiOS under the APSL. It already contains
   the ios-sweet base (MIT), the ARMv8.0 build (0081), boot on the big cluster (0082) and
   the 4 KB-page kernel (0140-0142).
2. **Ours**: `patches/2NNN-ocean-*.patch` here, for what ocean needs on top
   (GICv2 interrupt controller, eMMC block driver, ocean memory map, ...).

Fetch a finished build:

```bash
gh run download -n xnu-kernel -D xnu/out
```

`xnu/out/` is git-ignored.
