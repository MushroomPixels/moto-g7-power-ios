/*
 * Where a CoreAnimation frame's CPU time goes in the driver (om_perf.h
 * version 3), always on:
 *  - timing wrappers around the device / library / texture methods that
 *    allocate or compile (newTexture*, newBuffer*, newRenderPipelineState*,
 *    newFunction*, replaceRegion:): class_replaceMethod over our own
 *    implementations once the classes are set up, so their files stay as
 *    they are; the om_note of the method is inside the time;
 *  - the "frame CPU:" line after each frame line (cmdbuf.c fl_emit): the
 *    window's counter deltas per frame, the frame line's encode time split
 *    into what the driver's timed code took and the rest (CoreAnimation
 *    itself, and driver methods that are not timed: their om_note calls are
 *    counted). The counters are process-wide (every thread and command
 *    buffer, inside and outside the encode window), so the split is an
 *    estimate; a rest close to the encode time means the CPU goes to CA.
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"

IMP class_replaceMethod(Class cls, SEL name, IMP imp, const char *types);  /* libobjc */

/* ------------------------------------------------------------ timing wrappers */

typedef id (*imp_tex_t)(id, SEL, id);
typedef id (*imp_surf_t)(id, SEL, id, void *, uint64_t);
typedef id (*imp_buflen_t)(id, SEL, uint64_t, uint64_t);
typedef id (*imp_bufbytes_t)(id, SEL, const void *, uint64_t, uint64_t);
typedef id (*imp_pso_t)(id, SEL, id, id *);
typedef id (*imp_fn_t)(id, SEL, id);
typedef id (*imp_fncv_t)(id, SEL, id, id, id *);
typedef void (*imp_repl_t)(id, SEL, struct mtl_region, uint64_t, const void *, uint64_t);
typedef void (*imp_repl6_t)(id, SEL, struct mtl_region, uint64_t, uint64_t, const void *, uint64_t, uint64_t);

static imp_tex_t o_tex;
static imp_surf_t o_surf;
static imp_buflen_t o_buflen;
static imp_bufbytes_t o_bufbytes;
static imp_pso_t o_pso;
static imp_fn_t o_fn;
static imp_fncv_t o_fncv;
static imp_repl_t o_repl;
static imp_repl6_t o_repl6;

/* CALL through ORIG (NULL: never set, the wrapper answers nil), counted in CNT and TICKS */
#define TIMED(orig, cnt, ticks, call)                                   \
	uint64_t t0 = mach_absolute_time();                             \
	if (orig) {                                                     \
		call;                                                   \
	}                                                               \
	OM_PERF_ADD(cnt, 1);                                            \
	OM_PERF_ADD(ticks, mach_absolute_time() - t0)

static id
w_tex(id s, SEL c, id d)
{
	id r = NULL;
	TIMED(o_tex, tex_new, tex_new_ticks, r = o_tex(s, c, d));
	return r;
}

static id
w_surf(id s, SEL c, id d, void *io, uint64_t p)
{
	id r = NULL;
	TIMED(o_surf, tex_surf, tex_surf_ticks, r = o_surf(s, c, d, io, p));
	return r;
}

static id
w_buflen(id s, SEL c, uint64_t n, uint64_t o)
{
	id r = NULL;
	TIMED(o_buflen, buf_new, buf_new_ticks, r = o_buflen(s, c, n, o));
	return r;
}

static id
w_bufbytes(id s, SEL c, const void *b, uint64_t n, uint64_t o)
{
	id r = NULL;
	TIMED(o_bufbytes, buf_new, buf_new_ticks, r = o_bufbytes(s, c, b, n, o));
	return r;
}

/* every newRenderPipelineStateWithDescriptor: variant calls this one (render.c) */
static id
w_pso(id s, SEL c, id d, id *e)
{
	id r = NULL;
	TIMED(o_pso, pso_new, pso_ticks, r = o_pso(s, c, d, e));
	return r;
}

static id
w_fn(id s, SEL c, id n)
{
	id r = NULL;
	TIMED(o_fn, fn_new, fn_ticks, r = o_fn(s, c, n));
	return r;
}

static id
w_fncv(id s, SEL c, id n, id cv, id *e)
{
	id r = NULL;
	TIMED(o_fncv, fn_new, fn_ticks, r = o_fncv(s, c, n, cv, e));
	return r;
}

static void
w_repl(id s, SEL c, struct mtl_region rg, uint64_t l, const void *b, uint64_t bpr)
{
	TIMED(o_repl, upload_calls, upload_ticks, o_repl(s, c, rg, l, b, bpr));
}

