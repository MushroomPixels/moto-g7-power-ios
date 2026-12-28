/*
 * mtl-probe M11 test: compute through the Metal API on OceanMetal
 * (docs/metal-m11.md).
 *
 * 1. Library: the M11 test kernels (m11-kernels.ll, ours: build/oceanmetal/m11/
 *    m11.metallib from mk-m11.py, embedded at build time with -DOM_M11_LIB)
 *    through newLibraryWithData:, newFunctionWithName: (functionType 3 =
 *    kernel). The shader cache must hold them (tools/oceanmetal/mkcache-m11.sh).
 * 2. Pipelines: newComputePipelineStateWithFunction:error:, the
 *    options:reflection:error: and completionHandler: forms;
 *    maxTotalThreadsPerThreadgroup, threadExecutionWidth.
 * 3. "pattern": dispatchThreadgroups 16 x 64 of m11_pattern (setBuffer,
 *    setBytes); out[gid] = gid * 0x9e3779b1 ^ K and ids[gid] = tg << 16 | lid
 *    are compared on the CPU.
 * 4. "non-uniform": dispatchThreads 1000 (threadgroups of 64, the last one
 *    partial): 0..999 must be right; whether 1000..1023 kept their sentinel
 *    (the A506 masks the extra threads of HLSQ_CS_NDRANGE's GLOBALSIZE) is
 *    reported, not required.
 * 5. "reduce": m11_reduce, 8 groups of 32 with setThreadgroupMemoryLength:
 *    threadgroup memory, a barrier and a per-group sum.
 * 6. "image": m11_image reads an RGBA8Unorm texture (setTexture: 0) and writes
 *    a BGRA8Unorm one (setTexture: 1, ShaderWrite): dst = src.zyx, 1 - w.
 * 7. "sample": m11_sample samples a texture with a default sampler
 *    (setSamplerState:) at the pixel centres into a float4 buffer.
 * 8. CoreAnimation: the 3 kernels of QuartzCore's default.metallib in the cache
 *    (compute_apl, compute_apl_fast, sum_apl_and_compute_dimming_factor) make
 *    pipelines; tile_downsample_1 (a tile shader) must be refused and the
 *    device must say supportsTileShaders NO.
 * 9. "apl_fast": compute_apl_fast dispatched (m11-scene.h): its constexpr
 *    sampler (linear, pixel coordinates, clamp to zero, decoded from the AIR
 *    word in the cache) reads 2x2 averages of a 32x8 RGBA8 texture, half the
 *    threads past its edge; the two group sums are compared on the CPU.
 * Each step prints a PASS / FAIL line, then "mtl-probe: M11 PASS" or "M11 FAIL".
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"
#include "m11-scene.h"

#ifdef OM_M11_LIB
#include "m11_metallib.h"
#endif

#define QC_METALLIB "/System/Library/Frameworks/QuartzCore.framework/default.metallib"

typedef id dispatch_data_t;
dispatch_data_t dispatch_data_create(const void *buffer, size_t size, id queue, void *destructor);

int mtl_probe_m11(id dev, void (*say)(const char *));

static void (*say)(const char *);

struct mtl_size {
	uint64_t w, h, d;
};
struct mtl_region {
	uint64_t x, y, z, w, h, d;
};

static SEL S(const char *n) { return sel_registerName(n); }
static id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static BOOL msg_b(id o, const char *s) { return ((BOOL (*)(id, SEL))objc_msgSend)(o, S(s)); }
static id msg_id_id(id o, const char *s, id a) { return ((id (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v(id o, const char *s) { ((void (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v_id(id o, const char *s, id a) { ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v_u64(id o, const char *s, uint64_t a) { ((void (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static id msg_id_id_err(id o, const char *s, id a, id *e) { return ((id (*)(id, SEL, id, id *))objc_msgSend)(o, S(s), a, e); }
static void msg_v_id_u64(id o, const char *s, id a, uint64_t b) { ((void (*)(id, SEL, id, uint64_t))objc_msgSend)(o, S(s), a, b); }
static void msg_v_u64_u64(id o, const char *s, uint64_t a, uint64_t b) { ((void (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(o, S(s), a, b); }
static void msg_v_id_u64_u64(id o, const char *s, id a, uint64_t b, uint64_t c)
{
	((void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend)(o, S(s), a, b, c);
}
static void msg_v_ptr_u64_u64(id o, const char *s, const void *a, uint64_t b, uint64_t c)
{
	((void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend)(o, S(s), a, b, c);
}
static void msg_v_size_size(id o, const char *s, struct mtl_size a, struct mtl_size b)
{
	((void (*)(id, SEL, struct mtl_size, struct mtl_size))objc_msgSend)(o, S(s), a, b);
}

static void
sayn(const char *label, uint64_t v, int hex)
{
	char b[24];
	int i = 23;
	b[i] = 0;
	do {
		unsigned d = (unsigned)(v % (hex ? 16 : 10));
		b[--i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		v /= hex ? 16 : 10;
	} while (v);
	if (hex) {
		b[--i] = 'x';
		b[--i] = '0';
	}
	say(label);
	say(&b[i]);
}
static void sayu(const char *l, uint64_t v) { sayn(l, v, 0); }
static void sayx(const char *l, uint64_t v) { sayn(l, v, 1); }

static void
say_err(id err)
{
	if (err) {
		char b[300];
		id d = msg_id(err, "localizedDescription");
		if (d && CFStringGetCString((CFStringRef)d, b, sizeof(b), kCFStringEncodingUTF8)) {
			say(" (error: ");
			say(b);
			say(")");
		}
	}
}

static int g_ok;

static void
result(const char *what, int pass)
{
	say(": ");
	say(pass ? "PASS" : "FAIL");
	say("\n");
	(void)what;
	g_ok &= pass;
}

static id
pipeline(id dev, id fn, const char *name)
{
	id err = NULL;
	id ps = fn ? msg_id_id_err(dev, "newComputePipelineStateWithFunction:error:", fn, &err) : NULL;
	say("mtl-probe: M11 pipeline ");
	say(name);
	say(": ");
	say(ps ? "ok" : "nil");
	say_err(err);
	if (ps) {
		sayu(", maxTotalThreadsPerThreadgroup ", msg_u64(ps, "maxTotalThreadsPerThreadgroup"));
		sayu(", threadExecutionWidth ", msg_u64(ps, "threadExecutionWidth"));
		sayu(", staticThreadgroupMemoryLength ", msg_u64(ps, "staticThreadgroupMemoryLength"));
	}
	say("\n");
	return ps;
}

static id
new_buf(id dev, uint64_t len, uint32_t fill)
{
	id b = ((id (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(dev, S("newBufferWithLength:options:"), len, 0);
	uint32_t *p = b ? ((uint32_t *(*)(id, SEL))objc_msgSend)(b, S("contents")) : NULL;
	for (uint64_t i = 0; p && i < len / 4; i++) {
		p[i] = fill;
	}
	return b;
}

static uint32_t *
contents(id b)
{
	return ((uint32_t *(*)(id, SEL))objc_msgSend)(b, S("contents"));
}

static id
new_tex(id dev, uint64_t fmt, uint64_t w, uint64_t h, uint64_t usage)
{
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)((id)objc_getClass("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), fmt, w, h, NO);
	msg_v_u64(td, "setUsage:", usage);
	return msg_id_id(dev, "newTextureWithDescriptor:", td);
}

static void
tex_put(id t, const uint32_t *p, uint64_t w, uint64_t h)
{
	struct mtl_region rg = { 0, 0, 0, w, h, 1 };
	((void (*)(id, SEL, struct mtl_region, uint64_t, const void *, uint64_t))objc_msgSend)(t,
	    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), rg, 0, p, w * 4);
}

static void
tex_get(id t, uint32_t *p, uint64_t w, uint64_t h)
{
	struct mtl_region rg = { 0, 0, 0, w, h, 1 };
	((void (*)(id, SEL, void *, uint64_t, struct mtl_region, uint64_t))objc_msgSend)(t,
	    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), p, w * 4, rg, 0);
}

/* encoder of a new command buffer; both are autoreleased (+0: commandBuffer and
 * computeCommandEncoder are not new/alloc/copy selectors), so the caller must not release *cb */
