/*
 * M8 core (see m8core.h). No Objective-C, no allocation.
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <string.h>

#include "m8core.h"

/* ------------------------------------------------------------ metallib */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

static int
in_range(uint64_t off, uint64_t len, uint64_t limit)
{
	return off <= limit && len <= limit - off;
}

int
om_mlib_open(struct om_mlib *m, const void *buf, size_t size)
{
	const uint8_t *b = buf;
	memset(m, 0, sizeof(*m));
	if (b == NULL || size < 0x58 || memcmp(b, "MTLB", 4) != 0) {
		return -1;
	}
	uint64_t fl_off = rd64(b + 0x18), fl_size = rd64(b + 0x20);
	uint64_t pub_off = rd64(b + 0x28), pub_size = rd64(b + 0x30);
	if (!in_range(fl_off, fl_size, size) || fl_size < 4 || !in_range(pub_off, pub_size, size)) {
		return -1;
	}
	m->b = b;
	m->n = size;
	m->count = rd32(b + fl_off);
	m->fl_cur = (size_t)fl_off + 4;
	m->fl_end = (size_t)(fl_off + fl_size);
	m->pub_off = pub_off;
	m->pub_size = pub_size;
	return 0;
}

/* tag stream [p, end): 4-char tag, u16 length, payload; ENDT ends it.
 * Calls back for each tag; -1 malformed. */
struct tagv {
	const uint8_t *v;
	uint32_t len;
};

static int
find_tags(const uint8_t *p, const uint8_t *end, const char *const *want, struct tagv *got, unsigned nwant)
{
	for (unsigned i = 0; i < nwant; i++) {
		got[i].v = NULL;
		got[i].len = 0;
	}
	while (p + 4 <= end) {
		if (memcmp(p, "ENDT", 4) == 0) {
			return 0;
		}
		if (p + 6 > end) {
			return -1;
		}
		uint32_t n = rd16(p + 4);
		if (p + 6 + n > end) {
			return -1;
		}
		for (unsigned i = 0; i < nwant; i++) {
			if (memcmp(p, want[i], 4) == 0 && got[i].v == NULL) {
				got[i].v = p + 6;
				got[i].len = n;
			}
		}
		p += 6 + n;
	}
	return -1;
}

int
om_mlib_next(struct om_mlib *m, struct om_mlib_fn *fn)
{
	memset(fn, 0, sizeof(*fn));
	if (m->next >= m->count) {
		return 0;
	}
	/* each group: u32 size, then tags up to ENDT. The size steps to the
	 * next group (as metallib.py); it can reach 4 bytes past the list's
	 * stated size, so only the file bounds it */
	if (m->fl_cur + 4 > m->fl_end) {
		return -1;
	}
	const uint8_t *g = m->b + m->fl_cur;
	uint32_t gsz = rd32(g);
	if (gsz < 8 || m->fl_cur + gsz > m->n) {
		return -1;
	}
	static const char *const want[] = { "NAME", "TYPE", "HASH", "OFFT" };
	struct tagv t[4];
	if (find_tags(g + 4, g + gsz, want, t, 4) != 0 || t[0].v == NULL || t[0].len == 0 ||
	    t[0].v[t[0].len - 1] != 0) {
		return -1;
	}
	fn->name = (const char *)t[0].v;
	fn->type = t[1].v && t[1].len >= 1 ? t[1].v[0] : 0xff;
	fn->hash = t[2].v && t[2].len == 32 ? t[2].v : NULL;
	if (t[3].v && t[3].len >= 24) {
		/* public metadata of this function: u32 size, then tags */
		uint64_t po = rd64(t[3].v);
		if (po + 4 <= m->pub_size) {
			const uint8_t *pm = m->b + m->pub_off + po;
			uint32_t psz = rd32(pm);
			if (po + psz <= m->pub_size && psz >= 4) {
				static const char *const cw[] = { "CNST" };
				struct tagv c;
				if (find_tags(pm + 4, pm + psz, cw, &c, 1) == 0 && c.v && c.len >= 2) {
					fn->cnst = c.v;
					fn->cnst_len = c.len;
				}
			}
		}
	}
	m->fl_cur += gsz;
	m->next++;
	return 1;
}

