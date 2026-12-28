/*
 * mtl-probe tile check (docs/metal-tile-shaders.md): the tile-shader queries
 * CoreAnimation can reach must agree with supportsTileShaders NO.
 *
 * - supportsTileShaders NO, supportsFamily: Apple4..Apple7 NO (every Apple
 *   family from 4 on implies tile shaders / imageblocks);
 * - newRenderPipelineStateWithTileDescriptor:options:reflection:error: with
 *   an MTLTileRenderPipelineDescriptor: nil and an NSError (not a silent nil:
 *   CoreAnimation's get_tile_pipeline aborts with the error's description);
 *   the completionHandler: form calls its block once, without a pipeline and
 *   with an error;
 * - a render encoder on a 16x16 BGRA8 target: tileWidth / tileHeight 0, the
 *   pass (clear only) completes (status 4);
 * - dispatchThreadsPerTile: in a second pass fails that command buffer
 *   (status 5) instead of being dropped.
 * Prints "mtl-probe: M11 tile queries: ...: PASS" or FAIL.
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

int mtl_probe_tile(id dev, void (*say)(const char *));

struct mtl_size {
	uint64_t w, h, d;
};
struct mtl_clear_color {
	double r, g, b, a;
};

static SEL S(const char *n) { return sel_registerName(n); }
static id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static BOOL msg_b(id o, const char *s) { return ((BOOL (*)(id, SEL))objc_msgSend)(o, S(s)); }
static BOOL msg_b_q(id o, const char *s, uint64_t a) { return ((BOOL (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static id msg_id_id(id o, const char *s, id a) { return ((id (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static id msg_id_u64(id o, const char *s, uint64_t a) { return ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static void msg_v(id o, const char *s) { ((void (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v_id(id o, const char *s, id a) { ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v_u64(id o, const char *s, uint64_t a) { ((void (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }

static void (*say)(const char *);

static void
sayu(const char *label, uint64_t v)
{
	char b[24];
	int i = 23;
	b[i] = 0;
	do {
		b[--i] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	say(label);
	say(&b[i]);
}

static volatile int g_calls;
static volatile int g_cb_ps, g_cb_err;

/* one command buffer with a clearing render pass on RT; TILE: dispatchThreadsPerTile: in it.
 * Returns the status; *TW / *TH get the encoder's tileWidth / tileHeight. */
static uint64_t
pass(id q, id rt, int tile, uint64_t *tw, uint64_t *th)
{
	id rpd = msg_id((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", rt);
	msg_v_u64(ca, "setLoadAction:", 2);     /* Clear */
	msg_v_u64(ca, "setStoreAction:", 1);    /* Store */
	struct mtl_clear_color cc = { 0.25, 0.5, 0.75, 1.0 };
	((void (*)(id, SEL, struct mtl_clear_color))objc_msgSend)(ca, S("setClearColor:"), cc);
	id cb = msg_id(q, "commandBuffer");
	id enc = cb ? msg_id_id(cb, "renderCommandEncoderWithDescriptor:", rpd) : NULL;
	if (enc == NULL) {
		return 0;
	}
	if (tw) {
		*tw = msg_u64(enc, "tileWidth");
		*th = msg_u64(enc, "tileHeight");
	}
	if (tile) {
		struct mtl_size s = { 16, 16, 1 };
		((void (*)(id, SEL, struct mtl_size))objc_msgSend)(enc, S("dispatchThreadsPerTile:"), s);
	}
	msg_v(enc, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	return msg_u64(cb, "status");
}

int
mtl_probe_tile(id dev, void (*sayfn)(const char *))
{
	say = sayfn;
	BOOL tiles = msg_b(dev, "supportsTileShaders");
	int fam = 0;
	for (uint64_t f = 1004; f <= 1007; f++) {
		fam |= msg_b_q(dev, "supportsFamily:", f);
	}

	/* tile pipeline: no tile function needed, the device refuses any descriptor */
	id td = msg_id(msg_id((id)objc_getClass("MTLTileRenderPipelineDescriptor"), "alloc"), "init");
	if (td) {
		id ca = msg_id_u64(msg_id(td, "colorAttachments"), "objectAtIndexedSubscript:", 0);
		msg_v_u64(ca, "setPixelFormat:", 80);   /* BGRA8Unorm */
		msg_v_u64(td, "setThreadgroupSizeMatchesTileSize:", 1);
	}
	id err = NULL, refl = (id)1;
	id tps = td ? ((id (*)(id, SEL, id, uint64_t, id *, id *))objc_msgSend)(dev,
	    S("newRenderPipelineStateWithTileDescriptor:options:reflection:error:"), td, 0, &refl, &err) : NULL;
	int sync_ok = td && tps == NULL && err != NULL;
	char desc[200];
	desc[0] = 0;
	if (err) {
		id d = msg_id(err, "localizedDescription");
		if (!d || !CFStringGetCString((CFStringRef)d, desc, sizeof(desc), kCFStringEncodingUTF8)) {
			desc[0] = 0;
		}
	}
	g_calls = g_cb_ps = g_cb_err = 0;
	if (td) {
		((void (*)(id, SEL, id, uint64_t, void (^)(id, id, id)))objc_msgSend)(dev,
		    S("newRenderPipelineStateWithTileDescriptor:options:completionHandler:"), td, 0, ^(id p, id r, id e) {
			    (void)r;
			    g_calls++;
			    g_cb_ps = p != NULL;
			    g_cb_err = e != NULL;
		    });
	}
	int handler_ok = g_calls == 1 && !g_cb_ps && g_cb_err;
	if (tps) {
		msg_v(tps, "release");
	}
	if (td) {
		msg_v(td, "release");
	}

	/* render encoder */
	id q = msg_id(dev, "newCommandQueue");
	id texd = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)((id)objc_getClass("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), 80, 16, 16, NO);
	msg_v_u64(texd, "setUsage:", 4);        /* RenderTarget */
	id rt = q ? msg_id_id(dev, "newTextureWithDescriptor:", texd) : NULL;
	uint64_t tw = 99, th = 99;
	uint64_t st1 = rt ? pass(q, rt, 0, &tw, &th) : 0;
	uint64_t st2 = rt ? pass(q, rt, 1, NULL, NULL) : 0;

	say("mtl-probe: M11 tile queries: supportsTileShaders ");
	say(tiles ? "YES" : "NO");
	say(fam ? ", an Apple4+ family YES" : ", Apple4-7 NO");
	say(", tile pipeline ");
	say(!td ? "(no MTLTileRenderPipelineDescriptor)" : tps ? "made" : err ? "nil + error" : "nil without error");
	if (desc[0]) {
		say(" (");
		say(desc);
		say(")");
	}
	sayu(", completionHandler: calls ", (uint64_t)g_calls);
	say(handler_ok ? " (nil, error)" : " (wrong)");
	sayu(", tileWidth ", tw);
	sayu(" tileHeight ", th);
	sayu(", pass status ", st1);
	sayu(", with dispatchThreadsPerTile: status ", st2);
	int pass_ok = !tiles && !fam && sync_ok && handler_ok && tw == 0 && th == 0 && st1 == 4 && st2 == 5;
	say(pass_ok ? ": PASS\n" : ": FAIL\n");
	if (rt) {
		msg_v(rt, "release");
	}
	if (q) {
		msg_v(q, "release");
	}
	return pass_ok;
}
