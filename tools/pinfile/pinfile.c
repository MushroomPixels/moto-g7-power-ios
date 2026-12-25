/*
 * pinfile: f2fs pinned-file helper for ocean's Android (static, no libc).
 *
 *   pinfile test  PATH         create PATH, pin it, report whether the pin held
 *   pinfile alloc PATH BYTES   create PATH, pin it, preallocate BYTES, print map
 *   pinfile map   PATH         print the physical extents (FIEMAP)
 *   pinfile scan  DEV FROM LEN  print 4 KiB blocks of DEV (bytes FROM..FROM+LEN)
 *                              starting with "OCEANPIN": offset and the index after it
 *
 * A pinned f2fs file is never moved by garbage collection and is updated in
 * place, so its blocks stay where FIEMAP says: XNU reads the iOS root image
 * straight from those sectors of userdata. Map lines:
 *   EXT <logical> <physical> <length> <flags>   (bytes; physical from the
 *   start of the partition the file system is on)
 *
 * Build: tools/pinfile/build.sh (clang, aarch64, -nostdlib -static).
 */
typedef unsigned long u64;
typedef unsigned int u32;
typedef long i64;

#define AT_FDCWD        (-100)
#define O_RDWR          02
#define O_CREAT         0100
#define O_EXCL          0200
#define F2FS_IOC_SET_PIN_FILE   0x4004f50dUL    /* _IOW(0xf5, 13, __u32) */
#define F2FS_IOC_GET_PIN_FILE   0x8004f50eUL    /* _IOR(0xf5, 14, __u32) */
#define FS_IOC_FIEMAP           0xc020660bUL    /* _IOWR('f', 11, struct fiemap) */
#define FIEMAP_FLAG_SYNC        1u
#define FIEMAP_EXTENT_LAST      1u

static i64 sys(long n, long a, long b, long c, long d)
{
	register long x8 __asm__("x8") = n;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x3 __asm__("x3") = d;
	__asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
	return x0;
}
#define openat(p, f, m)         sys(56, AT_FDCWD, (long)(p), f, m)
#define closefd(fd)             sys(57, fd, 0, 0, 0)
#define writefd(fd, b, n)       sys(64, fd, (long)(b), n, 0)
#define ioctl(fd, r, a)         sys(29, fd, (long)(r), (long)(a), 0)
#define fallocate(fd, off, len) sys(47, fd, 0, off, len)
#define fsync(fd)               sys(82, fd, 0, 0, 0)

static void out(const char *s) { long n = 0; while (s[n]) n++; writefd(1, s, n); }
static void num(u64 v)
{
	char b[24]; int i = 23; b[i] = 0;
	do { b[--i] = '0' + v % 10; v /= 10; } while (v);
	out(b + i);
}
static void numl(const char *k, i64 v)
{
	out(k);
	if (v < 0) { out("-"); num((u64)-v); } else num((u64)v);
	out("\n");
}
static int eq(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return *a == *b; }
static u64 parse(const char *s) { u64 v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); return v; }
__attribute__((noreturn)) static void quit(int c) { sys(93, c, 0, 0, 0); __builtin_unreachable(); }

struct fiemap_extent { u64 logical, physical, length, r64[2]; u32 flags, r32[3]; };
struct fiemap { u64 start, length; u32 flags, mapped, count, reserved; struct fiemap_extent ext[64]; };
static struct fiemap fm;

static int print_map(int fd)
{
	u64 start = 0, total = 0;
	int n = 0;
	for (;;) {
		fm.start = start; fm.length = ~0UL; fm.flags = FIEMAP_FLAG_SYNC;
		fm.mapped = 0; fm.count = 64; fm.reserved = 0;
		i64 r = ioctl(fd, FS_IOC_FIEMAP, &fm);
		if (r) { numl("FIEMAP failed ", r); return 1; }
		if (!fm.mapped) break;
		for (u32 i = 0; i < fm.mapped; i++) {
			struct fiemap_extent *e = &fm.ext[i];
			out("EXT "); num(e->logical); out(" "); num(e->physical); out(" ");
			num(e->length); out(" "); num(e->flags); out("\n");
			total += e->length; n++;
			start = e->logical + e->length;
			if (e->flags & FIEMAP_EXTENT_LAST) goto done;
		}
	}
done:
	numl("EXTENTS ", n);
	numl("MAPPED ", (i64)total);
	return 0;
}

static int pin_new(const char *path)
{
	i64 fd = openat(path, O_RDWR | O_CREAT | O_EXCL, 0600);
	if (fd < 0) { numl("open failed ", fd); quit(1); }
	u32 one = 1, got = 0;
	i64 r = ioctl(fd, F2FS_IOC_SET_PIN_FILE, &one);
	numl("SET_PIN ", r);
	i64 g = ioctl(fd, F2FS_IOC_GET_PIN_FILE, &got);
	numl("GET_PIN ", g);
	/* GET_PIN returns the pinned file's GC-failure count (0 when fresh),
	 * not a flag: SET_PIN's own result is what says the pin took. */
	numl("PIN_GC_FAILURES ", got);
	if (r || g) { out("PIN NOT SUPPORTED\n"); quit(2); }
	return (int)fd;
}

__attribute__((used)) static void cmain(long argc, char **argv)
{
	if (argc >= 3 && eq(argv[1], "test")) {
		int fd = pin_new(argv[2]);
		i64 r = fallocate(fd, 0, 2L << 20);
		numl("FALLOCATE ", r);
		if (!r) print_map(fd);
		closefd(fd);
		quit(r ? 3 : 0);
	}
	if (argc >= 4 && eq(argv[1], "alloc")) {
		int fd = pin_new(argv[2]);
		i64 r = fallocate(fd, 0, (long)parse(argv[3]));
		numl("FALLOCATE ", r);
		if (r) quit(3);
		numl("FSYNC ", fsync(fd));
		int m = print_map(fd);
		closefd(fd);
		quit(m);
	}
	if (argc >= 3 && eq(argv[1], "map")) {
		i64 fd = openat(argv[2], 0, 0);
		if (fd < 0) { numl("open failed ", fd); quit(1); }
		quit(print_map((int)fd));
	}
	if (argc >= 5 && eq(argv[1], "scan")) {
		static unsigned char buf[1 << 20];
		i64 fd = openat(argv[2], 0, 0);
		if (fd < 0) { numl("open failed ", fd); quit(1); }
		u64 from = parse(argv[3]) & ~4095UL, len = parse(argv[4]), hits = 0;
		for (u64 off = from; off < from + len; off += sizeof(buf)) {
			i64 n = sys(67, fd, (long)buf, sizeof(buf), (long)off);     /* pread64 */
			if (n <= 0) break;
			for (i64 b = 0; b + 4096 <= n; b += 4096) {
				const char *m = "OCEANPIN";
				int k = 0;
				while (k < 8 && buf[b + k] == (unsigned char)m[k]) k++;
				if (k == 8 && hits++ < 16) {
					u64 idx = 0;
					for (int j = 0; j < 8; j++) idx |= (u64)buf[b + 8 + j] << (8 * j);
					out("HIT "); num(off + (u64)b); out(" idx "); num(idx); out("\n");
				}
			}
		}
		numl("HITS ", (i64)hits);
		quit(0);
	}
	out("usage: pinfile test PATH | alloc PATH BYTES | map PATH | scan DEV FROM LEN\n");
	quit(64);
}

__asm__(".globl _start\n_start:\n ldr x0, [sp]\n add x1, sp, #8\n bl cmain\n");