/* CNST payload: u16 count, then per constant: name NUL, u8 MTLDataType,
 * u16 index, u8 flags (1 = required?) */
static int
fc_iter(const struct om_mlib_fn *fn, uint32_t *pos, const char **name, uint32_t *type, uint32_t *index)
{
	const uint8_t *c = fn->cnst;
	uint32_t i = *pos, n = fn->cnst_len;
	if (i < 2) {
		i = 2;
	}
	if (i >= n) {
		return 0;
	}
	uint32_t s = i;
	while (i < n && c[i]) {
		i++;
	}
	if (i + 5 > n) {
		return 0;
	}
	*name = (const char *)c + s;
	*type = c[i + 1];
	*index = rd16(c + i + 2);
	*pos = i + 5;
	return 1;
}

uint32_t
om_mlib_fc_count(const struct om_mlib_fn *fn)
{
	return fn->cnst ? rd16(fn->cnst) : 0;
}

int
om_mlib_fc_lookup(const struct om_mlib_fn *fn, const char *name, uint32_t *index, uint32_t *type)
{
	if (fn->cnst == NULL || name == NULL) {
		return -1;
	}
	uint32_t pos = 0, t, ix;
	const char *nm;
	for (uint32_t k = 0, cnt = om_mlib_fc_count(fn); k < cnt && fc_iter(fn, &pos, &nm, &t, &ix); k++) {
		if (strcmp(nm, name) == 0) {
			*index = ix;
			*type = t;
			return 0;
		}
	}
	return -1;
}

int
om_mlib_fc_name(const struct om_mlib_fn *fn, uint32_t index, const char **name, uint32_t *type)
{
	if (fn->cnst == NULL) {
		return -1;
	}
	uint32_t pos = 0, t, ix;
	const char *nm;
	for (uint32_t k = 0, cnt = om_mlib_fc_count(fn); k < cnt && fc_iter(fn, &pos, &nm, &t, &ix); k++) {
		if (ix == index) {
			*name = nm;
			*type = t;
			return 0;
		}
	}
	return -1;
}

int
om_fc_value(uint32_t type, const void *p, uint32_t *out)
{
	const uint8_t *b = p;
	switch (type) {
	case 53: /* Bool */
		*out = b[0] ? 1 : 0;
		return 0;
	case 49: /* UChar */
		*out = b[0];
		return 0;
	case 45: /* Char */
		*out = (uint32_t)(int32_t)(int8_t)b[0];
		return 0;
	case 41: /* UShort */
	case 16: /* Half: its bit pattern */
		*out = rd16(b);
		return 0;
	case 37: /* Short */
		*out = (uint32_t)(int32_t)(int16_t)rd16(b);
		return 0;
	case 29: /* Int */
	case 33: /* UInt */
	case 3:  /* Float: its bit pattern */
		*out = rd32(b);
		return 0;
	default:
		return -1;
	}
}

/* ------------------------------------------------------------ pipeline */

int
om_m8_pipeline_init(struct oa5_pipeline *p, const struct osc_file *f, const struct osc_entry *vs,
                    const struct osc_entry *fs, unsigned ncolor, const struct om_m8_color *color,
                    const struct oa5_vertex_attr attr[31], const struct oa5_vertex_layout layout[31],
                    int alpha_to_coverage, uint32_t compat, char *msg, unsigned msglen)
{
	return om_m8_pipeline_init_ex(p, f, vs, fs, ncolor, color, attr, layout, alpha_to_coverage, compat, NULL, msg,
	    msglen);
}