static id
begin(id q, id *cb)
{
	*cb = msg_id(q, "commandBuffer");
	return *cb ? msg_id(*cb, "computeCommandEncoder") : NULL;
}

static uint64_t
finish(id cb, id enc)
{
	msg_v(enc, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	return msg_u64(cb, "status");
}

static int
absdiff(int a, int b)
{
	return a > b ? a - b : b - a;
}

static int
near8(uint32_t a, uint32_t b)
{
	for (int c = 0; c < 32; c += 8) {
		if (absdiff((int)((a >> c) & 0xffu), (int)((b >> c) & 0xffu)) > 1) {
			return 0;
		}
	}
	return 1;
}

static void
t_pattern(id dev, id q, id ps, int threads)
{
	uint32_t n = threads ? 1024 : M11_PAT_N;       /* 1024: room past the 1000-thread grid */
	id out = new_buf(dev, n * 4, 0xdeadbeefu), ids = new_buf(dev, n * 4, 0xdeadbeefu);
	id cb;
	id enc = begin(q, &cb);
	if (!out || !ids || !enc) {
		say("mtl-probe: M11 pattern: no buffers / encoder");
		result("pattern", 0);
		return;
	}
	uint32_t k = M11_PAT_K;
	msg_v_id(enc, "setComputePipelineState:", ps);
	msg_v_id_u64_u64(enc, "setBuffer:offset:atIndex:", out, 0, 0);
	msg_v_ptr_u64_u64(enc, "setBytes:length:atIndex:", &k, 4, 1);
	msg_v_id_u64_u64(enc, "setBuffer:offset:atIndex:", ids, 0, 2);
	struct mtl_size local = { M11_PAT_LOCAL, 1, 1 };
	if (threads) {
		struct mtl_size grid = { M11_PAT_THREADS, 1, 1 };
		msg_v_size_size(enc, "dispatchThreads:threadsPerThreadgroup:", grid, local);
	} else {
		struct mtl_size groups = { M11_PAT_GROUPS, 1, 1 };
		msg_v_size_size(enc, "dispatchThreadgroups:threadsPerThreadgroup:", groups, local);
	}
	uint64_t st = finish(cb, enc);
	const uint32_t *o = contents(out), *d = contents(ids);
	uint32_t want_n = threads ? M11_PAT_THREADS : M11_PAT_N, bad = 0, first = 0xffffffffu, past = 0;
	for (uint32_t i = 0; i < want_n; i++) {
		uint32_t eo = (i * 0x9e3779b1u) ^ k, ei = (i / M11_PAT_LOCAL) << 16 | (i % M11_PAT_LOCAL);
		if (o[i] != eo || d[i] != ei) {
			if (!bad++) {
				first = i;
			}
		}
	}
	for (uint32_t i = want_n; i < n; i++) {
		past += o[i] != 0xdeadbeefu || d[i] != 0xdeadbeefu;
	}
	say(threads ? "mtl-probe: M11 non-uniform: dispatchThreads 1000 in threadgroups of 64: status "
		    : "mtl-probe: M11 pattern: dispatchThreadgroups 16 x 64: status ");
	sayu("", st);
	sayu(", ", want_n - bad);
	sayu("/", want_n);
	say(" threads right");
	if (bad) {
		sayu(", first wrong ", first);
		sayx(" out ", o[first]);
		sayx(" ids ", d[first]);
	}
	if (threads) {
		say(past ? ", threads past the grid ran (" : ", partial threadgroup masked by the hardware (");
		sayu("", past);
		say(" of 24 sentinels overwritten)");
	}
	result("pattern", st == 4 && bad == 0);
	msg_v(out, "release");
	msg_v(ids, "release");
}

static void
t_reduce(id dev, id q, id ps)
{
	id in = new_buf(dev, M11_RED_N * 4, 0), out = new_buf(dev, M11_RED_GROUPS * 4, 0xdeadbeefu);
	id cb;
	id enc = begin(q, &cb);
	if (!in || !out || !enc) {
		say("mtl-probe: M11 reduce: no buffers / encoder");
		result("reduce", 0);
		return;
	}
	uint32_t *p = contents(in);
	for (uint32_t i = 0; i < M11_RED_N; i++) {
		p[i] = i * 7u + 1u;
	}
	msg_v_id(enc, "setComputePipelineState:", ps);
	msg_v_id_u64_u64(enc, "setBuffer:offset:atIndex:", in, 0, 0);
	msg_v_id_u64_u64(enc, "setBuffer:offset:atIndex:", out, 0, 1);
	msg_v_u64_u64(enc, "setThreadgroupMemoryLength:atIndex:", M11_RED_TGMEM, 0);
	struct mtl_size groups = { M11_RED_GROUPS, 1, 1 }, local = { M11_RED_LOCAL, 1, 1 };
	msg_v_size_size(enc, "dispatchThreadgroups:threadsPerThreadgroup:", groups, local);
	uint64_t st = finish(cb, enc);
	const uint32_t *o = contents(out);
	unsigned good = 0;
	for (uint32_t g = 0; g < M11_RED_GROUPS; g++) {
		uint32_t s = 0;
		for (uint32_t i = 0; i < M11_RED_LOCAL; i++) {
			s += (g * M11_RED_LOCAL + i) * 7u * 3u + 3u + 1u;
		}
		good += o[g] == s;
	}
	sayu("mtl-probe: M11 reduce: threadgroup memory + barrier, 8 groups of 32: status ", st);
	sayu(", ", good);
	sayu("/", M11_RED_GROUPS);
	sayx(" group sums right, out[0] ", o[0]);
	result("reduce", st == 4 && good == M11_RED_GROUPS);
	msg_v(in, "release");
	msg_v(out, "release");
}

static uint32_t g_img[M11_IMG_W * M11_IMG_H];

static void
t_image(id dev, id q, id ps)
{
	id src = new_tex(dev, 70 /* RGBA8Unorm */, M11_IMG_W, M11_IMG_H, 0x1 /* ShaderRead */);
	id dst = new_tex(dev, 80 /* BGRA8Unorm */, M11_IMG_W, M11_IMG_H, 0x3 /* ShaderRead | ShaderWrite */);
	id cb;
	id enc = begin(q, &cb);
	if (!src || !dst || !enc) {
		say("mtl-probe: M11 image: no textures / encoder");
		result("image", 0);
		return;
	}
	for (uint32_t y = 0; y < M11_IMG_H; y++) {
		for (uint32_t x = 0; x < M11_IMG_W; x++) {
			g_img[y * M11_IMG_W + x] = m11_img_src(x, y);
		}
	}
	tex_put(src, g_img, M11_IMG_W, M11_IMG_H);
	for (uint32_t i = 0; i < M11_IMG_W * M11_IMG_H; i++) {
		g_img[i] = 0x55555555u;
	}
	tex_put(dst, g_img, M11_IMG_W, M11_IMG_H);
	msg_v_id(enc, "setComputePipelineState:", ps);
	msg_v_id_u64(enc, "setTexture:atIndex:", src, 0);
	msg_v_id_u64(enc, "setTexture:atIndex:", dst, 1);
	struct mtl_size groups = { M11_IMG_W / M11_IMG_LOCAL, M11_IMG_H / M11_IMG_LOCAL, 1 };
	struct mtl_size local = { M11_IMG_LOCAL, M11_IMG_LOCAL, 1 };
	msg_v_size_size(enc, "dispatchThreadgroups:threadsPerThreadgroup:", groups, local);
	uint64_t st = finish(cb, enc);
	tex_get(dst, g_img, M11_IMG_W, M11_IMG_H);
	unsigned good = 0, untouched = 0;
	int first = -1;
	for (uint32_t y = 0; y < M11_IMG_H; y++) {
		for (uint32_t x = 0; x < M11_IMG_W; x++) {
			uint32_t s = m11_img_src(x, y), g = g_img[y * M11_IMG_W + x];
			/* written (s.b, s.g, s.r, 1 - s.a) into BGRA memory order: bytes s.r s.g s.b 255-s.a */
			uint32_t want = (s & 0xffffffu) | (255u - (s >> 24)) << 24;
			if (near8(g, want)) {
				good++;
			} else if (first < 0) {
				first = (int)(y * M11_IMG_W + x);
			}
			untouched += g == 0x55555555u;
		}
	}
	sayu("mtl-probe: M11 image: read RGBA8 texture 0, write BGRA8 texture 1, 32x32: status ", st);
	sayu(", ", good);
	sayu("/", M11_IMG_W * M11_IMG_H);
	sayu(" pixels right (+-1), untouched ", untouched);
	if (first >= 0) {
		sayu(", first wrong ", (uint64_t)first);
		sayx(" = ", g_img[first]);
	}
	result("image", st == 4 && good == M11_IMG_W * M11_IMG_H);
	msg_v(src, "release");
	msg_v(dst, "release");
}

static void
t_sample(id dev, id q, id ps)
{
	id src = new_tex(dev, 70, M11_SMP_W, M11_SMP_H, 0x1);
	id out = new_buf(dev, M11_SMP_W * M11_SMP_H * 16, 0xdeadbeefu);
	id sd = msg_id(msg_id((id)objc_getClass("MTLSamplerDescriptor"), "alloc"), "init");
	id samp = sd ? msg_id_id(dev, "newSamplerStateWithDescriptor:", sd) : NULL;
	id cb;
	id enc = begin(q, &cb);
	if (!src || !out || !samp || !enc) {
		say("mtl-probe: M11 sample: no texture / buffer / sampler / encoder");
		result("sample", 0);
		return;
	}
	static uint32_t px[M11_SMP_W * M11_SMP_H];
	for (uint32_t y = 0; y < M11_SMP_H; y++) {
		for (uint32_t x = 0; x < M11_SMP_W; x++) {
			px[y * M11_SMP_W + x] = m11_smp_src(x, y);
		}
	}
	tex_put(src, px, M11_SMP_W, M11_SMP_H);
	float dim[4] = { 1.0f / M11_SMP_W, 1.0f / M11_SMP_H, (float)M11_SMP_W, 0.0f };
	msg_v_id(enc, "setComputePipelineState:", ps);
	msg_v_id_u64(enc, "setTexture:atIndex:", src, 0);
	msg_v_id_u64(enc, "setSamplerState:atIndex:", samp, 0);
	msg_v_id_u64_u64(enc, "setBuffer:offset:atIndex:", out, 0, 0);
	msg_v_ptr_u64_u64(enc, "setBytes:length:atIndex:", dim, 16, 1);
	struct mtl_size groups = { M11_SMP_W / M11_SMP_LOCAL, M11_SMP_H / M11_SMP_LOCAL, 1 };
	struct mtl_size local = { M11_SMP_LOCAL, M11_SMP_LOCAL, 1 };
	msg_v_size_size(enc, "dispatchThreadgroups:threadsPerThreadgroup:", groups, local);
	uint64_t st = finish(cb, enc);
	const float *o = (const float *)(const void *)contents(out);
	unsigned good = 0;
	int first = -1;
	for (uint32_t i = 0; i < M11_SMP_W * M11_SMP_H; i++) {
		int ok = 1;
		for (int c = 0; c < 4; c++) {
			float want = (float)((px[i] >> (8 * c)) & 0xffu) / 255.0f, d = o[4 * i + c] - want;
			ok &= d < 0.003f && d > -0.003f;
		}
		good += ok;
		if (!ok && first < 0) {
			first = (int)i;
		}
	}
	sayu("mtl-probe: M11 sample: default sampler (nearest), 16x16 into a float4 buffer: status ", st);
	sayu(", ", good);
	sayu("/", M11_SMP_W * M11_SMP_H);
	say(" texels right");
	if (first >= 0) {
		sayu(", first wrong ", (uint64_t)first);
		sayu(" r*1000 = ", (uint64_t)(o[4 * first] * 1000.0f));
	}
	result("sample", st == 4 && good == M11_SMP_W * M11_SMP_H);
	msg_v(src, "release");
	msg_v(out, "release");
	msg_v(samp, "release");
	msg_v(sd, "release");
}

static int g_handler_calls;
static id g_handler_ps;

/* 9: compute_apl_fast with its constexpr sampler (docs/metal-constexpr-samplers.md) */
static void
t_apl_fast(id dev, id ps)
{
	id q = msg_id(dev, "newCommandQueue");
	id src = new_tex(dev, 70, M11_APL_W, M11_APL_H, 0x1);
	id lut = new_buf(dev, M11_APL_LUT, 0);
	id out = new_buf(dev, M11_APL_GROUPS * 16, 0xdeadbeefu);
	id cb = NULL;
	id enc = q ? begin(q, &cb) : NULL;
	if (!src || !lut || !out || !enc) {
		say("mtl-probe: M11 apl_fast: no queue / texture / buffers / encoder");
		result("apl_fast", 0);
		return;
	}
	static uint32_t px[M11_APL_W * M11_APL_H];
	for (uint32_t y = 0; y < M11_APL_H; y++) {
		for (uint32_t x = 0; x < M11_APL_W; x++) {
			px[y * M11_APL_W + x] = m11_apl_src(x, y);
		}
	}
	tex_put(src, px, M11_APL_W, M11_APL_H);
	uint16_t *l = (uint16_t *)(void *)contents(lut);
	for (uint32_t k = 0; k < 32768; k++) {
		l[k] = (uint16_t)(k << 1);      /* gamma_to_linear: the half with bits 2k (identity for 0, .25, .5, ...) */
	}
	uint8_t uniforms[48] = { 0 };   /* use_p3 0: no colour matrix */
	msg_v_id(enc, "setComputePipelineState:", ps);
	msg_v_id_u64(enc, "setTexture:atIndex:", src, 0);
	msg_v_ptr_u64_u64(enc, "setBytes:length:atIndex:", uniforms, sizeof(uniforms), 0);
	msg_v_id_u64_u64(enc, "setBuffer:offset:atIndex:", out, 0, 2);
	msg_v_id_u64_u64(enc, "setBuffer:offset:atIndex:", lut, 0, 3);
	msg_v_u64_u64(enc, "setThreadgroupMemoryLength:atIndex:", M11_APL_TGMEM, 0);
	struct mtl_size groups = { M11_APL_GROUPS, 1, 1 };
	struct mtl_size local = { M11_APL_LOCAL, M11_APL_LOCAL, 1 };
	msg_v_size_size(enc, "dispatchThreadgroups:threadsPerThreadgroup:", groups, local);
	uint64_t st = finish(cb, enc);
	const float *o = (const float *)(const void *)contents(out);
	unsigned good = 0;
	for (uint32_t g = 0; g < M11_APL_GROUPS; g++) {
		unsigned want[3];
		m11_apl_expect(g, want);
		int ok = o[4 * g + 3] >= 1.0f && o[4 * g + 3] <= 16.0f;  /* w: the number of simdgroups */
		for (int c = 0; c < 3; c++) {
			float d = o[4 * g + c] * 4.0f - (float)want[c];
			ok &= d < 0.01f && d > -0.01f;
		}
		good += ok;
		sayu(g ? ", group 1 rgb*4 " : "mtl-probe: M11 apl_fast: compute_apl_fast, constexpr sampler s#0 "
		     "(linear, pixel, clamp to zero), group 0 rgb*4 ", (uint64_t)(o[4 * g] * 4.0f));
		sayu("/", (uint64_t)(o[4 * g + 1] * 4.0f));
		sayu("/", (uint64_t)(o[4 * g + 2] * 4.0f));
		sayu(" (want ", want[0]);
		sayu("/", want[1]);
		sayu("/", want[2]);
		say(")");
	}
	sayu(", status ", st);
	result("apl_fast", st == 4 && good == M11_APL_GROUPS);
	msg_v(src, "release");
	msg_v(lut, "release");
	msg_v(out, "release");
	msg_v(q, "release");
}

static void
apple_kernels(id dev)
{
	id url = msg_id_id((id)objc_getClass("NSURL"), "fileURLWithPath:", OCEAN_CFSTR(QC_METALLIB));
	id err = NULL;
	id lib = msg_id_id_err(dev, "newLibraryWithURL:error:", url, &err);
	if (lib == NULL) {
		say("mtl-probe: M11 CoreAnimation kernels: newLibraryWithURL: " QC_METALLIB ": nil");
		say_err(err);
		result("ca", 0);
		return;
	}
	static const char *const names[] = { "compute_apl", "compute_apl_fast", "sum_apl_and_compute_dimming_factor" };
	id cfn[3] = { OCEAN_CFSTR("compute_apl"), OCEAN_CFSTR("compute_apl_fast"),
		      OCEAN_CFSTR("sum_apl_and_compute_dimming_factor") };
	int made = 0;
	id fast = NULL;
	for (unsigned i = 0; i < 3; i++) {
		id fn = msg_id_id(lib, "newFunctionWithName:", cfn[i]);
		id ps = pipeline(dev, fn, names[i]);
		made += ps != NULL;
		if (ps && i == 1) {
			fast = ps;
		} else if (ps) {
			msg_v(ps, "release");
		}
		if (fn) {
			msg_v(fn, "release");
		}
	}
	say("mtl-probe: M11 CoreAnimation kernels: ");
	sayu("", (uint64_t)made);
	say("/3 pipelines");
	result("ca", made == 3);
	if (fast) {
		t_apl_fast(dev, fast);
		msg_v(fast, "release");
	} else {
		say("mtl-probe: M11 apl_fast: no compute_apl_fast pipeline");
		result("apl_fast", 0);
	}
	id fn = msg_id_id(lib, "newFunctionWithName:", OCEAN_CFSTR("tile_downsample_1"));
	err = NULL;
	id ps = fn ? msg_id_id_err(dev, "newComputePipelineStateWithFunction:error:", fn, &err) : NULL;
	BOOL tiles = msg_b(dev, "supportsTileShaders");
	say("mtl-probe: M11 tile shaders: tile_downsample_1 pipeline ");
	say(ps ? "made (unexpected)" : "refused");
	say_err(err);
	say(tiles ? ", supportsTileShaders YES (unexpected)" : ", supportsTileShaders NO (CoreAnimation keeps its non-tile path)");
	result("tile", fn != NULL && ps == NULL && !tiles);
	if (ps) {
		msg_v(ps, "release");
	}
	if (fn) {
		msg_v(fn, "release");
	}
	msg_v(lib, "release");
}

/* mtl-probe-surf.c: a pipeline of m11_sample (texture 0, sampler 0 -> float4 buffer 0; dim in
 * buffer 1), or NULL (built without the M11 library, or not in the shader cache) */
id mtl_probe_m11_sample_pipeline(id dev);

id
mtl_probe_m11_sample_pipeline(id dev)
{
#ifdef OM_M11_LIB
	dispatch_data_t data = dispatch_data_create(m11_metallib, sizeof(m11_metallib), NULL, NULL);
	id err = NULL;
	id lib = data ? msg_id_id_err(dev, "newLibraryWithData:error:", data, &err) : NULL;
	if (data) {
		objc_release(data);
	}
	id fn = lib ? msg_id_id(lib, "newFunctionWithName:", OCEAN_CFSTR("m11_sample")) : NULL;
	err = NULL;
	id ps = fn ? msg_id_id_err(dev, "newComputePipelineStateWithFunction:error:", fn, &err) : NULL;
	if (fn) {
		msg_v(fn, "release");
	}
	if (lib) {
		msg_v(lib, "release");
	}
	return ps;
#else
	(void)dev;
	return NULL;
#endif
}

int
mtl_probe_m11(id dev, void (*sayfn)(const char *))
{
	say = sayfn;
	g_ok = 1;
	say("mtl-probe: M11: compute (computeCommandEncoder, compute pipelines, dispatches)\n");
#ifndef OM_M11_LIB
	say("mtl-probe: M11: built without build/oceanmetal/m11/m11_metallib.h (tools/oceanmetal/mk-m11.py): only the "
	    "CoreAnimation kernels\n");
	apple_kernels(dev);
#else
	dispatch_data_t data = dispatch_data_create(m11_metallib, sizeof(m11_metallib), NULL, NULL);
	id err = NULL;
	id lib = msg_id_id_err(dev, "newLibraryWithData:error:", data, &err);
	if (data) {
		objc_release(data);
	}
	say("mtl-probe: M11 library: newLibraryWithData: m11.metallib (");
	sayu("", sizeof(m11_metallib));
	say(" bytes): ");
	say(lib ? "ok" : "nil");
	say_err(err);
	static const char *const names[] = { "m11_pattern", "m11_reduce", "m11_image", "m11_sample" };
	id cfn[4] = { OCEAN_CFSTR("m11_pattern"), OCEAN_CFSTR("m11_reduce"), OCEAN_CFSTR("m11_image"),
		      OCEAN_CFSTR("m11_sample") };
	id fn[4] = { 0 };
	int types = 1;
	for (unsigned i = 0; lib && i < 4; i++) {
		fn[i] = msg_id_id(lib, "newFunctionWithName:", cfn[i]);
		types &= fn[i] && msg_u64(fn[i], "functionType") == 3;
	}
	say(types ? ", 4 kernels, functionType 3" : ", newFunctionWithName: / functionType wrong");
	result("library", lib && types);
	id cmd = msg_id(dev, "newCommandQueue");
	id ps[4] = { 0 };
	for (unsigned i = 0; i < 4; i++) {
		ps[i] = pipeline(dev, fn[i], names[i]);
	}
	/* the other creation forms, on m11_pattern */
	id refl = (id)1;
	err = NULL;
	id p2 = fn[0] ? ((id (*)(id, SEL, id, uint64_t, id *, id *))objc_msgSend)(dev,
	    S("newComputePipelineStateWithFunction:options:reflection:error:"), fn[0], 0, &refl, &err) : NULL;
	g_handler_calls = 0;
	g_handler_ps = NULL;
	if (fn[0]) {
		((void (*)(id, SEL, id, void (^)(id, id)))objc_msgSend)(dev,
		    S("newComputePipelineStateWithFunction:completionHandler:"), fn[0], ^(id p, id e) {
			    (void)e;
			    g_handler_calls++;
			    g_handler_ps = p;
		    });
	}
	say("mtl-probe: M11 pipeline forms: options:reflection:error: ");
	say(p2 ? "ok" : "nil");
	say(refl == NULL ? " (reflection nil)" : " (reflection set)");
	sayu(", completionHandler: calls ", (uint64_t)g_handler_calls);
	say(g_handler_ps ? " with a pipeline" : " without a pipeline");
	result("forms", p2 && refl == NULL && g_handler_calls == 1 && g_handler_ps);
	if (p2) {
		msg_v(p2, "release");
	}
	int all = ps[0] && ps[1] && ps[2] && ps[3] && cmd;
	if (!all) {
		say("mtl-probe: M11: pipelines missing (is m11.metallib in the shader cache? tools/oceanmetal/mkcache-m11.sh)");
		result("pipelines", 0);
	} else {
		t_pattern(dev, cmd, ps[0], 0);
		t_pattern(dev, cmd, ps[0], 1);
		t_reduce(dev, cmd, ps[1]);
		t_image(dev, cmd, ps[2]);
		t_sample(dev, cmd, ps[3]);
	}
	for (unsigned i = 0; i < 4; i++) {
		if (ps[i]) {
			msg_v(ps[i], "release");
		}
		if (fn[i]) {
			msg_v(fn[i], "release");
		}
	}
	if (cmd) {
		msg_v(cmd, "release");
	}
	if (lib) {
		msg_v(lib, "release");
	}
	apple_kernels(dev);
#endif
	say(g_ok ? "mtl-probe: M11 PASS\n" : "mtl-probe: M11 FAIL\n");
	return g_ok;
}
