/*
 * ogpu-sweep: the CoreAnimation shader sweep on the Adreno 506 (M7 at scale).
 * SPDX-License-Identifier: MIT
 *
 *   ogpu-sweep [FILE] [--first N] [--count N] [--tests N,N,...] [--budget SECONDS] [--timeout MS] [--verbose]
 *              [--console]
 *   --tests runs only the listed tests (up to 64, in the order given) instead of --first/--count
 *
 * FILE (default /private/var/ocean/dev/ocean-sweep.bin, made by
 * tools/oceangpu/gen-sweep.py, format in docs/metal-shader-sweep.md) holds one
 * record per vertex/fragment pair: a GPU buffer image (IB, shaders, inputs,
 * descriptor tables), the dwords that need the buffer's GPU address, render
 * targets to fill with a pattern, and the expected RGBA8 images that
 * tools/oceangpu/sweepref computed on the PC by JIT-running the same AIR, with a
 * per-pixel mask (0 untouched, 1 covered, 2 don't care).
 *
 * Per test: ALLOC, build the image in memory and patch the addresses, WRITE,
 * SUBMIT (API 1, synchronous, per-test time limit), READ the render targets,
 * FREE, compare; one line per test, then a summary. A submit that times out is
 * reported as HANG; the kernel recovers the GPU (oceanrecover=1) and the sweep
 * goes on while INFO says the GPU is ready. It stops after --budget seconds
 * (default 900), after 8 hangs in a row, or when the GPU stays not ready.
 *
 * Freestanding like ogpu-pipe.c: raw BSD syscalls, libSystem only through the
 * empty link stub; output on stdout (the dev payload's jobs have it on
 * /dev/console) or with --console on /dev/console. Build: tools/oceangpu/build.sh.
 */
#include "oceangpu.h"

#ifdef OGPU_SWEEP_HOSTTEST
/* host build for checking the file parsing, relocation, compare and print logic against a fake device */
long sys3(long n, long a, long b, long c);
long sys6(long n, long a, long b, long c, long d, long e, long f);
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

static long
sys6(long n, long a, long b, long c, long d, long e, long f)
{
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x3 __asm__("x3") = d;
	register long x4 __asm__("x4") = e;
	register long x5 __asm__("x5") = f;
	register long x16 __asm__("x16") = n;
	long err;
	__asm__ volatile ("svc #0x80\n\tcset %1, cs" : "+r"(x0), "=r"(err), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5)
	    : "r"(x16) : "memory", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x17", "cc");
	return err ? -x0 : x0;
}
#endif

#define SYS_write        4
#define SYS_open         5
#define SYS_close        6
#define SYS_ioctl        54
#define SYS_select       93
#define SYS_gettimeofday 116
#define SYS_mmap         197
#define SYS_lseek        199
#define O_RDONLY         0
#define O_WRONLY         1
#define O_RDWR           2
#define PROT_READ        1
#define MAP_PRIVATE      2
#define SEEK_END         2

#define SWEEP_MAGIC  0x5057534fu /* 'OSWP' */
#define REC_MAGIC    0x5457534fu /* 'OSWT' */
#define MAXRT        4
#define MAXPIX       (64 * 64)
#define IMG_CAP      (2u << 20)
#define MAX_HANGS    8

static int out = 1;
static int out_console;	/* --console: open /dev/console per line (an early descriptor can lose writes) */

/* line buffer: one write per line keeps lines whole on the console */
static char lb[512];
static unsigned ln;

static void
flush(void)
{
	if (ln && out_console) {
		long c = sys3(SYS_open, (long)"/dev/console", O_WRONLY, 0);
		if (c >= 0) {
			(void)sys3(SYS_write, c, (long)lb, (long)ln);
			(void)sys3(SYS_close, c, 0, 0);
		}
	} else if (ln && out >= 0) {
		(void)sys3(SYS_write, out, (long)lb, (long)ln);
	}
	ln = 0;
}