int
om_m8_pipeline_init_ex(struct oa5_pipeline *p, const struct osc_file *f, const struct osc_entry *vs,
                       const struct osc_entry *fs, unsigned ncolor, const struct om_m8_color *color,
                       const struct oa5_vertex_attr attr[31], const struct oa5_vertex_layout layout[31],
                       int alpha_to_coverage, uint32_t compat, const char *const *fs_unlinked_ok, char *msg,
                       unsigned msglen)
{
	memset(p, 0, sizeof(*p));
	p->vs.f = p->fs.f = f;
	p->vs.e = vs;
	p->fs.e = fs;
	p->fs.unlinked_ok = fs_unlinked_ok;
	p->vs.code.bo = p->fs.code.bo = OA5_NO_BO;
	if (ncolor > 8) {
		ncolor = 8;
	}
	/* attachments up to the last one with a format */
	unsigned n = 0;
	for (unsigned i = 0; i < ncolor; i++) {
		p->color_format[i] = color[i].pixel_format;
		p->blend[i] = color[i].blend;
		if (color[i].pixel_format) {
			n = i + 1;
		}
	}
	p->nr_cbufs = n;
	for (unsigned i = 0; i < 31; i++) {
		p->attr[i] = attr[i];
		p->layout[i] = layout[i];
	}
	p->alpha_to_coverage = alpha_to_coverage != 0;
	p->compat = compat;
	return oa5_check_pipeline(p, msg, msglen);
}

void
om_m8_sampler_init(struct oa5_sampler *s, uint32_t min_filter, uint32_t mag_filter, uint32_t mip_filter,
                   uint32_t s_mode, uint32_t t_mode, uint32_t r_mode, uint32_t max_anisotropy, uint32_t compare,
                   int normalized, uint32_t border, float lod_min, float lod_max)
{
	memset(s, 0, sizeof(*s));
	s->min_filter = (uint8_t)min_filter;
	s->mag_filter = (uint8_t)mag_filter;
	s->mip_filter = (uint8_t)mip_filter;
	s->s = (uint8_t)s_mode;
	s->t = (uint8_t)t_mode;
	s->r = (uint8_t)r_mode;
	s->max_anisotropy = (uint8_t)(max_anisotropy < 1 ? 1 : max_anisotropy > 16 ? 16 : max_anisotropy);
	s->compare = (uint8_t)compare;
	s->unnormalized = !normalized;
	s->border_color = (uint8_t)border;
	s->lod_min = lod_min;
	s->lod_max = lod_max;
}

int
om_m8_sampler_uses_border(const struct oa5_sampler *s)
{
	/* MTLSamplerAddressMode: 4 ClampToZero, 5 ClampToBorderColor */
	return s->s >= 4 || s->t >= 4 || s->r >= 4;
}

uint32_t
om_m8_layer_size(uint32_t pitch, uint32_t height)
{
	return pitch * ((height + 31u) & ~31u);
}

/* ------------------------------------------------------------ draw */

int
om_m8_emit(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
           const struct oa5_draw_state *ds, const struct oa5_draw *d, struct oa5_addr scratch16)
{
	oa5_emit_restore(r);
	oa5_emit_sysmem_prep(r, fb);
	if (om_m8_fb_barrier(p)) {
		oa5_emit_fb_read_barrier(r, scratch16);
	}
	oa5_emit_draw_state(r, fb, p, ds);
	oa5_emit_draw(r, p, d);
	oa5_emit_sysmem_fini(r, scratch16);
	return r->error ? -1 : 0;
}

int g_om_fb_all;

int
om_m8_fb_barrier(const struct oa5_pipeline *p)
{
	if (g_om_fb_all) {
		return p->fs.e != NULL && (p->fs.e->flags & OSC_F_FB_FETCH) != 0;
	}
	return oa5_fs_reads_fb(p->fs.e);
}

static int
rect_empty(const uint32_t r[4])
{
	return r[2] <= r[0] || r[3] <= r[1];
}

