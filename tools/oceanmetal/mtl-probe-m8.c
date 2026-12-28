/*
 * mtl-probe M8 test: the M7 CoreAnimation shader pairs (docs/metal-m7-validation.md)
 * through the Metal API on OceanMetal.
 *
 * 1. Library smoke test: newLibraryWithURL: on QuartzCore's default.metallib
 *    (the call CoreAnimation makes), functionNames, newFunctionWithName: of
 *    one function, newDefaultLibrary (mtl-probe has none: nil expected).
 * 2. The M7 functions live in QuartzCore.framework/default.pipelinelib/functions
 *    (an LPPM container of 451 small metallibs, the Nth one equals
 *    build/metalre-sh/pl/libs/NNN.metallib on the PC): the probe cuts out
 *    numbers 3, 4, 5 and 70 and loads them with newLibraryWithData:
 *    (dispatch_data), then newFunctionWithName: "fixed_vert_lph_spc" /
 *    "fixed_frag_lph_cph" (the driver binds them to the shader cache by HASH).
 * 3. Per pipe ("grad" 003+004, "tex" 005+070): MTLRenderPipelineDescriptor with
 *    the M7 vertex descriptor and an RGBA8Unorm attachment ->
 *    newRenderPipelineStateWithDescriptor:error:; a 64x64 RGBA8 target filled
 *    with 0x55555555, loadAction Load; setViewport (0, 0, 64, 64, 0.5, 1: M7's
 *    depth mapping), vertex data (grad: setVertexBuffer: of an MTLBuffer;
 *    tex: setVertexBytes:), the MVP / texture matrix (setVertexBytes: 2 / 3),
 *    tex: lod bias (setFragmentBytes: 2), the 16x16 texture (setFragmentTexture: 3)
 *    and a default MTLSamplerDescriptor sampler (nearest, clamp to edge;
 *    setFragmentSamplerState: 0); drawPrimitives Triangle 0 3; commit, wait,
 *    getBytes.
 * 4. Compared with the CPU reference images of tools/oceangpu/airref (M7)
 *    as ogpu-pipe does: coverage exact, 1/255 per channel. The images are
 *    build/oceangpu/m7/expect_{grad,tex}.h, made on the PC from Apple's shaders
 *    and embedded at build time (-DOM_M8_EXPECT; never committed). Without
 *    them the test prints the coverage only.
 * The scene data (m8-scene.h) is shared with m8-host.c, which checks offline
 * that the driver emits exactly gen-pipe.py's M7 streams for these calls.
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"
#include "m8-scene.h"

#ifdef OM_M8_EXPECT
#include "expect_grad.h"
#include "expect_tex.h"
#endif

#define QC_METALLIB "/System/Library/Frameworks/QuartzCore.framework/default.metallib"
#define QC_PIPELINELIB "/System/Library/Frameworks/QuartzCore.framework/default.pipelinelib/functions"

ssize_t read(int fd, void *buf, size_t n);
int64_t lseek(int fd, int64_t off, int whence);
typedef id dispatch_data_t;
dispatch_data_t dispatch_data_create(const void *buffer, size_t size, id queue, void *destructor);

int mtl_probe_m8(id dev, void (*say)(const char *));
int g_m10 = 1;          /* mtl-probe.c: --no-m10 clears it */

static void (*say)(const char *);

