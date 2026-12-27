/*
 * ogpu-pipe: GPU milestone M7. Real CoreAnimation shaders on the Adreno 506.
 * SPDX-License-Identifier: MIT
 *
 * Runs the draw streams of tools/oceangpu/gen-pipe.py (CoreAnimation
 * pipelinelib vertex/fragment functions compiled by tools/metalsh/air2ir3)
 * through /dev/oceangpu and compares each 64 x 64 RGBA8 result with the image
 * tools/oceangpu/airref computed on the PC by JIT-running the same AIR
 * functions. Freestanding like ogpu-test.c: raw BSD syscalls, output on
 * /dev/console, libSystem only through the empty link stub. Build with
 * tools/oceangpu/build.sh.
 *
 * Per pipeline: ALLOC one buffer (IB, shaders, scratch, vertex buffer,
 * texture, render target at fixed offsets from ogpu_pipe.h), patch the
 * stream's relocations with the buffer's GPU address, WRITE everything, fill
 * the target with 0x55555555, SUBMIT, READ the target back, compare.
 * Tolerance: 1/255 per channel (the reference rounds through half precision
 * where the AIR does; the GPU's texture unit, interpolators and mixed
 * half/full ALU ops may round the last bit differently). Coverage must match
 * exactly: the scenes keep every pixel centre away from triangle edges.
 */
#include "oceangpu.h"
#include "ogpu_pipe.h"
#include "expect_grad.h"
#include "expect_tex.h"

typedef unsigned long size_t;

#ifdef OGPU_PIPE_HOSTTEST
/* host build for checking relocation, compare and print logic against a fake device */
long sys3(long n, long a, long b, long c);
#else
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
#endif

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
sayd(const char *label, long v)
{
	char b[24];
	int i = 23;
	int neg = v < 0;
	unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;
	b[i] = 0;
	do {
		b[--i] = (char)('0' + u % 10);
		u /= 10;
	} while (u);
	if (neg) {
		b[--i] = '-';
	}
	b[--i] = ' ';
	say(label);
	say(b + i);
}

#ifdef OGPU_PIPE_HOSTTEST
static void
sleep_s(long s)
{
	(void)s;
}
#else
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
#endif

struct pipe {
	const char *name;
	const uint32_t *stream;
	uint32_t ndw;
	const struct m7_reloc *rel;
	uint32_t nrel;
	const uint32_t *data[M7_NREGION];       /* RT unused: filled with the sentinel */
	uint32_t bytes[M7_NREGION];
	const uint32_t *expect;
};

