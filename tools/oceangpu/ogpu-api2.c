/*
 * ogpu-api2: user-space test of /dev/oceangpu API 2 (patch 2080,
 * docs/gpu-uapi.md). Freestanding like ogpu-test (raw syscalls, no SDK);
 * built by tools/oceangpu/build.sh. Run as root once /dev/oceangpu exists.
 *
 *  1 VERSION is 2; a second open works while the first is open
 *  2 ALLOC + MAP (write-combined): the IB is written through the mapping,
 *    SUBMIT_ASYNC, WAIT, the GPU's words read back through the mapping
 *  3 the second open cannot FREE or MAP the first one's buffer (EINVAL)
 *  4 MAP cached + SYNC clean / invalidate, the same IB again
 *  5 WAIT on a number never queued: EINVAL
 *  6 IMPORT the framebuffer, MAP it, read a pixel, FREE (the screen is not touched)
 *  7 a third open allocates 3 buffers and closes without FREE: the kernel
 *    logs "client N (pid P) closed: 3 buffers freed"
 * Progress goes to /dev/console; the last line says PASS or FAILED.
 */
#include "oceangpu.h"

typedef unsigned long size_t;

static long
sys3(long n, long a, long b, long c)
{
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x16 __asm__("x16") = n;
	long err;
	__asm__ volatile ("svc #0x80\n\tcset %1, cs" : "+r"(x0), "=r"(err), "+r"(x1), "+r"(x2) : "r"(x16)
	    : "memory", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x17", "cc");
	return err ? -x0 : x0;
}

#define SYS_write       4
#define SYS_open        5
#define SYS_close       6
#define SYS_ioctl       54
#define SYS_select      93
#define O_RDWR          2
#define O_WRONLY        1
#define EINVAL          22

static int con = -1;
static unsigned fails;

static size_t
slen(const char *s)
{
	size_t n = 0;
	while (s[n]) {
		n++;
	}
	return n;
}

static void
say(const char *s)
{
	if (con >= 0) {
		(void)sys3(SYS_write, con, (long)s, (long)slen(s));
	}
}

static void
sayx(const char *label, uint64_t v)
{
	char b[24];
	int i = 0;
	b[i++] = ' ';
	b[i++] = '0';
	b[i++] = 'x';
	int started = 0;
	for (int sh = 60; sh >= 0; sh -= 4) {
		unsigned d = (unsigned)(v >> sh) & 0xfu;
		if (d || started || sh == 0) {
			b[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
			started = 1;
		}
	}
	b[i] = 0;
	say(label);
	say(b);
}

static void
check(int ok, const char *what)
{
	say(ok ? "ogpu-api2: ok: " : "ogpu-api2: FAIL: ");
	say(what);
	say("\n");
	fails += !ok;
}

static void
sleep_s(long s)
{
	struct {
		long sec;
		int usec;
	} tv = { s, 0 };
	register long x0 __asm__("x0") = 0;
	register long x1 __asm__("x1") = 0;
	register long x2 __asm__("x2") = 0;
	register long x3 __asm__("x3") = 0;
	register long x4 __asm__("x4") = (long)&tv;
	register long x16 __asm__("x16") = SYS_select;
	__asm__ volatile ("svc #0x80" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4) : "r"(x16) : "memory", "cc");
}

static long
ioc(int fd, uint32_t cmd, void *arg)
{
	return sys3(SYS_ioctl, fd, (long)cmd, (long)arg);
}

/* IB at +0 of the mapping: 16 CP_MEM_WRITEs of 16 dwords into +0x8000; returns its dwords */
static uint32_t
put_ib(volatile uint32_t *m, uint64_t gpu, uint32_t tag)
{
	uint32_t n = 0;
	uint64_t dst = gpu + 0x8000u;
	for (uint32_t blk = 0; blk < 16; blk++) {
		m[n++] = ogpu_pkt7(OGPU_CP_MEM_WRITE, 2 + 16);
		m[n++] = (uint32_t)(dst + blk * 64u);
		m[n++] = (uint32_t)((dst + blk * 64u) >> 32);
		for (uint32_t k = 0; k < 16; k++) {
			m[n++] = tag | (blk << 8) | k;
		}
	}
	m[n++] = ogpu_pkt7(OGPU_CP_NOP, 0);
	for (uint32_t i = 0; i < 256; i++) {
		m[0x2000 + i] = 0x55555555u;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	return n;
}

static uint32_t
bad_words(volatile uint32_t *m, uint32_t tag)
{
	uint32_t bad = 0;
	for (uint32_t i = 0; i < 256; i++) {
		bad += m[0x2000 + i] != (tag | ((i / 16) << 8) | (i % 16));
	}
	return bad;
}

/* ALLOC 64 KB, MAP (flags), IB through the mapping, SUBMIT_ASYNC, WAIT, check; returns the handle */
static uint32_t
round_trip(int fd, uint32_t flags, uint32_t tag, const char *what)
{
	struct ogpu_alloc a = { .size = 65536 };
	long r = ioc(fd, OGPU_ALLOC, &a);
	struct ogpu_map mp = { .handle = a.handle, .flags = flags };
	long rm = r == 0 ? ioc(fd, OGPU_MAP, &mp) : r;
	sayx("ogpu-api2: ALLOC", (uint64_t)r);
	sayx(" gpu", a.gpu_addr);
	sayx(" MAP", (uint64_t)rm);
	sayx(" addr", mp.addr);
	sayx(" size", mp.size);
	say("\n");
	if (rm != 0 || mp.addr == 0) {
		check(0, what);
		return a.handle;
	}
	volatile uint32_t *m = (volatile uint32_t *)mp.addr;
	uint32_t ndw = put_ib(m, a.gpu_addr, tag);
	if (flags & OGPU_MAP_CACHED) {
		struct ogpu_sync y = { .handle = a.handle, .op = OGPU_SYNC_CLEAN, .offset = 0, .len = 65536 };
		sayx("ogpu-api2: SYNC clean", (uint64_t)ioc(fd, OGPU_SYNC, &y));
		say("\n");
	}
	struct ogpu_submit s = { .handle = a.handle, .offset = 0, .ndw = ndw, .timeout_ms = 2000 };
	long rs = ioc(fd, OGPU_SUBMIT_ASYNC, &s);
	struct ogpu_wait w = { .seq = s.seq, .timeout_ms = 2000 };
	long rw = rs == 0 ? ioc(fd, OGPU_WAIT, &w) : rs;
	if (flags & OGPU_MAP_CACHED) {
		struct ogpu_sync y = { .handle = a.handle, .op = OGPU_SYNC_INVAL, .offset = 0x8000, .len = 1024 };
		(void)ioc(fd, OGPU_SYNC, &y);
	}
	uint32_t bad = bad_words(m, tag);
	sayx("ogpu-api2: SUBMIT_ASYNC", (uint64_t)rs);
	sayx(" seq", s.seq);
	sayx(" WAIT", (uint64_t)rw);
	sayx(" result", w.result);
	sayx(" done", w.done);
	sayx(" mismatches", bad);
	say("\n");
	check(rs == 0 && rw == 0 && w.result == OGPU_WAIT_DONE && bad == 0, what);
	return a.handle;
}

static int
run(void)
{
	int fd = -1;
	for (int t = 0; t < 120 && fd < 0; t++) {
		long r = sys3(SYS_open, (long)"/dev/oceangpu", O_RDWR, 0);
		if (r >= 0) {
			fd = (int)r;
		} else {
			sleep_s(5);
		}
	}
	if (fd < 0) {
		say("ogpu-api2: no /dev/oceangpu after 10 minutes\n");
		return 1;
	}
	uint32_t ver = 0;
	long r = ioc(fd, OGPU_VERSION, &ver);
	sayx("ogpu-api2: VERSION", (uint64_t)r);
	sayx(" version", ver);
	say("\n");
	check(r == 0 && ver >= 2, "1 API version 2");
	long r2 = sys3(SYS_open, (long)"/dev/oceangpu", O_RDWR, 0);
	int fd2 = r2 >= 0 ? (int)r2 : -1;
	check(fd2 >= 0, "1 a second open while the first is open");

	uint32_t h1 = round_trip(fd, 0, 0xa5000000u, "2 write-combined MAP, SUBMIT_ASYNC, WAIT");

	if (fd2 >= 0) {
		uint32_t h = h1;
		long rf = ioc(fd2, OGPU_FREE, &h);
		struct ogpu_map mp = { .handle = h1 };
		long rm = ioc(fd2, OGPU_MAP, &mp);
		check(rf == -EINVAL && rm == -EINVAL, "3 another open cannot FREE or MAP the buffer");
	}
	uint32_t h = h1;
	check(ioc(fd, OGPU_FREE, &h) == 0, "3 the owner frees it");

	h = round_trip(fd, OGPU_MAP_CACHED, 0x5a000000u, "4 cached MAP with SYNC");
	(void)ioc(fd, OGPU_FREE, &h);

	struct ogpu_wait wb = { .seq = 0xfffff000u, .timeout_ms = 0 };
	check(ioc(fd, OGPU_WAIT, &wb) == -EINVAL, "5 WAIT on a number never queued is EINVAL");

	if (fd2 >= 0) {
		struct ogpu_import im = { .kind = OGPU_IMPORT_FRAMEBUFFER };
		long ri = ioc(fd2, OGPU_IMPORT, &im);
		struct ogpu_map mp = { .handle = im.handle };
		long rm = ri == 0 ? ioc(fd2, OGPU_MAP, &mp) : ri;
		uint32_t px = rm == 0 ? *(volatile uint32_t *)mp.addr : 0;
		sayx("ogpu-api2: IMPORT framebuffer", (uint64_t)ri);
		sayx(" handle", im.handle);
		sayx(" gpu", im.gpu_addr);
		sayx(" size", im.size);
		sayx(" MAP", (uint64_t)rm);
		sayx(" first pixel", px);
		say("\n");
		h = im.handle;
		check(ri == 0 && rm == 0 && ioc(fd2, OGPU_FREE, &h) == 0, "6 framebuffer IMPORT, MAP, FREE");
	}

	long r3 = sys3(SYS_open, (long)"/dev/oceangpu", O_RDWR, 0);
	if (r3 >= 0) {
		int n = 0;
		for (int i = 0; i < 3; i++) {
			struct ogpu_alloc a = { .size = 8192 };
			n += ioc((int)r3, OGPU_ALLOC, &a) == 0;
		}
		(void)sys3(SYS_close, r3, 0, 0);
		check(n == 3, "7 a third open: 3 buffers left at close (see the kernel log)");
	} else {
		check(0, "7 a third open");
	}
	if (fd2 >= 0) {
		(void)sys3(SYS_close, fd2, 0, 0);
	}
	(void)sys3(SYS_close, fd, 0, 0);
	say(fails == 0 ? "ogpu-api2: PASS: /dev/oceangpu API 2 works\n" : "ogpu-api2: FAILED\n");
	return fails != 0;
}

int main(void);

int
main(void)
{
	long c = sys3(SYS_open, (long)"/dev/console", O_WRONLY, 0);
	con = c >= 0 ? (int)c : -1;
	say("ogpu-api2: started\n");
	return run();
}
