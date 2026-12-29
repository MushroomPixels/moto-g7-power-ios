/*
 * A506 (Adreno 5xx) PM4 stream for one sysmem (bypass) draw into a linear
 * 32-bit color target: the C version of tools/oceangpu/gen-tri.py build(),
 * which follows Mesa's freedreno a5xx driver (MIT; fd5_emit_restore,
 * fd5_emit_sysmem_prep, fd5_emit_state / fd5_program_emit, fd5_emit_sysmem_fini)
 * and checks every register against Mesa's a5xx.xml (MIT). The sequence and
 * values are the same as the M5 stream that drew the triangle on the phone
 * (boot 77); tools/oceanmetal/pm4-check.py compares this emitter's output,
 * word for word, with gen-tri.py's streams for both of its targets.
 *
 * One draw = the whole sequence (restore, sysmem prep, state, program,
 * CP_DRAW_INDX_OFFSET of 3 auto-indexed vertices, flushes). Two parameters
 * differ from gen-tri.py:
 *   - the target (address, size, pitch, color swap) and shader addresses;
 *   - viewport: OM_VP_NORMAL is gen-tri's (NDC [-1,1] onto the target);
 *     OM_VP_COVER scales the M5 triangle (-1,-1) (0,1) (1,-1) so that it
 *     covers the whole target (XOFFSET W/2, XSCALE 2W, YOFFSET 0, YSCALE -H:
 *     at the top row the triangle spans x in [-W/2, 3W/2]); the window and
 *     viewport scissors cut it to the target. With a constant-color fragment
 *     shader this is the render-pass clear (loadAction Clear).
 *
 * Freestanding, header only, no library calls: used by OceanMetal.bundle and
 * by the host program pm4-host.c that pm4-check.py runs.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_PM4_H
#define OM_PM4_H

struct om_pm4 {
	uint32_t *dw;
	uint32_t n, cap;
	int overflow;
};

enum { OM_VP_NORMAL = 0, OM_VP_COVER = 1 };

struct om_draw {
	uint64_t rt;            /* color target, linear */
	uint32_t w, h;
	uint32_t pitch;         /* bytes, multiple of 64 */
	uint32_t swap;          /* RB_MRT BUF_INFO COLOR_SWAP: 0 WZYX (RGBA8), 1 WXYZ (BGRA8) */
	/* the target's a5xx_color_fmt (0: RB5_R8G8B8A8_UNORM, the M5 stream), bytes per pixel
	 * (0: 4) and COLOR_SRGB; tools/metalsh's oa5_color_format() gives all three */
	uint32_t color_fmt, cpp, srgb;
	uint64_t vs, fs;        /* one 16-instruction unit each */
	uint64_t scratch;       /* 16 bytes for the CCU flush timestamps */
	int viewport;           /* OM_VP_* */
	/* RB_MRT_BUF_INFO COLOR_TILE_MODE: 0 linear (the M5 stream), 3 TILE5_3 (a tiled render target in
	 * sysmem, as Mesa's fd5_gmem.c emit_mrt; RT and PITCH are then the tiled image's) */
	uint32_t tile;
};

static inline uint32_t
om_parity(uint32_t v)
{
	return (0x9669u >> (0xfu & (v ^ v >> 4 ^ v >> 8 ^ v >> 12 ^ v >> 16 ^ v >> 20 ^ v >> 24 ^ v >> 28))) & 1u;
}

static inline void
om_put(struct om_pm4 *s, uint32_t v)
{
	if (s->n < s->cap) {
		s->dw[s->n++] = v;
	} else {
		s->overflow = 1;
	}
}

static inline void
om_r_va(struct om_pm4 *s, uint32_t reg, uint32_t cnt, __builtin_va_list ap)
{
	om_put(s, 0x40000000u | cnt | om_parity(cnt) << 7 | (reg & 0x3ffffu) << 8 | om_parity(reg) << 27);
	for (uint32_t i = 0; i < cnt; i++) {
		om_put(s, __builtin_va_arg(ap, uint32_t));
	}
}

static inline void
om_r(struct om_pm4 *s, uint32_t reg, uint32_t cnt, ...)
{
	__builtin_va_list ap;
	__builtin_va_start(ap, cnt);
	om_r_va(s, reg, cnt, ap);
	__builtin_va_end(ap);
}

