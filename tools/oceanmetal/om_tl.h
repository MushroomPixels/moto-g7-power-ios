/*
 * Tiled copies of large static textures (tiled.c, docs/60fps-plan.md section 9): the
 * bookkeeping only, no ObjC, no locks, no ioctls (the caller holds tiled.c's lock), so
 * that tl-host.c can drive it through every ordering of writes, commits and draws.
 *
 * Every texture CoreAnimation samples is linear (TILE5_LINEAR): a 2x2 footprint of a
 * minified 1271x1823 BGRA8 wallpaper image (5 KB a row) spans two 4 KB SMMU pages and two
 * DRAM rows per texel row, and a 32x32 pixel tile of the screen touches some 40 texel rows.
 * A texture that the GPU samples again and again without anyone writing it gets a second,
 * private copy in the A5xx's TILE5_3 layout, made by the 2D engine (linear -> tiled bit
 * copy) inside a command buffer's stream, and the draws sample that copy instead
 * (TEX_CONST_0 TILE_MODE 3). The linear texture stays what every CPU access and every
 * other path (compute, blits, getBytes:) uses; the copy is only ever read by fragment
 * texture fetches.
 *
 * Layout facts from Mesa's freedreno (MIT): fd5_layout.c fdl5_layout_image (a tiled
 * level's pitch aligned to 64 texels for 4-byte texels, 128 texels below that; its rows
 * to 16, 32 for 1-byte texels; PITCHALIGN = that alignment's log2 - 6),
 * fd5_resource.c / fd5_blitter.c fd5_tile_mode (TILE5_3 for textures, the 2D engine
 * converting linear to tiled: RB_2D_DST_INFO / GRAS_2D_DST_INFO TILE_MODE, swap WZYX),
 * fd5_texture.c (TEX_CONST_0 TILE_MODE, TEX_CONST_2 PITCHALIGN and PITCH of the tiled
 * slice). Mesa only enables this with FD_MESA_DEBUG=ttile, so it never ran on this GPU:
 * hence opt-in (OCEANMETAL_TILED=1) until mtl-probe's TILED case passes on the phone.
 *
 * When is the copy right? The texture's content is a function of the writes made to it;
 * WGEN counts them (a write is: listed as written by a command buffer at encode time, and
 * again when that command buffer commits; the driver's CPU writing it, replaceRegion: or
 * a CPU blit step, recorded and again when it runs). WPEND counts the writers that have
 * not happened yet in submission order (command buffers listed as writing it and not
 * committed, CPU steps not run). A copy built while WPEND is 0 holds the content of
 * WGEN = BGEN at the point of the stream where its 2D blit sits; it is used only while
 * WGEN == BGEN and WPEND == 0, i.e. no write was encoded, committed or done since, and
 * no writer is pending whose GPU work would come before the draw. Command buffers run in
 * commit order (one queue, one ring), so a draw encoded after the build's commit samples
 * what the linear texture holds at that point of the GPU's order. A build that is
 * encoded but not committed is used only by the same command buffer's later draws (they
 * follow the blit in its stream). One more ordering: a draw encoded on the copy in an open
 * command buffer, and a writer encoded after it that commits first (its GPU work then runs
 * before the draw): that writer's commit appends a refresh of the copy (om_tl_refreshed).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_TL_H
#define OM_TL_H
#include <stdint.h>

enum { OM_TL_NONE, OM_TL_QUEUED, OM_TL_BUILDING, OM_TL_VALID, OM_TL_FAILED };

#define OM_TL_TILE5_3 3u

struct om_tl {
	uint32_t wgen;          /* writes seen */
	uint32_t wpend;         /* writers not yet in submission order */
	uint32_t bgen;          /* the WGEN the copy holds (QUEUED / BUILDING / VALID) */
	uint8_t state;          /* OM_TL_* */
	uint8_t elig;           /* tiled.c: 0 not decided, 1 eligible, 2 never */
	uint64_t bcb;            /* BUILDING: the command buffer whose stream holds the copy's blit */
	uint32_t cgen, cn;      /* candidacy: WGEN of the run of sampling command buffers, their count */
	uint64_t ccb;            /* the last of them */
};

/* a write is encoded / recorded: it happens later, in submission order */
static inline void om_tl_write_begin(struct om_tl *t) { t->wgen++; t->wpend++; }
/* that writer committed (its GPU work is ordered before everything encoded after this), ran
 * (a CPU step), or went away without running */
static inline void
om_tl_write_end(struct om_tl *t)
{
	t->wgen++;
	if (t->wpend) {
		t->wpend--;
	}
}
/* an immediate CPU write (replaceRegion:) or anything else that changes the content */
static inline void om_tl_write(struct om_tl *t) { t->wgen++; }