static SEL S(const char *n) { return sel_registerName(n); }
static id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static id msg_id_id(id o, const char *s, id a) { return ((id (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static id msg_id_u64(id o, const char *s, uint64_t a) { return ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static void msg_v(id o, const char *s) { ((void (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v_id(id o, const char *s, id a) { ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v_u64(id o, const char *s, uint64_t a) { ((void (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static id msg_id_id_err(id o, const char *s, id a, id *e) { return ((id (*)(id, SEL, id, id *))objc_msgSend)(o, S(s), a, e); }
static void msg_v_id_u64_u64(id o, const char *s, id a, uint64_t b, uint64_t c)
{
	((void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend)(o, S(s), a, b, c);
}
static void msg_v_ptr_u64_u64(id o, const char *s, const void *a, uint64_t b, uint64_t c)
{
	((void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend)(o, S(s), a, b, c);
}
static void msg_v_id_u64(id o, const char *s, id a, uint64_t b) { ((void (*)(id, SEL, id, uint64_t))objc_msgSend)(o, S(s), a, b); }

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

static uint8_t *
slurp(const char *path, size_t *len)
{
	int fd = open(path, 0);
	if (fd < 0) {
		return NULL;
	}
	int64_t sz = lseek(fd, 0, 2);
	uint8_t *b = sz > 0 && lseek(fd, 0, 0) == 0 ? malloc((size_t)sz) : NULL;
	size_t got = 0;
	while (b && got < (size_t)sz) {
		ssize_t r = read(fd, b + got, (size_t)sz - got);
		if (r <= 0) {
			free(b);
			b = NULL;
		} else {
			got += (size_t)r;
		}
	}
	(void)close(fd);
	*len = got;
	return b;
}

static uint64_t
rd64(const uint8_t *p)
{
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--) {
		v = v << 8 | p[i];
	}
	return v;
}

/* the INDEXth metallib of the LPPM container (header u64 at 0x20: offset of
 * the first one; each MTLB header holds its file size at 0x10) */
static int
lppm_lib(const uint8_t *b, size_t n, unsigned index, const uint8_t **lib, size_t *size)
{
	if (n < 0x30 || b[0] != 'L' || b[1] != 'P' || b[2] != 'P' || b[3] != 'M') {
		return 0;
	}
	uint64_t o = rd64(b + 0x20);
	for (unsigned i = 0;; i++) {
		if (o + 0x58 > n || b[o] != 'M' || b[o + 1] != 'T' || b[o + 2] != 'L' || b[o + 3] != 'B') {
			return 0;
		}
		uint64_t sz = rd64(b + o + 0x10);
		if (sz < 0x58 || sz > n - o) {
			return 0;
		}
		if (i == index) {
			*lib = b + o;
			*size = (size_t)sz;
			return 1;
		}
		o += sz;
	}
}

static id
fn_from_pl(id dev, const uint8_t *pl, size_t pln, unsigned index, id name)
{
	const uint8_t *lb;
	size_t ln;
	if (!lppm_lib(pl, pln, index, &lb, &ln)) {
		sayu("mtl-probe: M8: pipelinelib function library ", index);
		say(" not found in " QC_PIPELINELIB "\n");
		return NULL;
	}
	dispatch_data_t data = dispatch_data_create(lb, ln, NULL, NULL);   /* DESTRUCTOR_DEFAULT: copies */
	id err = NULL;
	id lib = msg_id_id_err(dev, "newLibraryWithData:error:", data, &err);
	if (data) {
		objc_release(data);
	}
	id fn = lib ? msg_id_id(lib, "newFunctionWithName:", name) : NULL;
	sayu("mtl-probe: M8: pipelinelib/", index);
	sayu(" (", ln);
	say(" bytes): newLibraryWithData: ");
	say(lib ? "ok" : "nil");
	say_err(err);
	say(", newFunctionWithName: ");
	say(fn ? "ok" : "nil");
	if (fn) {
		sayu(" functionType ", msg_u64(fn, "functionType"));
	}
	say("\n");
	if (lib) {
		objc_release(lib);
	}
	return fn;
}

static void
library_smoke(id dev)
{
	id url = msg_id_id((id)objc_getClass("NSURL"), "fileURLWithPath:", OCEAN_CFSTR(QC_METALLIB));
	id err = NULL;
	id lib = msg_id_id_err(dev, "newLibraryWithURL:error:", url, &err);
	id names = lib ? msg_id(lib, "functionNames") : NULL;
	say("mtl-probe: M8 library: newLibraryWithURL: " QC_METALLIB ": ");
	say(lib ? "ok" : "nil");
	say_err(err);
	if (lib) {
		sayu(", functionNames count ", msg_u64(names, "count"));
		id fn = msg_id_id(lib, "newFunctionWithName:", OCEAN_CFSTR("fixed_frag_lph_cph"));
		say(", newFunctionWithName: fixed_frag_lph_cph ");
		say(fn ? "ok" : "nil");
		if (fn) {
			sayu(" functionType ", msg_u64(fn, "functionType"));
			objc_release(fn);
		}
		id none = msg_id_id(lib, "newFunctionWithName:", OCEAN_CFSTR("ocean_no_such_function"));
		say(none ? ", unknown name: NOT nil" : ", unknown name: nil");
		objc_release(lib);
	}
	say("\n");
	id dl = msg_id(dev, "newDefaultLibrary");
	say(dl ? "mtl-probe: M8 library: newDefaultLibrary: a library (unexpected for mtl-probe)\n"
	       : "mtl-probe: M8 library: newDefaultLibrary: nil (mtl-probe has no default.metallib): ok\n");
	if (dl) {
		objc_release(dl);
	}
}

struct mtl_region {
	uint64_t x, y, z, w, h, d;
};
struct mtl_viewport {
	double x, y, w, h, znear, zfar;
};

static id
new_tex(id dev, uint64_t w, uint64_t h)
{
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)((id)objc_getClass("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), 70 /* RGBA8Unorm */, w, h, NO);
	msg_v_u64(td, "setUsage:", 0x5);        /* ShaderRead | RenderTarget */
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

static int
absdiff(int a, int b)
{
	return a > b ? a - b : b - a;
}

static char
shade(uint32_t p)
{
	static const char ramp[] = " .:-=+*#%@";
	if (p == M8_SENTINEL) {
		return '_';
	}
	unsigned lum = ((p & 0xffu) * 3 + ((p >> 8) & 0xffu) * 6 + ((p >> 16) & 0xffu)) / 10;
	return ramp[lum * 9 / 255];
}

static uint32_t got[M8_W * M8_H];

/* ogpu-pipe's comparison and ASCII view */
static int
compare(const char *name, const uint32_t *expect)
{
	unsigned gotcov = 0;
	for (int i = 0; i < M8_W * M8_H; i++) {
		gotcov += got[i] != M8_SENTINEL;
	}
	if (expect == NULL) {
		say("mtl-probe: M8 ");
		say(name);
		sayu(": got covered ", gotcov);
		say(" (built without build/oceangpu/m7/expect_*.h: not compared; M7 expects grad 1590, tex 1779)\n");
		return gotcov != 0;
	}
	unsigned exact = 0, nearc = 0, bad = 0, missing = 0, spill = 0, covered = 0;
	int maxerr = 0, firstbad = -1;
	for (int i = 0; i < M8_W * M8_H; i++) {
		uint32_t e = expect[i], g = got[i];
		covered += e != M8_SENTINEL;
		if (e == M8_SENTINEL || g == M8_SENTINEL) {
			if (e != g) {
				if (e == M8_SENTINEL) {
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
			int d = absdiff((int)((e >> c) & 0xffu), (int)((g >> c) & 0xffu));
			m = d > m ? d : m;
		}
		maxerr = m > maxerr ? m : maxerr;
		if (m == 0) {
			exact++;
		} else if (m <= 1) {
			nearc++;
		} else {
			bad++;
			if (firstbad < 0) {
				firstbad = i;
			}
		}
	}
	say("mtl-probe: M8 ");
	say(name);
	sayu(": expected covered ", covered);
	sayu(" got covered ", gotcov);
	sayu(" exact ", exact);
	sayu(" off-by-1 ", nearc);
	sayu(" mismatching ", bad + missing + spill);
	sayu(" (value ", bad);
	sayu(" missing ", missing);
	sayu(" extra ", spill);
	sayu(") max error ", (uint64_t)maxerr);
	say("\n");
	if (firstbad >= 0) {
		sayu("mtl-probe: M8 first mismatch x ", (uint64_t)(firstbad % M8_W));
		sayu(" y ", (uint64_t)(firstbad / M8_W));
		sayx(" expected ", expect[firstbad]);
		sayx(" got ", got[firstbad]);
		say("\n");
	}
	char line[2 * M8_W + 8];
	for (int y = 0; y < M8_H; y += 2) {
		int n = 0;
		line[n++] = '|';
		for (int x = 0; x < M8_W; x++) {
			int i = y * M8_W + x;
			uint32_t e = expect[i], g = got[i];
			int m = 0;
			if ((e == M8_SENTINEL) != (g == M8_SENTINEL)) {
				m = 255;
			} else if (e != M8_SENTINEL) {
				for (int c = 0; c < 32; c += 8) {
					int d = absdiff((int)((e >> c) & 0xffu), (int)((g >> c) & 0xffu));
					m = d > m ? d : m;
				}
			}
			line[n++] = m > 1 ? 'X' : shade(g);
		}
		line[n++] = '|';
		for (int x = 0; x < M8_W; x++) {
			line[n++] = shade(expect[y * M8_W + x]);
		}
		line[n++] = '|';
		line[n++] = '\n';
		line[n] = 0;
		say(line);
	}
	return bad + missing + spill == 0;
}

/* the M7 pipeline (grad: TEX 0, tex: 1) with its vertex descriptor; +1 or nil */
static id
new_pipe(id dev, const char *name, id vf, id ff, int tex)
{
	id pd = msg_id(msg_id((id)objc_getClass("MTLRenderPipelineDescriptor"), "alloc"), "init");
	msg_v_id(pd, "setVertexFunction:", vf);
	msg_v_id(pd, "setFragmentFunction:", ff);
	msg_v_u64(msg_id_u64(msg_id(pd, "colorAttachments"), "objectAtIndexedSubscript:", 0), "setPixelFormat:", 70);
	id vd = msg_id((id)objc_getClass("MTLVertexDescriptor"), "vertexDescriptor");
	id as = msg_id(vd, "attributes");
	struct {
		uint64_t index, format, offset;
	} at[3] = { { 0, 31 /* Float4 */, 0 }, { 1, 29 /* Float2 */, 16 }, { 3, 9 /* UChar4Normalized */, tex ? 24 : 16 } };
	for (int i = 0; i < 3; i++) {
		if (!tex && at[i].index == 1) {
			continue;
		}
		id a = msg_id_u64(as, "objectAtIndexedSubscript:", at[i].index);
		msg_v_u64(a, "setFormat:", at[i].format);
		msg_v_u64(a, "setOffset:", at[i].offset);
		msg_v_u64(a, "setBufferIndex:", 0);
	}
	id l0 = msg_id_u64(msg_id(vd, "layouts"), "objectAtIndexedSubscript:", 0);
	msg_v_u64(l0, "setStride:", tex ? sizeof(struct m8_vtx_tex) : sizeof(struct m8_vtx_grad));
	msg_v_u64(l0, "setStepFunction:", 1);
	msg_v_u64(l0, "setStepRate:", 1);
	msg_v_id(pd, "setVertexDescriptor:", vd);
	id err = NULL;
	id ps = msg_id_id_err(dev, "newRenderPipelineStateWithDescriptor:error:", pd, &err);
	msg_v(pd, "release");
	say("mtl-probe: M8 ");
	say(name);
	say(": newRenderPipelineStateWithDescriptor: ");
	say(ps ? "ok" : "nil");
	say_err(err);
	say("\n");
	return ps;
}

/* the grad pass of the M8 test on RT: setViewport, cull/winding, vertex buffer, MVP bytes, one
 * triangle; returns the (autoreleased) command buffer, not committed */
static id
encode_grad(id q, id ps, id rt, id vbuf)
{
	id rpd = msg_id((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", rt);
	msg_v_u64(ca, "setLoadAction:", 1);     /* Load */
	msg_v_u64(ca, "setStoreAction:", 1);
	id cb = msg_id(q, "commandBuffer");
	id enc = msg_id_id(cb, "renderCommandEncoderWithDescriptor:", rpd);
	msg_v_id(enc, "setRenderPipelineState:", ps);
	struct mtl_viewport vp = { 0, 0, M8_W, M8_H, M8_VP_ZNEAR, M8_VP_ZFAR };
	((void (*)(id, SEL, struct mtl_viewport))objc_msgSend)(enc, S("setViewport:"), vp);
	msg_v_u64(enc, "setCullMode:", 0);
	msg_v_u64(enc, "setFrontFacingWinding:", 1);
	msg_v_u64(enc, "setTriangleFillMode:", 0);
	msg_v_id_u64_u64(enc, "setVertexBuffer:offset:atIndex:", vbuf, 0, 0);
	msg_v_ptr_u64_u64(enc, "setVertexBytes:length:atIndex:", m8_mvp, sizeof(m8_mvp), 2);
	((void (*)(id, SEL, uint64_t, uint64_t, uint64_t))objc_msgSend)(enc, S("drawPrimitives:vertexStart:vertexCount:"),
	    3 /* Triangle */, 0, 3);
	msg_v(enc, "endEncoding");
	return cb;
}

static int
run_pipe(id dev, id q, const char *name, id vf, id ff, int tex, const uint32_t *expect)
{
	id ps = new_pipe(dev, name, vf, ff, tex);
	if (ps == NULL) {
		return 0;
	}
	/* target, texture, sampler, buffers */
	id rt = new_tex(dev, M8_W, M8_H);
	for (int i = 0; i < M8_W * M8_H; i++) {
		got[i] = M8_SENTINEL;
	}
	if (rt) {
		tex_put(rt, got, M8_W, M8_H);
	}
	id t16 = NULL, samp = NULL, vbuf = NULL;
	if (tex) {
		static uint32_t texels[M8_TEX_W * M8_TEX_H];
		for (unsigned j = 0; j < M8_TEX_H; j++) {
			for (unsigned i = 0; i < M8_TEX_W; i++) {
				texels[j * M8_TEX_W + i] = m8_texel(i, j);
			}
		}
		t16 = new_tex(dev, M8_TEX_W, M8_TEX_H);
		if (t16) {
			tex_put(t16, texels, M8_TEX_W, M8_TEX_H);
		}
		id sd = msg_id(msg_id((id)objc_getClass("MTLSamplerDescriptor"), "alloc"), "init");  /* nearest, clamp to edge */
		samp = msg_id_id(dev, "newSamplerStateWithDescriptor:", sd);
		msg_v(sd, "release");
	} else {
		vbuf = ((id (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend)(dev,
		    S("newBufferWithBytes:length:options:"), m8_grad_vtx, sizeof(m8_grad_vtx), 0);
	}
	if (rt == NULL || (tex && (t16 == NULL || samp == NULL)) || (!tex && vbuf == NULL)) {
		say("mtl-probe: M8: texture/sampler/buffer creation failed: FAIL\n");
		return 0;
	}
	/* the pass */
	id rpd = msg_id((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", rt);
	msg_v_u64(ca, "setLoadAction:", 1);     /* Load: keep the 0x55555555 fill */
	msg_v_u64(ca, "setStoreAction:", 1);
	id cb = msg_id(q, "commandBuffer");
	id enc = msg_id_id(cb, "renderCommandEncoderWithDescriptor:", rpd);
	msg_v_id(enc, "setRenderPipelineState:", ps);
	struct mtl_viewport vp = { 0, 0, M8_W, M8_H, M8_VP_ZNEAR, M8_VP_ZFAR };
	((void (*)(id, SEL, struct mtl_viewport))objc_msgSend)(enc, S("setViewport:"), vp);
	/* no culling; counter-clockwise front faces give M7's GRAS_SU_CNTL (FRONT_CW 0) */
	msg_v_u64(enc, "setCullMode:", 0);
	msg_v_u64(enc, "setFrontFacingWinding:", 1);
	msg_v_u64(enc, "setTriangleFillMode:", 0);
	if (tex) {
		msg_v_ptr_u64_u64(enc, "setVertexBytes:length:atIndex:", m8_tex_vtx, sizeof(m8_tex_vtx), 0);
	} else {
		msg_v_id_u64_u64(enc, "setVertexBuffer:offset:atIndex:", vbuf, 0, 0);
	}
	msg_v_ptr_u64_u64(enc, "setVertexBytes:length:atIndex:", m8_mvp, sizeof(m8_mvp), 2);
	if (tex) {
		msg_v_ptr_u64_u64(enc, "setVertexBytes:length:atIndex:", m8_texmat, sizeof(m8_texmat), 3);
		msg_v_ptr_u64_u64(enc, "setFragmentBytes:length:atIndex:", m8_lodbias, sizeof(m8_lodbias), 2);
		msg_v_id_u64(enc, "setFragmentTexture:atIndex:", t16, 3);
		msg_v_id_u64(enc, "setFragmentSamplerState:atIndex:", samp, 0);
	}
	((void (*)(id, SEL, uint64_t, uint64_t, uint64_t))objc_msgSend)(enc, S("drawPrimitives:vertexStart:vertexCount:"),
	    3 /* Triangle */, 0, 3);
	msg_v(enc, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	uint64_t st = msg_u64(cb, "status");
	tex_get(rt, got, M8_W, M8_H);
	say("mtl-probe: M8 ");
	say(name);
	sayu(": command buffer status ", st);
	say(st == 4 ? " (Completed)\n" : " (not Completed)\n");
	int ok = st == 4 && compare(name, expect);
	say("mtl-probe: M8 ");
	say(name);
	say(ok ? (expect ? ": PASS (matches the M7 CPU reference within 1/255)\n" : ": drew something (not compared)\n")
	       : ": FAIL\n");
	msg_v(rt, "release");
	if (t16) {
		msg_v(t16, "release");
	}
	if (samp) {
		msg_v(samp, "release");
	}
	if (vbuf) {
		msg_v(vbuf, "release");
	}
	msg_v(ps, "release");
	return ok;
}

/* ------------------------------------------------------------ M10 timing */

void mtl_probe_m10_report(const char *what, const char *mode, uint32_t n, uint64_t ticks, int ok);

/* pixels of GOT that differ from REF by more than 1/255 or in coverage */
static unsigned
mismatches(const uint32_t *ref)
{
	unsigned bad = 0;
	for (int i = 0; i < M8_W * M8_H; i++) {
		uint32_t e = ref[i], g = got[i];
		if ((e == M8_SENTINEL) != (g == M8_SENTINEL)) {
			bad++;
			continue;
		}
		for (int c = 0; c < 32; c += 8) {
			if (absdiff((int)((e >> c) & 0xffu), (int)((g >> c) & 0xffu)) > 1) {
				bad++;
				break;
			}
		}
	}
	return bad;
}

#define M10_FRAMES 200

/* M10_FRAMES command buffers of the grad draw (one each, loadAction Load onto the same target),
 * in three modes: legacy (copy-and-block), M10 waiting after every commit, M10 pipelined
 * (commit all, wait for the last). The image must match the M7 reference (or, without it, the
 * same in every mode). */
static int
m8_timing(id dev, id q, id vf, id ff, const uint32_t *expect)
{
	static uint32_t ref[M8_W * M8_H];
	static const char *const mode[3] = { "legacy sync", "M10 sync", "M10 async" };
	int have_ref = expect != NULL, ok = 1;
	if (expect) {
		for (int i = 0; i < M8_W * M8_H; i++) {
			ref[i] = expect[i];
		}
	}
	BOOL can_async = ((BOOL (*)(id, SEL, SEL))objc_msgSend)(dev, S("respondsToSelector:"), S("oceanAsyncCommits")) &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(dev, S("oceanAsyncCommits"));
	id ps = new_pipe(dev, "grad (timing)", vf, ff, 0);
	if (ps == NULL) {
		return 0;
	}
	for (int m = 0; m < 3; m++) {
		if (m > 0 && !can_async) {
			say("mtl-probe: M10 grad ");
			say(mode[m]);
			say(": skipped (no asynchronous commits: kernel API 1, no IB ring or no thread)\n");
			continue;
		}
		((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetLegacyCommits:"), m == 0);
		/* resources made in this mode (legacy: shadow copies) */
		id rt = new_tex(dev, M8_W, M8_H);
		id vbuf = ((id (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend)(dev,
		    S("newBufferWithBytes:length:options:"), m8_grad_vtx, sizeof(m8_grad_vtx), 0);
		if (rt == NULL || vbuf == NULL) {
			say("mtl-probe: M10 grad: texture/buffer creation failed: FAIL\n");
			ok = 0;
			break;
		}
		for (int i = 0; i < M8_W * M8_H; i++) {
			got[i] = M8_SENTINEL;
		}
		tex_put(rt, got, M8_W, M8_H);
		void *pool = objc_autoreleasePoolPush();
		id warm = encode_grad(q, ps, rt, vbuf);         /* warm-up: shader code, arena, slots */
		msg_v(warm, "commit");
		msg_v(warm, "waitUntilCompleted");
		objc_autoreleasePoolPop(pool);
		id last = NULL;
		uint64_t t0 = mach_absolute_time();
		for (int f = 0; f < M10_FRAMES; f++) {
			pool = objc_autoreleasePoolPush();
			id cb = encode_grad(q, ps, rt, vbuf);
			msg_v(cb, "commit");
			if (m < 2) {
				msg_v(cb, "waitUntilCompleted");
			}
			if (f == M10_FRAMES - 1) {
				last = objc_retain(cb);
			}
			objc_autoreleasePoolPop(pool);
		}
		msg_v(last, "waitUntilCompleted");
		uint64_t t1 = mach_absolute_time();
		uint64_t st = msg_u64(last, "status");
		objc_release(last);
		tex_get(rt, got, M8_W, M8_H);
		if (!have_ref) {
			for (int i = 0; i < M8_W * M8_H; i++) {
				ref[i] = got[i];
			}
			have_ref = 1;
		}
		unsigned bad = mismatches(ref);
		int pass = st == 4 && bad == 0;
		ok &= pass;
		mtl_probe_m10_report("grad", mode[m], M10_FRAMES, t1 - t0, pass);
		if (!pass) {
			sayu("mtl-probe: M10 grad: last status ", st);
			sayu(", mismatching pixels ", bad);
			say(expect ? " (against the M7 reference)\n" : " (against the first mode's image)\n");
		}
		msg_v(rt, "release");
		msg_v(vbuf, "release");
	}
	((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetLegacyCommits:"), NO);
	msg_v(ps, "release");
	return ok;
}

int
mtl_probe_m8(id dev, void (*say_fn)(const char *))
{
	say = say_fn;
	say("mtl-probe: M8: CoreAnimation shaders through the Metal API (library, pipeline, encoder state)\n");
	library_smoke(dev);
	size_t pln = 0;
	uint8_t *pl = slurp(QC_PIPELINELIB, &pln);
	if (pl == NULL) {
		say("mtl-probe: M8: cannot read " QC_PIPELINELIB ": FAIL\n");
		return 0;
	}
	id vs[2], fs[2];
	vs[0] = fn_from_pl(dev, pl, pln, M8_GRAD_VS_LIB, OCEAN_CFSTR(M8_VS_NAME));
	fs[0] = fn_from_pl(dev, pl, pln, M8_GRAD_FS_LIB, OCEAN_CFSTR(M8_FS_NAME));
	vs[1] = fn_from_pl(dev, pl, pln, M8_TEX_VS_LIB, OCEAN_CFSTR(M8_VS_NAME));
	fs[1] = fn_from_pl(dev, pl, pln, M8_TEX_FS_LIB, OCEAN_CFSTR(M8_FS_NAME));
	free(pl);
#ifdef OM_M8_EXPECT
	const uint32_t *ex[2] = { m7_expect_grad, m7_expect_tex };
#else
	const uint32_t *ex[2] = { NULL, NULL };
#endif
	id q = msg_id(dev, "newCommandQueue");
	int ok = q != NULL;
	static const char *const names[2] = { "grad", "tex" };
	for (int i = 0; i < 2; i++) {
		if (vs[i] && fs[i] && q) {
			ok &= run_pipe(dev, q, names[i], vs[i], fs[i], i == 1, ex[i]);
		} else {
			ok = 0;
		}
	}
	say(ok ? "mtl-probe: M8 PASS\n" : "mtl-probe: M8 FAIL\n");
	int m10 = 1;
	if (g_m10 && vs[0] && fs[0] && q) {
		m10 = m8_timing(dev, q, vs[0], fs[0], ex[0]);
		say(m10 ? "mtl-probe: M10 grad timing PASS\n" : "mtl-probe: M10 grad timing FAIL\n");
	}
	for (int i = 0; i < 2; i++) {
		if (vs[i]) {
			objc_release(vs[i]);
		}
		if (fs[i]) {
			objc_release(fs[i]);
		}
	}
	if (q) {
		objc_release(q);
	}
	return ok && m10;
}