static inline void
om_p7(struct om_pm4 *s, uint32_t op, uint32_t cnt, ...)
{
	__builtin_va_list ap;
	__builtin_va_start(ap, cnt);
	om_put(s, 0x70000000u | cnt | om_parity(cnt) << 15 | (op & 0x7fu) << 16 | om_parity(op) << 23);
	for (uint32_t i = 0; i < cnt; i++) {
		om_put(s, __builtin_va_arg(ap, uint32_t));
	}
	__builtin_va_end(ap);
}

#define OM_NARGS_(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16, n, ...) n
#define OM_NARGS(...) OM_NARGS_(__VA_ARGS__, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0)
/* register write: R(s, offset, values...) */
#define R(s, reg, ...) om_r((s), (reg), OM_NARGS(__VA_ARGS__), __VA_ARGS__)
/* type-7 packet with payload: P7(s, opcode, payload...); P70(s, opcode) without */
#define P7(s, op, ...) om_p7((s), (op), OM_NARGS(__VA_ARGS__), __VA_ARGS__)
#define P70(s, op) om_p7((s), (op), 0)

#define OM_LO(a) ((uint32_t)(a))
#define OM_HI(a) ((uint32_t)((uint64_t)(a) >> 32))

enum {
	OM_CP_NOP = 0x10, OM_CP_SKIP_IB2_ENABLE_GLOBAL = 0x1d, OM_CP_WAIT_FOR_IDLE = 0x26,
	OM_CP_LOAD_STATE4 = 0x30, OM_CP_DRAW_INDX_OFFSET = 0x38, OM_CP_SET_DRAW_STATE = 0x43,
	OM_CP_EVENT_WRITE = 0x46, OM_CP_SET_VISIBILITY_OVERRIDE = 0x64, OM_CP_SET_RENDER_MODE = 0x6c,
	OM_LRZ_FLUSH_INVALIDATE = 0x26, OM_PC_CCU_INVALIDATE_COLOR = 0x19,
	OM_PC_CCU_FLUSH_COLOR_TS = 0x1d, OM_PC_CCU_FLUSH_DEPTH_TS = 0x1c,
};

static inline uint32_t
om_f32(float f)
{
	union {
		float f;
		uint32_t u;
	} c;
	c.f = f;
	return c.u;
}

#define OM_WFI(s) P70(s, OM_CP_WAIT_FOR_IDLE)
#define OM_MARK(s, v) R(s, 0xb7e, (v))         /* CP_SCRATCH[6].REG */

static inline void
om_lrz_flush(struct om_pm4 *s)
{
	R(s, 0xe100, 1);                        /* GRAS_LRZ_CNTL */
	P7(s, OM_CP_EVENT_WRITE, OM_LRZ_FLUSH_INVALIDATE);
	R(s, 0xe100, 0);
}

/* Returns 0, or -1 if the parameters are out of range (the stream is then
 * not touched). */