static void
w_repl6(id s, SEL c, struct mtl_region rg, uint64_t l, uint64_t sl, const void *b, uint64_t bpr, uint64_t bpi)
{
	TIMED(o_repl6, upload_calls, upload_ticks, o_repl6(s, c, rg, l, sl, b, bpr, bpi));
}

/* the wrapper goes in, *ORIG gets our implementation; 0 if the class had none (nothing replaced) */
static int
hook(Class c, const char *sel, void *w, const char *types, void **orig)
{
	if (c == NULL) {
		return 0;
	}
	SEL s = sel_registerName(sel);
	IMP old = class_replaceMethod(c, s, (IMP)w, types);
	*orig = (void *)old;
	if (old == NULL) {      /* cannot happen (om_add put ours there first): the wrapper answers nil */
		om_log("omperf: the class had no implementation of ", sel);
		return 0;
	}
	return 1;
}

/* after every class got its methods (objects.c om_objects_init's end) */
int
om_perf_hooks(Class dev)
{
	Class tex = g_cls[K_TEX], lib = objc_getClass("OceanMTLLibrary");
	int n = 0;
	n += hook(dev, "newTextureWithDescriptor:", (void *)w_tex, "@24@0:8@16", (void **)&o_tex);
	n += hook(dev, "newTextureWithDescriptor:iosurface:plane:", (void *)w_surf, "@40@0:8@16^{__IOSurface=}24Q32",
	    (void **)&o_surf);
	n += hook(dev, "newBufferWithLength:options:", (void *)w_buflen, "@32@0:8Q16Q24", (void **)&o_buflen);
	n += hook(dev, "newBufferWithBytes:length:options:", (void *)w_bufbytes, "@40@0:8r^v16Q24Q32", (void **)&o_bufbytes);
	n += hook(dev, "newRenderPipelineStateWithDescriptor:error:", (void *)w_pso, "@32@0:8@16^@24", (void **)&o_pso);
	n += hook(lib, "newFunctionWithName:", (void *)w_fn, "@24@0:8@16", (void **)&o_fn);
	n += hook(lib, "newFunctionWithName:constantValues:error:", (void *)w_fncv, "@40@0:8@16@24^@32", (void **)&o_fncv);
	n += hook(tex, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:", (void *)w_repl,
	    "v88@0:8{?={?=QQQ}{?=QQQ}}16Q64r^v72Q80", (void **)&o_repl);
	n += hook(tex, "replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage:", (void *)w_repl6,
	    "v104@0:8{?={?=QQQ}{?=QQQ}}16Q64Q72r^v80Q88Q96", (void **)&o_repl6);
	return n == 9;
}

/* ------------------------------------------------------------ the frame CPU line */

static struct om_perf g_w0;     /* the counters at the window's start (cmdbuf.c's frame-line lock) */

static uint64_t
ticks_us(uint64_t t)
{
	const struct om_perf *p = om_perf_counters();
	return (uint64_t)((double)t * p->tb_numer / p->tb_denom / 1e3 + 0.5);
}

/* " LABEL a.bc" (ms from microseconds) */
static void
put_ms2(struct line *l, const char *label, uint64_t us)
{
	char b[4] = { '.', (char)('0' + us % 1000 / 100), (char)('0' + us % 100 / 10), 0 };
	put_s(l, label);
	put_u(l, us / 1000);
	put_s(l, b);
}

/* " LABEL a.b" (us from ns) */
static void
put_us1(struct line *l, const char *label, uint64_t ns)
{
	uint64_t x10 = (ns + 50) / 100;
	char b[3] = { '.', (char)('0' + x10 % 10), 0 };
	put_s(l, label);
	put_u(l, x10 / 10);
	put_s(l, b);
}

static uint64_t
ticks_ns(uint64_t t)
{
	const struct om_perf *p = om_perf_counters();
	return (uint64_t)((double)t * p->tb_numer / p->tb_denom + 0.5);
}

/* " xN.N" per frame */
static void
put_per(struct line *l, const char *label, uint64_t v, uint64_t n)
{
	uint64_t x10 = (v * 10 + n / 2) / n;
	char b[3] = { '.', (char)('0' + x10 % 10), 0 };
	put_s(l, label);
	put_u(l, x10 / 10);
	put_s(l, b);
}

