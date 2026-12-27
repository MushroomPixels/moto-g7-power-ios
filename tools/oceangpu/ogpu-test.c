/*
 * ogpu-test: first user-space client of /dev/oceangpu (GPU milestone M4).
 *
 * Freestanding: no SDK, only raw BSD syscalls (svc #0x80, number in x16,
 * carry set on error). It links libSystem through an empty stub only so
 * dyld accepts it (ld64.lld cannot link static); no libSystem function is
 * called. Build with tools/oceangpu/build.sh.
 *
 * Waits up to 10 minutes for /dev/oceangpu (it appears once the GPU passed
 * M3, a few minutes after boot), then: INFO; ALLOC a 64 KB buffer; WRITE an
 * IB of CP_MEM_WRITEs that fill 256 dwords of the buffer with a pattern;
 * SUBMIT it; READ the dwords back and compare; FREE. Progress goes to
 * /dev/console and the kernel log shows the submits.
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

static int con = -1;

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
sleep_s(long s)
{
	struct {
		long sec;
		int usec;
	} tv = { s, 0 };
	/* select(0, NULL, NULL, NULL, &tv) as a sleep */
	register long x0 __asm__("x0") = 0;
	register long x1 __asm__("x1") = 0;
	register long x2 __asm__("x2") = 0;
	register long x3 __asm__("x3") = 0;
	register long x4 __asm__("x4") = (long)&tv;
	register long x16 __asm__("x16") = SYS_select;
	__asm__ volatile ("svc #0x80" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4) : "r"(x16) : "memory", "cc");
}

static uint32_t ib[1024];
static uint32_t back[256];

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
		say("ogpu-test: no /dev/oceangpu after 10 minutes\n");
		return 1;
	}
	struct ogpu_info info = { 0 };
	long r = sys3(SYS_ioctl, fd, OGPU_INFO, (long)&info);
	sayx("ogpu-test: INFO", (uint64_t)r);
	sayx(" chip", info.chip_id);
	sayx(" gmem", info.gmem_bytes);
	sayx(" ready", info.ready);
	say("\n");

	struct ogpu_alloc a = { .size = 65536 };
	r = sys3(SYS_ioctl, fd, OGPU_ALLOC, (long)&a);
	sayx("ogpu-test: ALLOC", (uint64_t)r);
	sayx(" handle", a.handle);
	sayx(" gpu", a.gpu_addr);
	say("\n");
	if (r != 0) {
		return 1;
	}
	/* IB at +0: 16 CP_MEM_WRITEs of 16 dwords each into +0x8000 */
	uint32_t n = 0;
	uint64_t dst = a.gpu_addr + 0x8000u;
	for (uint32_t blk = 0; blk < 16; blk++) {
		ib[n++] = ogpu_pkt7(OGPU_CP_MEM_WRITE, 2 + 16);
		ib[n++] = (uint32_t)(dst + blk * 64u);
		ib[n++] = (uint32_t)((dst + blk * 64u) >> 32);
		for (uint32_t k = 0; k < 16; k++) {
			ib[n++] = 0xa5000000u | (blk << 8) | k;
		}
	}
	ib[n++] = ogpu_pkt7(OGPU_CP_NOP, 0);
	struct ogpu_xfer w = { .handle = a.handle, .offset = 0, .user_ptr = (uint64_t)ib, .len = n * 4u };
	r = sys3(SYS_ioctl, fd, OGPU_WRITE, (long)&w);
	sayx("ogpu-test: WRITE", (uint64_t)r);
	struct ogpu_submit s = { .handle = a.handle, .offset = 0, .ndw = n, .timeout_ms = 2000 };
	r = sys3(SYS_ioctl, fd, OGPU_SUBMIT, (long)&s);
	sayx(" SUBMIT", (uint64_t)r);
	sayx(" seq", s.seq);
	sayx(" rbbm", s.rbbm_status);
	struct ogpu_xfer rd = { .handle = a.handle, .offset = 0x8000, .user_ptr = (uint64_t)back, .len = sizeof(back) };
	long r2 = sys3(SYS_ioctl, fd, OGPU_READ, (long)&rd);
	sayx(" READ", (uint64_t)r2);
	uint32_t bad = 0;
	for (uint32_t i = 0; i < 256; i++) {
		if (back[i] != (0xa5000000u | ((i / 16) << 8) | (i % 16))) {
			bad++;
		}
	}
	sayx(" mismatches", bad);
	say(r == 0 && r2 == 0 && bad == 0 ? ": user-space submit works (M4)\n" : ": FAILED\n");
	uint32_t h = a.handle;
	(void)sys3(SYS_ioctl, fd, OGPU_FREE, (long)&h);
	(void)sys3(SYS_close, fd, 0, 0);
	return (r == 0 && bad == 0) ? 0 : 1;
}

int main(void);

int
main(void)
{
	long c = sys3(SYS_open, (long)"/dev/console", O_WRONLY, 0);
	con = c >= 0 ? (int)c : -1;
	say("ogpu-test: started\n");
	return run();
}
