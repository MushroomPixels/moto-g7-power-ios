#pragma once
#include <stdint.h>
#include "console.h"

/* 1 if the boot image's ramdisk holds a SWEETXNU payload */
int xnu_payload_present(uintptr_t dtb);
/* Load it and start xnu on Gold cpu 0x100; returns only on error (reason). */
const char *xnu_boot(uintptr_t dtb, const struct fb *fb);