static inline int
om_emit_draw(struct om_pm4 *s, const struct om_draw *d)
{
	uint32_t W = d->w, H = d->h, PITCH = d->pitch;
	uint32_t FMT = d->color_fmt ? d->color_fmt : 0x30, CPP = d->cpp ? d->cpp : 4, SRGB = d->srgb ? 1 : 0;
	if (W == 0 || H == 0 || W > 4096 || H > 4096 || PITCH % 64 || CPP > 16 || PITCH < W * CPP || d->swap > 3 ||
	    FMT > 0xff) {
		return -1;
	}
	uint32_t BR = (W - 1) | (H - 1) << 16;
	uint64_t rt = d->rt, vs = d->vs, fs = d->fs, scr = d->scratch;

	OM_MARK(s, 1);
	/* --- A. fd5_emit_restore */
	P7(s, OM_CP_SET_RENDER_MODE, 1, 0, 0, 0, 0);    /* BYPASS */
	R(s, 0xe91, 0, 0, 0, 0, 0x12);                  /* UCHE_CACHE_INVALIDATE_MIN.. + INVALIDATE */
	OM_WFI(s);
	R(s, 0xe78a, 0x000fffff);                       /* HLSQ_UPDATE_CNTL */
	R(s, 0xe38c, 0xffffffff);                       /* PC_RESTART_INDEX */
	R(s, 0xe388, 0x12);                             /* PC_RASTER_CNTL */
	R(s, 0xe091, 0xffc00010, 0x8);                  /* GRAS_SU_POINT_MINMAX, _SIZE */
	R(s, 0xe099, 0);                                /* GRAS_SU_CONSERVATIVE_RAS_CNTL */
	R(s, 0xe0a4, 0);                                /* GRAS_SC_SCREEN_SCISSOR_CNTL */
	R(s, 0xe58a, 0);                                /* SP_VS_CONFIG_MAX_CONST */
	R(s, 0xe58b, 0);                                /* SP_FS_CONFIG_MAX_CONST */
	R(s, 0xe292, 0, 0);                             /* UNKNOWN_E292 */
	R(s, 0xcc6, 0x42);                              /* RB_MODE_CNTL */
	R(s, 0xcc4, 0x00100200);                        /* RB_DBG_ECO_CNTL */
	R(s, 0xe42, 0);                                 /* VFD_MODE_CNTL */
	R(s, 0xd02, 0x1f);                              /* PC_MODE_CNTL */
	R(s, 0xec2, 0x1c);                              /* SP_MODE_CNTL */
	R(s, 0xec0, 0x800);                             /* SP_DBG_ECO_CNTL */
	R(s, 0xf02, 0x4c4);                             /* TPL1_MODE_CNTL */
	R(s, 0xe00, 0x80, 0);                           /* HLSQ_TIMEOUT_THRESHOLD_0/1 */
	R(s, 0xe60, 0x00800400);                        /* VPC_DBG_ECO_CNTL */
	R(s, 0xe06, 1);                                 /* HLSQ_MODE_CNTL */
	R(s, 0xe62, 0);                                 /* VPC_MODE_CNTL */
	P7(s, OM_CP_SET_DRAW_STATE, 0x00040000, 0, 0);  /* disable all groups */
	R(s, 0xe099, 0);                                /* GRAS_SU_CONSERVATIVE_RAS_CNTL */
	R(s, 0xe0a1, 0);                                /* GRAS_SC_BIN_CNTL */
	R(s, 0xe2a0, 0xff);                             /* VPC_FS_PRIMITIVEID_CNTL */
	R(s, 0xe2a2, 1);                                /* VPC_SO_OVERRIDE */
	R(s, 0xe2a7, 0, 0, 0);                          /* VPC_SO[0].BUFFER_BASE.. */
	R(s, 0xe2ac, 0, 0);                             /* VPC_SO[0].FLUSH_BASE */
	R(s, 0xe38e, 0);                                /* PC_GS_PARAM */
	R(s, 0xe38f, 0);                                /* PC_HS_PARAM */
	R(s, 0xe764, 0);                                /* TPL1_TP_FS_ROTATION_CNTL */
	R(s, 0xe004, 0);                                /* GRAS_CL_ARRAY_SIZE */
	R(s, 0xe093, 0);                                /* GRAS_SU_LAYERED */
	R(s, 0xe2a1, 0);                                /* VPC_SO_BUF_CNTL */
	R(s, 0xe2ab, 0);                                /* VPC_SO[0].BUFFER_OFFSET */
	R(s, 0xe38d, 0);                                /* PC_GS_LAYERED */
	R(s, 0xe5ab, 0);                                /* UNKNOWN_E5AB */
	R(s, 0xe5c2, 0);                                /* UNKNOWN_E5C2 */
	for (uint32_t i = 1; i <= 3; i++) {
		R(s, 0xe2a7 + 7 * i, 0, 0, 0);          /* VPC_SO[i].BUFFER_BASE.. */
	}
	R(s, 0xe5db, 0);                                /* UNKNOWN_E5DB */
	R(s, 0xe600, 0);                                /* SP_HS_CTRL_REG0 */
	R(s, 0xe640, 0);                                /* SP_GS_CTRL_REG0 */
	R(s, 0xe700, 0, 0, 0, 0);                       /* TPL1_VS_TEX_COUNT.. */
	R(s, 0xe750, 0, 0);                             /* TPL1_FS_TEX_COUNT.. */
	for (uint32_t off = 0xe7c0; off <= 0xe7d9; off += 5) {
		R(s, off, 0, 0, 0);                     /* UNKNOWN_E7C0 .. E7D9 */
	}
	R(s, 0xe21c, 0);                                /* RB_CLEAR_CNTL */
	OM_MARK(s, 2);

	/* --- B. fd5_emit_sysmem_prep */
	om_lrz_flush(s);
	P7(s, OM_CP_SKIP_IB2_ENABLE_GLOBAL, 0);
	P7(s, OM_CP_EVENT_WRITE, OM_PC_CCU_INVALIDATE_COLOR);
	R(s, 0xe3b0, 0);                                /* PC_POWER_CNTL */
	R(s, 0xe4f0, 0);                                /* VFD_POWER_CNTL */
	OM_WFI(s);
	R(s, 0xcc7, 0x04000000);                        /* RB_CCU_CNTL */
	R(s, 0xe140, 0x00020000);                       /* RB_CNTL: BYPASS */
	R(s, 0xe0ea, 0, BR);                            /* GRAS_SC_WINDOW_SCISSOR_TL/BR */
	R(s, 0xe211, 0, BR);                            /* RB_RESOLVE_CNTL_1/2 */
	R(s, 0xe1d0, 0);                                /* RB_WINDOW_OFFSET */
	R(s, 0xe2a2, 0);                                /* VPC_SO_OVERRIDE */
	P7(s, OM_CP_SET_VISIBILITY_OVERRIDE, 1);
	R(s, 0xe1b2, 0, 0, 0, 0, 0);                    /* RB_DEPTH_BUFFER_INFO.. */
	R(s, 0xe098, 0);                                /* GRAS_SU_DEPTH_BUFFER_INFO */
	R(s, 0xe240, 0, 0, 0);                          /* RB_DEPTH_FLAG_BUFFER_BASE.. */
	R(s, 0xe1c1, 0);                                /* RB_STENCIL_INFO */
	for (uint32_t i = 0; i < 8; i++) {
		if (i == 0) {   /* linear (RGBA8 by default); pitches in 64-byte units */
			R(s, 0xe152, FMT | (d->tile & 3u) << 8 | d->swap << 13 | SRGB << 15, PITCH >> 6, (PITCH * H) >> 6, OM_LO(rt),
			    OM_HI(rt));
			R(s, 0xe5d3, FMT | SRGB << 10);         /* SP_FS_MRT[0].REG */
		} else {
			R(s, 0xe152 + 7 * i, 0, 0, 0, 0, 0);    /* RB_MRT[i].BUF_INFO.. */
			R(s, 0xe5d3 + i, 0);                    /* SP_FS_MRT[i].REG */
		}
		R(s, 0xe243 + 4 * i, 0, 0, 0, 0);               /* RB_MRT_FLAG_BUFFER[i].ADDR.. */
	}
	R(s, 0xe704, 0, 0x4);                           /* TPL1_TP_RAS_MSAA_CNTL */
	R(s, 0xe142, 0, 0x4);                           /* RB_RAS_MSAA_CNTL */
	R(s, 0xe0a2, 0, 0x4);                           /* GRAS_SC_RAS_MSAA_CNTL */
	OM_MARK(s, 3);

	/* --- C. fd5_emit_state */
	R(s, 0xe147, 0xf);                              /* RB_RENDER_COMPONENTS */
	R(s, 0xe1a8, 0);                                /* RB_ALPHA_CONTROL */
	R(s, 0xe1c0, 0);                                /* RB_STENCIL_CONTROL */
	R(s, 0xe1c6, 0, 0);                             /* RB_STENCILREFMASK.. */
	R(s, 0xe1b1, 0);                                /* RB_DEPTH_CNTL */
	R(s, 0xe1b0, 0);                                /* RB_DEPTH_PLANE_CNTL */
	R(s, 0xe094, 0);                                /* GRAS_SU_DEPTH_PLANE_CNTL */
	R(s, 0xe0aa, 0, BR);                            /* GRAS_SC_SCREEN_SCISSOR_TL_0/BR_0 */
	OM_WFI(s);
	float fw = (float)W, fh = (float)H;
	if (d->viewport == OM_VP_COVER) {
		R(s, 0xe010, om_f32(fw * 0.5f), om_f32(fw * 2.0f), om_f32(0.0f), om_f32(-fh), om_f32(0.5f), om_f32(0.5f));
	} else {
		R(s, 0xe010, om_f32(fw * 0.5f), om_f32(fw * 0.5f), om_f32(fh * 0.5f), om_f32(-fh * 0.5f), om_f32(0.5f),
		    om_f32(0.5f));                      /* GRAS_CL_VPORT_XOFFSET_0.. */
	}
	R(s, 0xe0ca, 0, BR);                            /* GRAS_SC_VIEWPORT_SCISSOR_TL_0/BR_0 */

	/* program (fd5_program_emit): VS and FS one 16-instruction unit each */
	R(s, 0xe78b, 0x1, 0x3f01, 0x3f00, 0x3f00, 0x3f00);     /* HLSQ_VS_CONFIG.. VS FS HS DS GS */
	R(s, 0xe790, 0);                                        /* HLSQ_CS_CONFIG */
	R(s, 0xe791, 0x2, 0x2, 0, 0, 0);                        /* HLSQ_VS_CNTL.. */
	R(s, 0xe584, 0x1, 0x3f01, 0x3f00, 0x3f00, 0x3f00);     /* SP_VS_CONFIG.. */
	R(s, 0xe589, 0);                                        /* SP_CS_CONFIG */
	R(s, 0xe7c3, 0, 1);                                     /* HLSQ_VS_CONSTLEN */
	R(s, 0xe7d7, 0, 1);                                     /* HLSQ_FS_CONSTLEN */
	R(s, 0xe7c8, 0, 0);                                     /* HLSQ_HS_CONSTLEN */
	R(s, 0xe7cd, 0, 0);                                     /* HLSQ_DS_CONSTLEN */
	R(s, 0xe7d2, 0, 0);                                     /* HLSQ_GS_CONSTLEN */
	R(s, 0xe7dc, 0, 0);                                     /* HLSQ_CS_CONSTLEN */
	R(s, 0xe590, 0x00000806);                               /* SP_VS_CTRL_REG0 */
	R(s, 0xe294, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff);  /* VPC_VAR[0].DISABLE.. */
	R(s, 0xe593, 0x00000f00);                               /* SP_VS_OUT[0].REG: position = r0 */
	R(s, 0xe5a3, 0);                                        /* SP_VS_VPC_DST[0].REG */
	R(s, 0xe5ac, OM_LO(vs), OM_HI(vs), 0, 0, 0, 0);        /* SP_VS_OBJ_START.. */
	P7(s, OM_CP_LOAD_STATE4, 0x00620000, OM_LO(vs), OM_HI(vs));    /* SB4_VS_SHADER, indirect, 1 unit */
	R(s, 0xe385, 0);                                        /* PC_PRIM_VTX_CNTL */
	R(s, 0xe592, 1);                                        /* SP_PRIMITIVE_CNTL */
	R(s, 0xe280, 0x00010004);                               /* VPC_CNTL_0 */
	R(s, 0xe5c3, OM_LO(fs), OM_HI(fs), 0, 0, 0, 0);        /* SP_FS_OBJ_START.. */
	R(s, 0xe784, 0x880, 0x3f, 0xfcfcfcfc, 0xfcfcfcfc, 0xfcfcfcfc); /* HLSQ_CONTROL_0_REG.. */
	R(s, 0xe5c0, 0x00040406);                               /* SP_FS_CTRL_REG0 */
	R(s, 0xe78a, 0x020fffff);                               /* HLSQ_UPDATE_CNTL */
	R(s, 0xe298, 0x0000ffff);                               /* VPC_GS_SIV_CNTL */
	R(s, 0xe580, 0x10);                                     /* SP_SP_CNTL */
	R(s, 0xe005, 0);                                        /* GRAS_CNTL */
	R(s, 0xe144, 0, 0);                                     /* RB_RENDER_CONTROL0/1 */
	R(s, 0xe5cb, 0x00, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc);  /* SP_FS_OUTPUT[0..7]: color = r0 */
	R(s, 0xe29d, 0x0000ff00);                               /* VPC_PACK */
	R(s, 0xe282, 0, 0, 0, 0, 0, 0, 0, 0);                   /* VPC_VARYING_INTERP[0..7].MODE */
	R(s, 0xe28a, 0, 0, 0, 0, 0, 0, 0, 0);                   /* VPC_VARYING_PS_REPL[0..7].MODE */
	R(s, 0xe001, 0);                                        /* GRAS_VS_CL_CNTL */
	R(s, 0xe29a, 0x00ffff00);                               /* VPC_CLIP_CNTL */
	R(s, 0xe389, 0);                                        /* PC_CLIP_CNTL */
	P7(s, OM_CP_LOAD_STATE4, 0x00720000, OM_LO(fs), OM_HI(fs));    /* SB4_FS_SHADER */
	R(s, 0xe401, 0x00fcfc04, 0x0000fcfc, 0x0000fcfc, 0x000000fc, 0); /* VFD_CONTROL_1..: vertex id -> r1.x */
	OM_MARK(s, 4);

	/* rasterizer, outputs, blend, vertex fetch, render control */
	R(s, 0xe090, 0x10);                             /* GRAS_SU_CNTL */
	R(s, 0xe091, 0xffc00010, 0x8);                  /* GRAS_SU_POINT_MINMAX, _SIZE */
	R(s, 0xe095, 0, 0, 0);                          /* GRAS_SU_POLY_OFFSET_SCALE.. */
	R(s, 0xe388, 0x12);                             /* PC_RASTER_CNTL */
	R(s, 0xe384, 0x404);                            /* PC_PRIMITIVE_CNTL */
	R(s, 0xe000, 0);                                /* GRAS_CL_CNTL */
	R(s, 0xe006, 0);                                /* GRAS_CL_GUARDBAND_CLIP_ADJ */
	R(s, 0xe146, 1);                                /* RB_FS_OUTPUT_CNTL */
	R(s, 0xe5ca, 0x001f9f81);                       /* SP_FS_OUTPUT_CNTL */
	for (uint32_t i = 0; i < 8; i++) {
		R(s, 0xe150 + 7 * i, 0x7e0, 0x00010001);        /* RB_MRT[i].CONTROL, BLEND_CONTROL */
	}
	R(s, 0xe5c9, 0x100);                            /* SP_BLEND_CNTL */
	R(s, 0xe1a9, 0xffff0000);                       /* RB_BLEND_CNTL */
	R(s, 0xe750, 0, 0);                             /* TPL1_FS_TEX_COUNT.. */
	R(s, 0xe700, 0);                                /* TPL1_VS_TEX_COUNT */
	R(s, 0xe400, 0);                                /* VFD_CONTROL_0 */
	R(s, 0xe408, 0, 0);                             /* VFD_INDEX_OFFSET, VFD_INSTANCE_START_OFFSET */
	R(s, 0xe38c, 0xffffffff);                       /* PC_RESTART_INDEX */
	R(s, 0xe141, 0x8);                              /* RB_RENDER_CNTL */
	R(s, 0xe0a0, 0x8);                              /* GRAS_SC_CNTL */
	OM_MARK(s, 5);
	P7(s, OM_CP_DRAW_INDX_OFFSET, 0x00000884, 1, 3);        /* TRILIST, auto index, 3 vertices */
	OM_MARK(s, 6);

	/* --- D. fd5_emit_sysmem_fini */
	P7(s, OM_CP_SKIP_IB2_ENABLE_GLOBAL, 0);
	om_lrz_flush(s);
	P7(s, OM_CP_EVENT_WRITE, (1u << 30) | OM_PC_CCU_FLUSH_COLOR_TS, OM_LO(scr), OM_HI(scr), 0);
	P7(s, OM_CP_EVENT_WRITE, (1u << 30) | OM_PC_CCU_FLUSH_DEPTH_TS, OM_LO(scr + 8), OM_HI(scr + 8), 0);
	OM_WFI(s);
	OM_MARK(s, 7);
	return 0;
}

