#pragma once
#include <stdint.h>

/*
 * Mirror the shim's output into Linux's ramoops console buffer, so after the
 * next Android boot it can be read with
 *     adb shell cat /sys/fs/pstore/console-ramoops
 * even if the shim crashed or the phone reset before a photo was taken.
 *
 * ocean DT: ramoops_mem @ 0xef000000, size 0xbf800, record-size 0x3f800,
 * console-size 0x40000, pmsg-size 0x40000, no ECC. Linux 4.9 rounds
 * record-size down to a power of two (0x20000) and places the one dmesg
 * record first, then the console zone -> 0xef020000. (Confirmed 2026-12-24:
 * a header written at 0xef03f800 showed up 0x1f800 into the console data.)
 */
#define PSTORE_CONSOLE	0xef020000UL
#define PSTORE_SIZE	0x40000UL

void pstore_init(void);
void pstore_putc(char c);
void pstore_puts(const char *s);
void pstore_pause(void);