/*
 * The window of N frames (each encode ENC_US on average) ended: its line,
 * then the next window starts (N 0: only that). Per frame, ms and xcalls:
 *   frame CPU (ms per frame): encode E = driver D + rest R; driver: encoders
 *   .. xN, setters .. xN (bytes xN KB K same xN), draws .. xN (emitter ..),
 *   om_note .. xN
 *   frame CPU (ms per frame), driver: textures .. xN, IOSurface textures ..
 *   xN, buffers .. xN (arenas xN), pipelines .. xN, functions .. xN, uploads
 *   .. xN, pre-commit ..; of them: imports .. xN, import frees .. xN,
 *   scheduler lock .. xN, log .. xN; commit ..
 *   frame CPU (us per draw): draw .. = pre .. + lock .. + state .. + bindings .. + tables .. +
 *   prep .. + emitter .. (WC copy .., KB ..) + post .. + untimed ..; timer N ns; ...; commit .. =
 *   submit .. (pre-GPU sync .., ioctl ..; ranges xN) + rest .. (version 4, docs/60fps-plan.md
 *   section 15; only when the window had draws)
 */
void
om_perf_window(uint64_t n, uint64_t enc_ticks)
{
	struct om_perf now = *om_perf_counters();
	if (n) {
		const struct om_perf *a = &g_w0, *b = &now;
#define D(f) (b->f - a->f)
#define US(f) (ticks_us(D(f)) / n)
		uint64_t enc = ticks_us(enc_ticks);
		uint64_t drv = US(renc_new_ticks) + US(set_ticks) + US(draw_ticks) + US(note_ticks) + US(tex_new_ticks) +
		    US(tex_surf_ticks) + US(buf_new_ticks) + US(pso_ticks) + US(fn_ticks) + US(upload_ticks) +
		    US(precommit_ticks);
		struct line l;
		line_begin(&l);
		put_ms2(&l, "frame CPU (ms per frame): encode ", enc);
		put_ms2(&l, " = driver ", drv);
		put_ms2(&l, " + rest ", enc > drv ? enc - drv : 0);
		put_ms2(&l, "; driver: encoders ", US(renc_new_ticks));
		put_per(&l, " x", D(renc_new), n);
		put_ms2(&l, ", setters ", US(set_ticks));
		put_per(&l, " x", D(set_calls), n);
		put_per(&l, " (bytes x", D(bytes_calls), n);
		put_per(&l, " KB ", D(bytes_bytes) / 1024, n);
		put_per(&l, " same x", D(bytes_same), n);
		put_ms2(&l, "), draws ", US(draw_ticks));
		put_per(&l, " x", D(draws), n);
		put_ms2(&l, " (emitter ", US(emit_ticks));
		put_ms2(&l, ", bindings ", US(draw_bind_ticks));
		put_ms2(&l, ", tables ", US(draw_table_ticks));
		put_ms2(&l, "), om_note ", US(note_ticks));
		put_per(&l, " x", D(note_calls), n);
		line_emit(&l);
		line_begin(&l);
		put_ms2(&l, "frame CPU (ms per frame), driver: textures ", US(tex_new_ticks));
		put_per(&l, " x", D(tex_new), n);
		put_ms2(&l, ", IOSurface textures ", US(tex_surf_ticks));
		put_per(&l, " x", D(tex_surf), n);
		put_ms2(&l, ", buffers ", US(buf_new_ticks));
		put_per(&l, " x", D(buf_new), n);
		put_per(&l, " (arenas x", D(arena_new), n);
		put_ms2(&l, "), pipelines ", US(pso_ticks));
		put_per(&l, " x", D(pso_new), n);
		put_ms2(&l, ", functions ", US(fn_ticks));
		put_per(&l, " x", D(fn_new), n);
		put_ms2(&l, ", uploads ", US(upload_ticks));
		put_per(&l, " x", D(upload_calls), n);
		put_ms2(&l, ", pre-commit ", US(precommit_ticks));
		put_ms2(&l, "; of them: imports ", US(import_ticks));
		put_per(&l, " x", D(imports), n);
		put_ms2(&l, ", import frees ", US(import_free_ticks));
		put_per(&l, " x", D(import_frees), n);
		put_ms2(&l, ", scheduler lock ", US(sched_wait_ticks));
		put_per(&l, " x", D(sched_waits), n);
		put_ms2(&l, ", log ", US(log_ticks));
		put_per(&l, " x", D(log_lines), n);
		put_ms2(&l, "; commit ", US(commit_ticks));
		line_emit(&l);
		/* version 4 (docs/60fps-plan.md section 15): a draw's time phase by phase (us per draw),
		 * the rest of the draw path, and -commit's split */
		uint64_t nd = D(draws);
		if (nd) {
#define NSD(f) (ticks_ns(D(f)) / nd)
			uint64_t ph = NSD(draw_pre_ticks) + NSD(draw_lock_ticks) + NSD(draw_state_ticks) + NSD(draw_bind_ticks) +
			    NSD(draw_table_ticks) + NSD(draw_prep_ticks) + NSD(emit_ticks) + NSD(draw_post_ticks);
			uint64_t all = NSD(draw_ticks);
			/* what one mach_absolute_time costs here (a commpage read, or a trap when the kernel
			 * gives user space no timebase): every timer in these lines pays it */
			uint64_t ta = mach_absolute_time();
			for (int i = 0; i < 64; i++) {
				(void)mach_absolute_time();
			}
			uint64_t timer_ns = ticks_ns(mach_absolute_time() - ta) / 65u;
			line_begin(&l);
			put_us1(&l, "frame CPU (us per draw): draw ", all);
			put_us1(&l, " = pre ", NSD(draw_pre_ticks));
			put_us1(&l, " + lock ", NSD(draw_lock_ticks));
			put_us1(&l, " + state ", NSD(draw_state_ticks));
			put_us1(&l, " + bindings ", NSD(draw_bind_ticks));
			put_us1(&l, " + tables ", NSD(draw_table_ticks));
			put_us1(&l, " + prep ", NSD(draw_prep_ticks));
			put_us1(&l, " + emitter ", NSD(emit_ticks));
			put_us1(&l, " (WC copy ", NSD(emit_copy_ticks));
			put_per(&l, ", KB ", D(emit_copy_bytes) / 1024, nd);
			put_us1(&l, ") + post ", NSD(draw_post_ticks));
			put_us1(&l, " + untimed ", all > ph ? all - ph : 0);
			put_s(&l, "; timer ");
			put_u(&l, timer_ns);
			put_us1(&l, " ns; around the body ", D(draw_call_ticks) > D(draw_ticks) ?
			    ticks_ns(D(draw_call_ticks) - D(draw_ticks)) / nd : 0);
			put_per(&l, "; keeps x", D(keep_calls), nd);
			put_per(&l, " (new x", D(keep_new), nd);
			put_s(&l, ")");
			line_emit(&l);
			line_begin(&l);
			put_per(&l, "frame CPU (per frame): prebakes x", D(prebakes), n);
			put_us1(&l, " (", D(prebakes) ? ticks_ns(D(prebake_ticks)) / D(prebakes) : 0);
			put_per(&l, " us each), arena switches x", D(arena_switches), n);
			put_us1(&l, " (", D(arena_switches) ? ticks_ns(D(arena_switch_ticks)) / D(arena_switches) : 0);
			put_per(&l, " us each; copies x", D(arena_sh_new), n);
			put_per(&l, "), viewport kept x", D(vp_skips), n);
			put_per(&l, ", om_note fast x", D(note_fast), n);
			put_per(&l, " (by caller x", D(note_fast_caller), n);
			put_per(&l, ") of x", D(note_calls), n);
			/* section 15.6: render passes begun (in the draws' "pre"), the draw dump's lines */
			put_per(&l, "; passes x", D(pass_begins), n);
			put_us1(&l, " (", D(pass_begins) ? ticks_ns(D(pass_begin_ticks)) / D(pass_begins) : 0);
			put_us1(&l, " us each: clear ", D(pass_begins) ? ticks_ns(D(pass_clear_ticks)) / D(pass_begins) : 0);
			put_us1(&l, ", target ", D(pass_begins) ? ticks_ns(D(pass_target_ticks)) / D(pass_begins) : 0);
			put_per(&l, "), dump lines x", D(dump_lines), n);
			put_us1(&l, " (", D(dump_lines) ? ticks_ns(D(dump_ticks)) / D(dump_lines) : 0);
			put_s(&l, " us each)");
			put_ms2(&l, "; commit ", US(commit_ticks));
			put_ms2(&l, " = submit ", US(commit_submit_ticks));
			put_ms2(&l, " (pre-GPU sync ", US(commit_flush_ticks));
			put_ms2(&l, ", ioctl ", US(commit_ioctl_ticks));
			put_per(&l, "; ranges x", D(commit_submits), n);
			put_ms2(&l, ") + rest ", US(commit_ticks) > US(commit_submit_ticks) ?
			    US(commit_ticks) - US(commit_submit_ticks) : 0);
			line_emit(&l);
#undef NSD
		}
#undef US
#undef D
	}
	g_w0 = now;
}