/* the copy holds the current content for a draw of command buffer CB */
static inline int
om_tl_current(const struct om_tl *t, uint64_t cb)
{
	return t->wpend == 0 && t->bgen == t->wgen &&
	       (t->state == OM_TL_VALID || (t->state == OM_TL_BUILDING && t->bcb == cb));
}

/*
 * A draw of command buffer CB samples the texture: 1 = sample the tiled copy. Otherwise,
 * after NEED distinct command buffers in a row sampled it without a write in between
 * (CoreAnimation's per-frame offscreen targets never get there), *QUEUE = 1: the caller
 * puts it on the build queue (state QUEUED, BGEN the content to copy).
 */
static inline int
om_tl_draw(struct om_tl *t, uint64_t cb, uint32_t need, int *queue)
{
	*queue = 0;
	if (om_tl_current(t, cb)) {
		return 1;
	}
	if (t->state == OM_TL_FAILED || t->state == OM_TL_QUEUED || t->state == OM_TL_BUILDING) {
		return 0;
	}
	if (t->cgen != t->wgen || t->ccb == 0) {
		t->cgen = t->wgen;
		t->cn = 0;
		t->ccb = 0;
	}
	if (t->ccb != cb) {
		t->ccb = cb;
		t->cn++;
	}
	if (t->cn >= need && t->wpend == 0) {
		t->state = OM_TL_QUEUED;
		t->bgen = t->wgen;
		*queue = 1;
	}
	return 0;
}

/* the queue reaches it at the start of a render pass of CB: 1 = emit the copy now (state
 * BUILDING); 0 = it changed since it was queued (back to NONE: candidacy starts again) */
static inline int
om_tl_build(struct om_tl *t, uint64_t cb)
{
	if (t->state != OM_TL_QUEUED) {
		return 0;
	}
	if (t->wpend || t->wgen != t->bgen) {
		t->state = OM_TL_NONE;
		t->ccb = 0;
		return 0;
	}
	t->state = OM_TL_BUILDING;
	t->bcb = cb;
	return 1;
}

/* the blit could not be emitted (stream full, no GPU), or the copy's memory is gone */
static inline void om_tl_drop(struct om_tl *t) { if (t->state != OM_TL_FAILED) { t->state = OM_TL_NONE; t->ccb = 0; } }

/* CB, whose stream holds the build, committed (OK 1) or went away uncommitted (OK 0) */
static inline void
om_tl_build_done(struct om_tl *t, uint64_t cb, int ok)
{
	if (t->state != OM_TL_BUILDING || t->bcb != cb) {
		return;
	}
	t->bcb = 0;
	t->state = ok && t->bgen == t->wgen ? OM_TL_VALID : OM_TL_NONE;
	t->ccb = 0;
}

/*
 * A writer committed while command buffers still open had draws sample the copy (TL_OPEN):
 * their GPU work comes after this writer's, so it would find the copy older than the texture.
 * The caller appends a refresh of the copy to the writer's stream (after its writes) and calls
 * this: the copy holds the content as of now. (A CPU write in that situation cannot be fixed
 * this way: tiled.c counts and logs it, Metal leaves it to the app.)
 */
static inline void
om_tl_refreshed(struct om_tl *t)
{
	if (t->state == OM_TL_FAILED) {
		return;
	}
	t->bgen = t->wgen;
	t->state = OM_TL_VALID;
	t->bcb = 0;
	t->ccb = 0;
}

/* ------------------------------------------------------------ the copy's layout (fdl5_layout_image) */

/* a TILE5_3 copy of a W x H level of CPP-byte texels: bytes per row, rows, PITCHALIGN field
 * (TEX_CONST_2: log2 of the pitch alignment in bytes, minus 6); 0 if CPP is not 1, 2 or 4.
 * Rows are padded to 32 for every CPP (Mesa: 16 for CPP > 1): a few rows more, nothing the
 * engine or the sampler could address past the end. */
static inline int
om_tl_layout(uint32_t w, uint32_t h, uint32_t cpp, uint32_t *pitch, uint32_t *rows, uint32_t *palign)
{
	uint32_t shift = cpp == 1 ? 0 : cpp == 2 ? 1 : cpp == 4 ? 2 : 99;
	if (shift == 99 || w == 0 || h == 0) {
		return 0;
	}
	uint32_t lg = shift + (cpp < 4 ? 7u : 6u);      /* log2 of the pitch alignment in bytes */
	uint32_t a = 1u << lg;
	*pitch = (w * cpp + a - 1u) & ~(a - 1u);
	*rows = (h + 31u) & ~31u;
	*palign = lg - 6u;
	return 1;
}

#endif