int
om_fbw_need(const struct om_fbw *w, int fetch, int cont, int overlap, const uint32_t rect[4])
{
	if (!fetch) {
		return 0;
	}
	if (!cont || !overlap) {
		return 1;
	}
	for (uint32_t i = 0; i < w->n && i < OM_FBW_MAX; i++) {
		const uint32_t *a = w->r[i];
		if (a[0] < rect[2] && rect[0] < a[2] && a[1] < rect[3] && rect[1] < a[3]) {
			return 1;
		}
	}
	return 0;
}

void
om_fbw_note(struct om_fbw *w, int cont, int barrier, const uint32_t rect[4])
{
	if (!cont || barrier) {
		w->n = 0;
	}
	if (rect_empty(rect)) {
		return;         /* writes nothing */
	}
	if (w->n < OM_FBW_MAX) {
		memcpy(w->r[w->n++], rect, 4 * sizeof(uint32_t));
		return;
	}
	uint32_t *b = w->r[OM_FBW_MAX - 1];     /* full: the last entry grows into the bounding box */
	b[0] = rect[0] < b[0] ? rect[0] : b[0];
	b[1] = rect[1] < b[1] ? rect[1] : b[1];
	b[2] = rect[2] > b[2] ? rect[2] : b[2];
	b[3] = rect[3] > b[3] ? rect[3] : b[3];
}

int
om_m8_emit_ex(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
              const struct oa5_prebaked *pb, int cont, int same_prog, const struct oa5_draw_state *ds,
              const struct oa5_draw *d, struct oa5_addr scratch16)
{
	return om_m8_emit_fb(r, fb, p, pb, cont, same_prog, om_m8_fb_barrier(p), ds, d, scratch16);
}

int
om_m8_emit_fb(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
              const struct oa5_prebaked *pb, int cont, int same_prog, int fetch,
              const struct oa5_draw_state *ds, const struct oa5_draw *d, struct oa5_addr scratch16)
{
	if (!cont) {
		oa5_emit_restore(r);
		oa5_emit_sysmem_prep(r, fb);
		if (fetch) {
			oa5_emit_fb_read_barrier(r, scratch16);
		}
	} else if (fetch) {
		oa5_emit_fb_read_barrier(r, scratch16);
		oa5_emit_tex_invalidate(r);
	}
	if (pb) {
		oa5_emit_draw_state_prebaked(r, fb, p, ds, pb, cont && same_prog);
	} else {
		oa5_emit_draw_state(r, fb, p, ds);
	}
	oa5_emit_draw(r, p, d);
	oa5_emit_sysmem_fini(r, scratch16);
	return r->error ? -1 : 0;
}

int
om_m8_emit_body(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
                const struct oa5_prebaked *pb, int same_prog, const struct oa5_draw_state *ds,
                const struct oa5_draw *d, struct oa5_addr scratch16)
{
	if (om_m8_fb_barrier(p)) {
		oa5_emit_fb_read_barrier(r, scratch16);
		oa5_emit_tex_invalidate(r);
	}
	if (pb) {
		oa5_emit_draw_state_prebaked(r, fb, p, ds, pb, same_prog);
	} else {
		oa5_emit_draw_state(r, fb, p, ds);
	}
	oa5_emit_draw(r, p, d);
	return r->error ? -1 : 0;
}

uint32_t
om_m8_write_fini(uint32_t *dw, int markers, struct oa5_addr scratch16)
{
	struct oa5_ring r;
	oa5_ring_init(&r, dw, 64, NULL, 0);
	r.markers = markers != 0;
	oa5_emit_sysmem_fini(&r, scratch16);
	return r.error ? 0 : r.n;
}

uint32_t
om_m8_fini_dwords(int markers)
{
	uint32_t dw[64];
	struct oa5_ring r;
	oa5_ring_init(&r, dw, 64, NULL, 0);
	r.markers = markers != 0;
	struct oa5_addr a = { 0, 0, 0 };
	oa5_emit_sysmem_fini(&r, a);
	return r.n;
}