/*
 * The M5 shaders (tools/oceangpu/shaders/tri-vs.asm, tri-fs.asm, assembled
 * by Mesa's ir3 assembler through tools/oceangpu/ir3asm: build/oceangpu/
 * tri-vs.bin, tri-fs.bin, first 16 instructions). pm4-check.py compares
 * them with those files when they exist.
 *   VS: position from the vertex id: vid 0,1,2 -> (-1,-1) (0,1) (1,-1)
 *   FS: constant color in r0.xyzw; each component is a mov.f32f32 with an
 *       immediate, and the immediate is the low dword of the instruction
 *       (dwords 0, 2, 4, 6 = r, g, b, a), so a clear color is patched in.
 */
static const uint32_t om_tri_vs[32] = {
	0x3f800000, 0x20444005, 0xc0000000, 0x20444006, 0x00000004, 0x200c4007, 0x00000000, 0x20444002,
	0x3f800000, 0x20444003, 0x00000000, 0x00000000, 0x40050007, 0x40100000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00068000, 0x40700006, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00050006, 0x40100001, 0x00000000, 0x03000000,
};
static const uint32_t om_tri_fs[32] = {
	0x3f800000, 0x20444000, 0x3f000000, 0x20444001, 0x00000000, 0x20444002, 0x3f800000, 0x20444003,
	0x00000000, 0x03000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
};

#endif