#define PIPE(n, N) { #n, m7_##n##_stream, sizeof(m7_##n##_stream) / 4, m7_##n##_relocs, \
	             sizeof(m7_##n##_relocs) / sizeof(m7_##n##_relocs[0]), \
	             { 0, m7_##n##_vs, m7_##n##_fs, 0, m7_##n##_vbuf, m7_##n##_tex }, \
	             { 0, sizeof(m7_##n##_vs), sizeof(m7_##n##_fs), 0, sizeof(m7_##n##_vbuf), M7_##N##_TEX_BYTES }, \
	             m7_expect_##n }

static const struct pipe pipes[] = {
	PIPE(grad, GRAD),
	PIPE(tex, TEX),
};

static uint32_t ib[0x4000 / 4];
static uint32_t rt[M7_W * M7_H];
static uint32_t got[M7_W * M7_H];

static int
absdiff(uint32_t a, uint32_t b)
{
	int d = (int)a - (int)b;
	return d < 0 ? -d : d;
}

static char
shade(uint32_t p)
{
	static const char ramp[] = " .:-=+*#%@";
	if (p == M7_SENTINEL) {
		return '_';
	}
	unsigned lum = ((p & 0xffu) * 3 + ((p >> 8) & 0xffu) * 6 + ((p >> 16) & 0xffu)) / 10;
	return ramp[lum * 9 / 255];
}

static int
xfer(int fd, uint32_t cmd, uint32_t h, uint32_t off, const void *p, uint32_t len)
{
	struct ogpu_xfer x = { .handle = h, .offset = off, .user_ptr = (uint64_t)p, .len = len };
	return (int)sys3(SYS_ioctl, fd, cmd, (long)&x);
}

static int
run_pipe(int fd, const struct pipe *p)
{
	say("ogpu-pipe: ");
	say(p->name);
	struct ogpu_alloc a = { .size = M7_BUF_SIZE };
	long r = sys3(SYS_ioctl, fd, OGPU_ALLOC, (long)&a);
	sayx(": ALLOC", (uint64_t)r);
	sayx(" gpu", a.gpu_addr);
	if (r != 0) {
		say("\n");
		return 1;
	}
	for (uint32_t i = 0; i < p->ndw; i++) {
		ib[i] = p->stream[i];
	}
	for (uint32_t i = 0; i < p->nrel; i++) {
		const struct m7_reloc *x = &p->rel[i];
		uint64_t addr = a.gpu_addr + m7_region_off[x->buf] + x->off;
		ib[x->idx] = (x->hi ? (uint32_t)(addr >> 32) : (uint32_t)addr) | x->orv;
	}
	for (uint32_t i = 0; i < M7_W * M7_H; i++) {
		rt[i] = M7_SENTINEL;
	}
	int err = xfer(fd, OGPU_WRITE, a.handle, M7_IB_OFF, ib, p->ndw * 4);
	for (int k = 0; k < M7_NREGION && err == 0; k++) {
		if (k == M7_RT) {
			err = xfer(fd, OGPU_WRITE, a.handle, m7_region_off[k], rt, sizeof(rt));
		} else if (p->bytes[k] != 0 && p->data[k] != 0) {
			err = xfer(fd, OGPU_WRITE, a.handle, m7_region_off[k], p->data[k], p->bytes[k]);
		}
	}
	sayd(" WRITE", err);
	sayd(" stream dwords", p->ndw);
	sayd(" relocs", p->nrel);
	struct ogpu_submit s = { .handle = a.handle, .offset = M7_IB_OFF, .ndw = p->ndw, .timeout_ms = 2000 };
	if (err == 0) {
		err = (int)sys3(SYS_ioctl, fd, OGPU_SUBMIT, (long)&s);
	}
	sayd(" SUBMIT", err);
	sayx(" seq", s.seq);
	sayx(" rbbm", s.rbbm_status);
	say("\n");
	int rerr = err == 0 ? xfer(fd, OGPU_READ, a.handle, m7_region_off[M7_RT], got, sizeof(got)) : -1;
	uint32_t h = a.handle;
	(void)sys3(SYS_ioctl, fd, OGPU_FREE, (long)&h);
	if (err != 0 || rerr != 0) {
		sayd("ogpu-pipe: submit/read failed", rerr);
		say(": FAILED\n");
		return 1;
	}

	/* compare */
	unsigned exact = 0, near = 0, bad = 0, missing = 0, spill = 0, covered = 0, gotcov = 0;
	int maxerr = 0, firstbad = -1;
	for (int i = 0; i < M7_W * M7_H; i++) {
		uint32_t e = p->expect[i], g = got[i];
		covered += e != M7_SENTINEL;
		gotcov += g != M7_SENTINEL;
		if (e == M7_SENTINEL || g == M7_SENTINEL) {
			if (e != g) {
				if (e == M7_SENTINEL) {
					spill++;
				} else {
					missing++;
				}
				if (firstbad < 0) {
					firstbad = i;
				}
			}
			continue;
		}
		int m = 0;
		for (int c = 0; c < 32; c += 8) {
			int d = absdiff((e >> c) & 0xffu, (g >> c) & 0xffu);
			m = d > m ? d : m;
		}
		maxerr = m > maxerr ? m : maxerr;
		if (m == 0) {
			exact++;
		} else if (m <= 1) {
			near++;
		} else {
			bad++;
			if (firstbad < 0) {
				firstbad = i;
			}
		}
	}
	say("ogpu-pipe: ");
	say(p->name);
	sayd(": expected covered", covered);
	sayd(" got covered", gotcov);
	sayd(" exact", exact);
	sayd(" off-by-1", near);
	sayd(" mismatching", bad + missing + spill);
	sayd(" (value", bad);
	sayd(" missing", missing);
	sayd(" extra", spill);
	sayd(") max error", maxerr);
	say("\n");
	if (firstbad >= 0) {
		sayd("ogpu-pipe: first mismatch x", firstbad % M7_W);
		sayd(" y", firstbad / M7_W);
		sayx(" expected", p->expect[firstbad]);
		sayx(" got", got[firstbad]);
		say("\n");
	}
	/* ASCII: GPU result | expected; X marks a pixel outside the tolerance */
	char line[2 * M7_W + 8];
	for (int y = 0; y < M7_H; y += 2) {
		int n = 0;
		line[n++] = '|';
		for (int x = 0; x < M7_W; x++) {
			int i = y * M7_W + x;
			uint32_t e = p->expect[i], g = got[i];
			int m = 0;
			if ((e == M7_SENTINEL) != (g == M7_SENTINEL)) {
				m = 255;
			} else if (e != M7_SENTINEL) {
				for (int c = 0; c < 32; c += 8) {
					int d = absdiff((e >> c) & 0xffu, (g >> c) & 0xffu);
					m = d > m ? d : m;
				}
			}
			line[n++] = m > 1 ? 'X' : shade(g);
		}
		line[n++] = '|';
		for (int x = 0; x < M7_W; x++) {
			line[n++] = shade(p->expect[y * M7_W + x]);
		}
		line[n++] = '|';
		line[n++] = '\n';
		line[n] = 0;
		say(line);
	}
	int ok = bad + missing + spill == 0;
	say("ogpu-pipe: ");
	say(p->name);
	say(ok ? ": PASS (matches the CPU reference within 1/255)\n" : ": FAIL\n");
	return ok ? 0 : 1;
}

int main(void);

int
main(void)
{
	long c = sys3(SYS_open, (long)"/dev/console", O_WRONLY, 0);
	con = c >= 0 ? (int)c : -1;
	say("ogpu-pipe: started (M7: CoreAnimation shaders via air2ir3)\n");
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
		say("ogpu-pipe: no /dev/oceangpu after 10 minutes\n");
		return 1;
	}
	struct ogpu_info info = { 0 };
	long r = sys3(SYS_ioctl, fd, OGPU_INFO, (long)&info);
	sayx("ogpu-pipe: INFO", (uint64_t)r);
	sayx(" chip", info.chip_id);
	sayx(" ready", info.ready);
	say("\n");
	int fails = 0;
	for (unsigned i = 0; i < sizeof(pipes) / sizeof(pipes[0]); i++) {
		fails += run_pipe(fd, &pipes[i]);
		info.ready = 0;
		(void)sys3(SYS_ioctl, fd, OGPU_INFO, (long)&info);
		if (!info.ready) {
			say("ogpu-pipe: GPU not ready after this submit, stopping\n");
			fails++;
			break;
		}
	}
	(void)sys3(SYS_close, fd, 0, 0);
	say(fails == 0 ? "ogpu-pipe: all pipelines match the CPU reference (M7)\n" : "ogpu-pipe: FAILED\n");
	return fails ? 1 : 0;
}