static void
say(const char *s)
{
	while (*s) {
		if (ln >= sizeof(lb) - 1) {
			flush();
		}
		lb[ln++] = *s;
		if (*s++ == '\n') {
			flush();
		}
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

static int sayd_nospace;

/* label, then a space and v (sayn: no space) */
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
	if (!sayd_nospace) {
		b[--i] = ' ';
	}
	say(label);
	say(b + i);
}

static void
sayn(const char *label, long v)
{
	sayd_nospace = 1;
	sayd(label, v);
	sayd_nospace = 0;
}

static long
parse_num(const char *s)
{
	long v = 0;
	while (*s >= '0' && *s <= '9') {
		v = v * 10 + (*s++ - '0');
	}
	return v;
}

static int
streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++, b++;
	}
	return *a == *b;
}

#ifdef OGPU_SWEEP_HOSTTEST
long now_us(void);
static void
sleep_s(long s)
{
	(void)s;
}
#else
static long
now_us(void)
{
	struct {
		long sec;
		int usec;
		int pad;
	} tv = { 0, 0, 0 };
	if (sys3(SYS_gettimeofday, (long)&tv, 0, 0) < 0) {
		return 0;
	}
	return tv.sec * 1000000L + tv.usec;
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
#endif

/* must match sweepref.cpp */
static uint32_t
pattern(uint32_t i, uint32_t seed)
{
	uint32_t h = i * 0x9e3779b1u + seed * 0x85ebca77u;
	h ^= h >> 15;
	h *= 0x2c1b3c6du;
	h ^= h >> 12;
	h *= 0x297a2d39u;
	h ^= h >> 15;
	return h;
}

static uint32_t
rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

struct rec {
	const uint8_t *b;
	uint32_t size, flags, tol;
	const char *name;
	uint32_t buf_size, ib_off, ib_ndw, timeout, nchunks, chunks_off, nrel, rel_off, nrt, w, h, pitch;
	uint32_t rt_off[MAXRT], chanmask[MAXRT], expect_off[MAXRT], seed[MAXRT];
	uint32_t mask_off, covered, dontcare;
};

static const char *
parse_rec(const uint8_t *b, uint32_t size, struct rec *r)
{
	if (size < 240 || rd32(b) != REC_MAGIC || rd32(b + 4) != size) {
		return "bad record header";
	}
	r->b = b;
	r->size = size;
	r->flags = rd32(b + 8);
	r->tol = rd32(b + 12);
	r->name = (const char *)b + 16;
	if (b[111] != 0) {
		return "name not terminated";
	}
	uint32_t *f = &r->buf_size;
	for (int i = 0; i < 12; i++) {
		f[i] = rd32(b + 112 + 4 * i);
	}
	if (r->nrt < 1 || r->nrt > MAXRT || r->w * r->h > MAXPIX || r->w == 0 || r->h == 0 || r->pitch < 4 * r->w) {
		return "bad target";
	}
	for (uint32_t i = 0; i < r->nrt; i++) {
		r->rt_off[i] = rd32(b + 160 + 16 * i);
		r->chanmask[i] = rd32(b + 164 + 16 * i);
		r->expect_off[i] = rd32(b + 168 + 16 * i);
		r->seed[i] = rd32(b + 172 + 16 * i);
		if (r->expect_off[i] + 4 * r->w * r->h > size || r->rt_off[i] + r->pitch * r->h > r->buf_size) {
			return "bad render target";
		}
	}
	r->mask_off = rd32(b + 224);
	r->covered = rd32(b + 228);
	r->dontcare = rd32(b + 232);
	if (r->buf_size > IMG_CAP || r->buf_size & 3 || r->mask_off + r->w * r->h > size ||
	    r->chunks_off + 16 * r->nchunks > size || r->rel_off + 16 * r->nrel > size ||
	    r->ib_off + 4 * r->ib_ndw > r->buf_size || r->ib_ndw == 0) {
		return "bad offsets";
	}
	for (uint32_t i = 0; i < r->nchunks; i++) {
		const uint8_t *c = b + r->chunks_off + 16 * i;
		uint32_t dst = rd32(c), len = rd32(c + 4), src = rd32(c + 8), kind = rd32(c + 12);
		if (dst > r->buf_size || len > r->buf_size - dst || (dst | len) & 3 || kind > 2 ||
		    (kind == 0 && (src > size || len > size - src))) {
			return "bad chunk";
		}
	}
	for (uint32_t i = 0; i < r->nrel; i++) {
		const uint8_t *x = b + r->rel_off + 16 * i;
		if (rd32(x) & 3 || rd32(x) + 4 > r->buf_size || rd32(x + 4) >= r->buf_size) {
			return "bad relocation";
		}
	}
	return 0;
}

static uint32_t img[IMG_CAP / 4];
static uint32_t got[MAXRT][MAXPIX];

static int
xfer(int fd, uint32_t cmd, uint32_t h, uint32_t off, const void *p, uint32_t len)
{
	struct ogpu_xfer x = { .handle = h, .offset = off, .user_ptr = (uint64_t)p, .len = len };
	return (int)sys3(SYS_ioctl, fd, cmd, (long)&x);
}

static int
absdiff(int a, int b)
{
	return a > b ? a - b : b - a;
}

static char
shade(uint32_t p)
{
	static const char ramp[] = " .:-=+*#%@";
	unsigned lum = ((p & 0xffu) * 3 + ((p >> 8) & 0xffu) * 6 + ((p >> 16) & 0xffu)) / 10;
	return ramp[lum * 9 / 255];
}

enum { R_PASS, R_FAIL, R_HANG, R_ERROR };
static const char *const flagnames[] = { "fbfetch", "deriv", "vs_ssbo", "linear", "transc", "flat", "branch", "ldc",
	                                 "indirect", "mrt", "kill", "vertex_id" };
#define NFLAGS 12
static unsigned flag_run[NFLAGS], flag_fail[NFLAGS];
static unsigned err_hist[8]; /* max error 0, 1, 2, 3, 4-7, 8-15, 16-63, 64+ (tests that drew) */

static int
run_test(int fd, unsigned n, unsigned total, const struct rec *r, uint32_t timeout_ms, int verbose)
{
	long t0 = now_us();
	sayn("ogpu-sweep: ", n);
	sayn("/", total);
	struct ogpu_alloc a = { .size = r->buf_size };
	long e = sys3(SYS_ioctl, fd, OGPU_ALLOC, (long)&a);
	if (e != 0) {
		sayd(" ERROR alloc", e);
		say(" ");
		say(r->name);
		say("\n");
		return R_ERROR;
	}
	/* the image: chunks, then the addresses */
	for (uint32_t i = 0; i < r->buf_size / 4; i++) {
		img[i] = 0;
	}
	uint8_t *im = (uint8_t *)img;
	for (uint32_t i = 0; i < r->nchunks; i++) {
		const uint8_t *c = r->b + r->chunks_off + 16 * i;
		uint32_t dst = rd32(c), len = rd32(c + 4), src = rd32(c + 8), kind = rd32(c + 12);
		if (kind == 0) {
			for (uint32_t k = 0; k < len; k++) {
				im[dst + k] = r->b[src + k];
			}
		} else if (kind == 1) {
			for (uint32_t k = 0; k < len / 4; k++) {
				img[dst / 4 + k] = pattern(k, src);
			}
		} else {
			for (uint32_t k = 0; k < len / 4; k++) {
				img[dst / 4 + k] = src;
			}
		}
	}
	for (uint32_t i = 0; i < r->nrel; i++) {
		const uint8_t *x = r->b + r->rel_off + 16 * i;
		uint64_t addr = a.gpu_addr + rd32(x + 4);
		img[rd32(x) / 4] = (rd32(x + 8) ? (uint32_t)(addr >> 32) : (uint32_t)addr) | rd32(x + 12);
	}
	int err = xfer(fd, OGPU_WRITE, a.handle, 0, img, r->buf_size);
	struct ogpu_submit s = { .handle = a.handle, .offset = r->ib_off, .ndw = r->ib_ndw, .timeout_ms = timeout_ms };
	int serr = err;
	if (err == 0) {
		serr = (int)sys3(SYS_ioctl, fd, OGPU_SUBMIT, (long)&s);
	}
	int rerr = 0;
	for (uint32_t k = 0; k < r->nrt && serr == 0 && rerr == 0; k++) {
		for (uint32_t y = 0; y < r->h && rerr == 0; y++) {
			rerr = xfer(fd, OGPU_READ, a.handle, r->rt_off[k] + y * r->pitch, &got[k][y * r->w], 4 * r->w);
		}
	}
	uint32_t h = a.handle;
	(void)sys3(SYS_ioctl, fd, OGPU_FREE, (long)&h);
	long dt = now_us() - t0;
	for (int k = 0; k < NFLAGS; k++) {
		flag_run[k] += (r->flags >> k) & 1;
	}
	if (err != 0 || serr != 0 || rerr != 0) {
		int hang = err == 0 && serr != 0;
		say(hang ? " HANG " : " ERROR ");
		say(r->name);
		sayd(err ? " write" : serr ? " submit" : " read", err ? err : serr ? serr : rerr);
		sayx(" rbbm", s.rbbm_status);
		sayx(" flags", r->flags);
		sayd(" ms", dt / 1000);
		say("\n");
		for (int k = 0; k < NFLAGS; k++) {
			flag_fail[k] += (r->flags >> k) & 1;
		}
		return hang ? R_HANG : R_ERROR;
	}

	/* compare */
	unsigned cov = 0, exact = 0, near = 0, bad = 0, missing = 0, extra = 0;
	int maxerr = 0, fx = -1, fy = -1, frt = -1;
	uint32_t fexp = 0, fgot = 0;
	const uint8_t *mask = r->b + r->mask_off;
	for (uint32_t k = 0; k < r->nrt; k++) {
		const uint8_t *ex = r->b + r->expect_off[k];
		uint32_t cm = r->chanmask[k];
		for (uint32_t i = 0; i < r->w * r->h; i++) {
			uint32_t e = rd32(ex + 4 * i), g = got[k][i];
			int m = mask[i], wrong = 0;
			if (m == 2) {
				continue;
			}
			uint32_t init = pattern((i / r->w) * (r->pitch / 4) + i % r->w, r->seed[k]);
			if (m == 0) {
				if (g != e) {
					extra++;
					wrong = 1;
				}
			} else if (cm) {
				int d = 0;
				for (int c = 0; c < 4; c++) {
					if ((cm >> c) & 1) {
						int x = absdiff((int)((e >> (8 * c)) & 0xffu), (int)((g >> (8 * c)) & 0xffu));
						d = x > d ? x : d;
					}
				}
				cov++;
				maxerr = d > maxerr ? d : maxerr;
				if (d == 0) {
					exact++;
				} else if (d <= (int)r->tol) {
					near++;
				} else if (g == init && e != init) {
					missing++;
					wrong = 1;
				} else {
					bad++;
					wrong = 1;
				}
			}
			if (wrong && fx < 0) {
				fx = (int)(i % r->w), fy = (int)(i / r->w), frt = (int)k, fexp = e, fgot = g;
			}
		}
	}
	int ok = bad + missing + extra == 0;
	say(ok ? " PASS " : " FAIL ");
	say(r->name);
	sayd(" cov", cov);
	sayd(" exact", exact);
	sayd(" off", near);
	sayd(" bad", bad);
	sayd(" miss", missing);
	sayd(" extra", extra);
	sayd(" max", maxerr);
	sayx(" flags", r->flags);
	sayd(" ms", dt / 1000);
	say("\n");
	if (!ok) {
		say("ogpu-sweep:   first mismatch");
		sayd(" rt", frt);
		sayd(" x", fx);
		sayd(" y", fy);
		sayx(" expected", fexp);
		sayx(" got", fgot);
		say("\n");
		for (int k = 0; k < NFLAGS; k++) {
			flag_fail[k] += (r->flags >> k) & 1;
		}
	}
	err_hist[maxerr == 0 ? 0 : maxerr == 1 ? 1 : maxerr == 2 ? 2 : maxerr == 3 ? 3 : maxerr < 8 ? 4 :
	         maxerr < 16 ? 5 : maxerr < 64 ? 6 : 7]++;
	if (!ok && verbose) {
		/* GPU | expected for color(frt); X = beyond the tolerance, _ untouched, ? don't care */
		const uint8_t *ex = r->b + r->expect_off[frt];
		char line[2 * 64 + 8];
		for (uint32_t y = 0; y < r->h; y++) {
			int q = 0;
			line[q++] = '|';
			for (uint32_t x = 0; x < r->w; x++) {
				uint32_t i = y * r->w + x, e = rd32(ex + 4 * i), g = got[frt][i];
				int d = 0;
				for (int c = 0; c < 4; c++) {
					int t = absdiff((int)((e >> (8 * c)) & 0xffu), (int)((g >> (8 * c)) & 0xffu));
					d = t > d ? t : d;
				}
				line[q++] = mask[i] == 2 ? '?' : mask[i] == 0 ? (g == e ? '_' : 'X') : d > (int)r->tol ? 'X' : shade(g);
			}
			line[q++] = '|';
			for (uint32_t x = 0; x < r->w; x++) {
				uint32_t i = y * r->w + x;
				line[q++] = mask[i] == 2 ? '?' : mask[i] == 0 ? '_' : shade(rd32(ex + 4 * i));
			}
			line[q++] = '|';
			line[q++] = '\n';
			line[q] = 0;
			say(line);
		}
	}
	return ok ? R_PASS : R_FAIL;
}

int main(int argc, char **argv);

int
main(int argc, char **argv)
{
	const char *path = "/private/var/ocean/dev/ocean-sweep.bin";
	long first = 0, count = -1, budget = 900, timeout = 0;
	static uint32_t list[64];
	unsigned nlist = 0;
	int verbose = 0;
	for (int i = 1; i < argc; i++) {
		if (streq(argv[i], "--first") && i + 1 < argc) {
			first = parse_num(argv[++i]);
		} else if (streq(argv[i], "--count") && i + 1 < argc) {
			count = parse_num(argv[++i]);
		} else if (streq(argv[i], "--tests") && i + 1 < argc) {
			const char *p = argv[++i];
			while (*p && nlist < 64) {
				list[nlist++] = (uint32_t)parse_num(p);
				while (*p >= '0' && *p <= '9')
					p++;
				while (*p && (*p < '0' || *p > '9'))
					p++;
			}
		} else if (streq(argv[i], "--budget") && i + 1 < argc) {
			budget = parse_num(argv[++i]);
		} else if (streq(argv[i], "--timeout") && i + 1 < argc) {
			timeout = parse_num(argv[++i]);
		} else if (streq(argv[i], "--verbose")) {
			verbose = 1;
		} else if (streq(argv[i], "--console")) {
			long c = sys3(SYS_open, (long)"/dev/console", O_WRONLY, 0);
			out = c >= 0 ? (int)c : 1;
			out_console = c >= 0;
			if (c >= 0) {
				(void)sys3(SYS_close, c, 0, 0);
			}
		} else if (argv[i][0] != '-') {
			path = argv[i];
		} else {
			say("ogpu-sweep: usage: ogpu-sweep [FILE] [--first N] [--count N] [--tests N,N,...] [--budget S] "
			    "[--timeout MS] [--verbose] [--console]\n");
			return 2;
		}
	}
	say("ogpu-sweep: started (CoreAnimation shader sweep via air2ir3)\n");
	long f = sys3(SYS_open, (long)path, O_RDONLY, 0);
	long size = f >= 0 ? sys3(SYS_lseek, f, 0, SEEK_END) : -1;
	const uint8_t *file = 0;
	if (size > 64) {
		long m = sys6(SYS_mmap, 0, size, PROT_READ, MAP_PRIVATE, f, 0);
		file = m < 0 && m > -4096 ? 0 : (const uint8_t *)m;
	}
	if (!file) {
		say("ogpu-sweep: cannot read ");
		say(path);
		sayd(" (open", f);
		sayd(" size", size);
		say(")\n");
		return 1;
	}
	uint32_t ntests = rd32(file + 8), index_off = rd32(file + 16);
	if (rd32(file) != SWEEP_MAGIC || rd32(file + 4) != 1 || rd32(file + 20) != (uint32_t)size ||
	    index_off + 8ull * ntests > (uint64_t)size) {
		say("ogpu-sweep: ");
		say(path);
		say(" is not a version-1 sweep file\n");
		return 1;
	}
	char ident[33];
	for (int i = 0; i < 32; i++) {
		ident[i] = (char)file[32 + i];
	}
	ident[32] = 0;
	say("ogpu-sweep: ");
	say(path);
	sayd(":", ntests);
	sayd(" tests,", size);
	say(" bytes, built ");
	say(ident);
	say("\n");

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
		say("ogpu-sweep: no /dev/oceangpu after 10 minutes\n");
		return 1;
	}
	struct ogpu_info info = { 0 };
	long r = sys3(SYS_ioctl, fd, OGPU_INFO, (long)&info);
	sayx("ogpu-sweep: INFO", (uint64_t)r);
	sayx(" chip", info.chip_id);
	sayx(" ready", info.ready);
	say("\n");
	if (r != 0 || !info.ready) {
		say("ogpu-sweep: GPU not ready, nothing run\n");
		return 1;
	}

	unsigned res[4] = { 0 }, run = 0, hangs_in_row = 0;
	long t_start = now_us();
	const char *stop = 0;
	uint32_t last = count < 0 ? ntests : (uint32_t)(first + count < ntests ? first + count : ntests);
	unsigned it, nit = nlist ? nlist : (last > first ? last - (unsigned)first : 0);
	for (it = 0; it < nit; it++) {
		unsigned n = nlist ? list[it] : (unsigned)first + it;
		if (t_start && now_us() - t_start > budget * 1000000L) {
			stop = "time budget used up";
			break;
		}
		if (n >= ntests) {
			sayn("ogpu-sweep: ", n);
			say(" ERROR no such test\n");
			res[R_ERROR]++;
			continue;
		}
		uint32_t off = rd32(file + index_off + 8 * n), sz = rd32(file + index_off + 8 * n + 4);
		struct rec rc;
		const char *why = off + (uint64_t)sz <= (uint64_t)size ? parse_rec(file + off, sz, &rc) : "outside the file";
		if (why) {
			sayn("ogpu-sweep: ", n);
			say(" ERROR record: ");
			say(why);
			say("\n");
			res[R_ERROR]++;
			continue;
		}
		int k = run_test(fd, n, ntests, &rc, timeout ? (uint32_t)timeout : rc.timeout, verbose);
		res[k]++;
		run++;
		hangs_in_row = k == R_HANG ? hangs_in_row + 1 : 0;
		info.ready = 0;
		(void)sys3(SYS_ioctl, fd, OGPU_INFO, (long)&info);
		for (int w = 0; w < 10 && !info.ready; w++) { /* give a recovery time */
			sleep_s(1);
			(void)sys3(SYS_ioctl, fd, OGPU_INFO, (long)&info);
		}
		if (!info.ready) {
			stop = "GPU not ready after this test (hung, no recovery?)";
			it++;
			break;
		}
		if (hangs_in_row >= MAX_HANGS) {
			stop = "8 hangs in a row";
			it++;
			break;
		}
	}
	(void)sys3(SYS_close, fd, 0, 0);
	long secs = t_start ? (now_us() - t_start) / 1000000L : 0;
	if (stop) {
		say("ogpu-sweep: stopped: ");
		say(stop);
		sayd(", tests not run:", (long)(nit - it));
		say("\n");
	}
	say("ogpu-sweep: summary:");
	sayd("", run);
	say(" run");
	sayd(",", res[R_PASS]);
	say(" PASS");
	sayd(",", res[R_FAIL]);
	say(" FAIL");
	sayd(",", res[R_HANG]);
	say(" HANG");
	sayd(",", res[R_ERROR]);
	say(" ERROR");
	sayd(",", secs);
	say(" s\n");
	static const char *const hn[8] = { "0", "1", "2", "3", "4-7", "8-15", "16-63", "64+" };
	say("ogpu-sweep: max error per test:");
	for (int i = 0; i < 8; i++) {
		say(" ");
		say(hn[i]);
		sayn(":", err_hist[i]);
	}
	say("\n");
	say("ogpu-sweep: failed/run by feature:");
	for (int k = 0; k < NFLAGS; k++) {
		say(" ");
		say(flagnames[k]);
		sayd("", flag_fail[k]);
		sayn("/", flag_run[k]);
	}
	say("\n");
	int all = res[R_PASS] == (nlist ? nlist : ntests);
	say(all ? "ogpu-sweep: all shaders match the CPU reference\n" : "ogpu-sweep: done (not all PASS)\n");
	flush();
	return all ? 0 : 1;
}
