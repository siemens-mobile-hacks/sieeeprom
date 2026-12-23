/* SPDX-License-Identifier: MIT */
/*
 * The read path: partitions, the index walk in the mount's order, block lookup and reads
 * (doc/format.md). No library calls: build it with -fno-tree-loop-distribute-patterns (GCC) so
 * that the byte loops stay loops; `make freestanding` checks the object.
 */
#include <stddef.h>

#include "sieeeprom_internal.h"

static void zero(void *p, uint32_t n) {
	uint8_t *d = p;

	for (uint32_t i = 0; i < n; i++)
		d[i] = 0;
}

static void copy(void *dst, const void *src, uint32_t n) {
	uint8_t *d = dst;
	const uint8_t *s = src;

	for (uint32_t i = 0; i < n; i++)
		d[i] = s[i];
}

static uint32_t u32(const uint8_t *p) {
	return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int sieeeprom_rd(const sieeeprom *ee, uint32_t off, void *buf, uint32_t len) {
	const sieeeprom_flash *fl = ee->fl;

	if (off > fl->size || len > fl->size - off)
		return SIEEEPROM_ERR_PARAM;
	if (fl->map) {
		copy(buf, fl->map + off, len);
		return 0;
	}
	return fl->read(fl->ctx, off, buf, len) < 0 ? SIEEEPROM_ERR_IO : 0;
}

/* The state of the pair the highest cleared bit is in (doc/format.md S2, FUN_a0573020). */
uint32_t sieeeprom_round(uint32_t raw) {
	int h = 31;

	if (raw == SIEEEPROM_FREE)
		return SIEEEPROM_FREE;
	while ((raw >> h) & 1u)
		h--;
	if (h >= 8)
		return SIEEEPROM_UNKNOWN;
	return 0xFFFFFFFFu << (2 * (h / 2 + 1));
}

void sieeeprom_geom(const sieeeprom *ee, uint32_t size, struct geom *g) {
	zero(g, sizeof(*g));
	if (ee->layout == SIEEEPROM_SG) {
		g->head_len = size;
		g->head_units = ee->kind == SIEEEPROM_EELITE ? (size + 3u) & ~3u : size;
		return;
	}
	if (ee->kind == SIEEEPROM_EELITE) {
		if (size <= LITE_TAIL) {
			g->tail_len = size;
			g->pad = HALF;
		} else {
			g->head_len = size;
			g->head_units = (size + UNIT - 1) / UNIT * UNIT;
		}
		return;
	}
	uint32_t r = size % UNIT;
	if (r <= FULL_TAIL) {
		g->head_len = g->head_units = size - r;
		g->tail_len = r;
		g->pad = (r + HALF - 1) & ~(HALF - 1);
	} else {
		g->head_len = size;
		g->head_units = size - r + UNIT;
	}
}

uint32_t sieeeprom_storage(const sieeeprom *ee, uint32_t size) {
	struct geom g;

	sieeeprom_geom(ee, size, &g);
	if (ee->layout == SIEEEPROM_SG)
		return g.head_units + SG_ENTRY;
	return NSG_SLOT + 2 * g.pad + g.head_units;
}

uint32_t sieeeprom_header_at(const sieeeprom *ee, unsigned part) {
	uint32_t base = ee->part[part].base;

	return ee->layout == SIEEEPROM_SG ? base : base + ee->part_size - NSG_HEADER;
}

uint32_t sieeeprom_tail_at(uint32_t entry, uint32_t n, uint32_t j) {
	uint32_t r = n - 1 - j;

	return entry - NSG_SLOT * (r / HALF + 1) + (HALF - 1) - r % HALF;
}

/* The header: the kind's name, the erase counter, two zero bytes, a formatted or reclaiming
 * state (doc/format.md S1). */
static int header(sieeeprom *ee, unsigned part) {
	static const char names[2][8] = {"EELITE", "EEFULL"};
	struct sieeeprom_part *pt = &ee->part[part];
	uint8_t h[16];
	int ret = sieeeprom_rd(ee, sieeeprom_header_at(ee, part), h, sizeof(h));

	if (ret < 0)
		return ret;
	for (unsigned i = 0; i < 8; i++)
		if (h[i] != (uint8_t)names[ee->kind][i])
			return 0;
	uint32_t st = sieeeprom_round(u32(h + 12));
	if (h[10] != 0 || h[11] != 0 || (st != SIEEEPROM_FORMATTED && st != SIEEEPROM_RECLAIMING))
		return 0;
	pt->counter = (uint16_t)(h[8] | h[9] << 8);
	pt->header_state = st;
	pt->status = st == SIEEEPROM_RECLAIMING ? SIEEEPROM_PART_RECLAIMING : SIEEEPROM_PART_OK;
	if (u32(h + 12) != st)
		ee->rounding++;
	return 0;
}

static void fill(const sieeeprom *ee, sieeeprom_rec *r, unsigned part, uint32_t at,
        const uint8_t *e, uint32_t st, const struct geom *g, uint32_t size) {
	uint32_t base = ee->part[part].base, idw = u32(e + 4);

	zero(r, sizeof(*r));
	r->entry = base + at;
	r->state = st;
	r->raw_state = u32(e);
	r->id = (idw & 0xFFFFFFu) + (ee->kind == SIEEEPROM_EEFULL ? SIEEEPROM_FULL_BASE : 0u);
	r->aux = (uint8_t)(idw >> 24);
	r->part = (uint8_t)part;
	r->size = size;
	r->head_off = base + (g->head_len ? u32(e + 12) : 0u);
	r->head_len = g->head_len;
	r->tail_len = g->tail_len;
}

/*
 * One partition's index from the top. An entry left allocated has no size yet: the mount gives
 * it zeros (doc/format.md M2), so it is taken as an empty record. *next gets the offset of the
 * next entry in the partition, negative when the index has reached the bottom.
 */
static int walk_nsg(const sieeeprom *ee, unsigned part,
        int (*fn)(void *arg, const sieeeprom_rec *r), void *arg, int32_t *next) {
	uint32_t base = ee->part[part].base;
	int32_t at = (int32_t)(ee->part_size - NSG_HEADER - NSG_SLOT);
	bool pending = false;

	while (at >= 0) {
		uint8_t e[16];
		int ret = sieeeprom_rd(ee, base + (uint32_t)at, e, sizeof(e));
		if (ret < 0)
			return ret;
		if (u32(e) == SIEEEPROM_FREE)
			break;
		uint32_t st = sieeeprom_round(u32(e));
		if (pending || st == SIEEEPROM_UNKNOWN) {
			*next = at;
			return SIEEEPROM_ERR_CORRUPT;
		}
		uint32_t size = st == SIEEEPROM_ALLOC ? 0 : u32(e + 8), off = u32(e + 12);
		if (size > ee->part_size) { /* the unit rounding in sieeeprom_geom would wrap */
			*next = at;
			return SIEEEPROM_ERR_CORRUPT;
		}
		struct geom g;
		sieeeprom_geom(ee, size, &g);
		int32_t low = at - (int32_t)(2 * g.pad);
		if (low < 0 ||
		        (g.head_units && (off > (uint32_t)low || g.head_units > (uint32_t)low - off))) {
			*next = at;
			return SIEEEPROM_ERR_CORRUPT;
		}
		sieeeprom_rec r;
		fill(ee, &r, part, (uint32_t)at, e, st, &g, size);
		if (fn && (ret = fn(arg, &r)) != 0)
			return ret;
		pending = st == SIEEEPROM_ALLOC || st == SIEEEPROM_WRITING;
		at = low - (int32_t)NSG_SLOT;
	}
	*next = at;
	return 0;
}

static int walk_sg(const sieeeprom *ee, unsigned part, int (*fn)(void *arg, const sieeeprom_rec *r),
        void *arg, int32_t *next) {
	uint32_t base = ee->part[part].base;
	int32_t at = (int32_t)(ee->part_size - SG_ENTRY);
	bool pending = false;

	while (at >= (int32_t)SG_HEADER) {
		uint8_t e[16];
		int ret = sieeeprom_rd(ee, base + (uint32_t)at, e, sizeof(e));
		if (ret < 0)
			return ret;
		if (u32(e) == SIEEEPROM_FREE)
			break;
		uint32_t st = sieeeprom_round(u32(e));
		if (pending || st == SIEEEPROM_UNKNOWN) {
			*next = at;
			return SIEEEPROM_ERR_CORRUPT;
		}
		uint32_t size = st == SIEEEPROM_ALLOC ? 0 : u32(e + 8), off = u32(e + 12);
		if (size > ee->part_size) { /* the unit rounding in sieeeprom_geom would wrap */
			*next = at;
			return SIEEEPROM_ERR_CORRUPT;
		}
		struct geom g;
		sieeeprom_geom(ee, size, &g);
		if (g.head_units &&
		        (off < SG_HEADER || off > (uint32_t)at || g.head_units > (uint32_t)at - off)) {
			*next = at;
			return SIEEEPROM_ERR_CORRUPT;
		}
		sieeeprom_rec r;
		fill(ee, &r, part, (uint32_t)at, e, st, &g, size);
		if (fn && (ret = fn(arg, &r)) != 0)
			return ret;
		pending = st == SIEEEPROM_ALLOC || st == SIEEEPROM_WRITING;
		at -= (int32_t)SG_ENTRY;
	}
	*next = at;
	return 0;
}

static int walk_part(const sieeeprom *ee, unsigned part,
        int (*fn)(void *arg, const sieeeprom_rec *r), void *arg, int32_t *next) {
	return ee->layout == SIEEEPROM_SG ? walk_sg(ee, part, fn, arg, next)
	                                  : walk_nsg(ee, part, fn, arg, next);
}

int sieeeprom_walk_part(const sieeeprom *ee, unsigned part,
        int (*fn)(void *arg, const sieeeprom_rec *r), void *arg) {
	int32_t next;

	if (part >= ee->nparts || ee->part[part].status == SIEEEPROM_PART_NONE)
		return 0;
	return walk_part(ee, part, fn, arg, &next);
}

struct stats {
	const sieeeprom *ee;
	struct sieeeprom_part *pt;
	uint32_t rounding;
};

static int account(void *arg, const sieeeprom_rec *r) {
	struct stats *s = arg;
	struct sieeeprom_part *pt = s->pt;
	uint32_t storage = sieeeprom_storage(s->ee, r->size);

	pt->entries++;
	pt->used += storage;
	if (r->state == SIEEEPROM_VALID)
		pt->valid += storage;
	if (r->head_len) {
		struct geom g;
		sieeeprom_geom(s->ee, r->size, &g);
		uint32_t end = r->head_off - pt->base + g.head_units;
		if (end > pt->data_end)
			pt->data_end = end;
	}
	if (r->state == SIEEEPROM_ALLOC || r->state == SIEEEPROM_WRITING) {
		pt->pending = r->entry;
		pt->pending_state = r->state;
	}
	if (r->raw_state != r->state)
		s->rounding++;
	return 0;
}

static unsigned count_headers(sieeeprom *ee) {
	unsigned n = 0;

	for (unsigned i = 0; i < ee->nparts; i++) {
		ee->part[i].base = i * ee->part_size;
		if (header(ee, i) < 0)
			return 0;
		n += ee->part[i].status != SIEEEPROM_PART_NONE;
	}
	return n;
}

/* Partition sizes are powers of two: no division, which the ARM926 lacks. */
static bool try_layout(sieeeprom *ee, uint8_t layout, unsigned shift) {
	uint32_t part_size = 1u << shift;

	if (ee->fl->size < part_size || (ee->fl->size & (part_size - 1)))
		return false;
	ee->layout = layout;
	ee->part_size = part_size;
	ee->nparts = (uint8_t)(ee->fl->size >> shift);
	if (ee->fl->size >> shift > SIEEEPROM_MAX_PARTS)
		return false;
	ee->rounding = 0;
	for (unsigned i = 0; i < SIEEEPROM_MAX_PARTS; i++)
		zero(&ee->part[i], sizeof(ee->part[i]));
	return count_headers(ee) > 0;
}

int sieeeprom_open(sieeeprom *ee, const sieeeprom_flash *fl, enum sieeeprom_kind kind) {
	unsigned reclaiming = 0;

	zero(ee, sizeof(*ee));
	if (!fl || (!fl->map && !fl->read) || kind > SIEEEPROM_EEFULL)
		return SIEEEPROM_ERR_PARAM;
	ee->fl = fl;
	ee->kind = (uint8_t)kind;
	if (!try_layout(ee, SIEEEPROM_NSG, 18) && !try_layout(ee, SIEEEPROM_SG, 17)) {
		ee->layout = SIEEEPROM_NONE;
		ee->nparts = 0;
		return SIEEEPROM_ERR_NOTFOUND;
	}
	for (unsigned i = 0; i < ee->nparts; i++) {
		struct sieeeprom_part *pt = &ee->part[i];
		pt->pending = pt->stop = SIEEEPROM_NO_ENTRY;
		if (pt->status == SIEEEPROM_PART_NONE)
			continue;
		reclaiming += pt->status == SIEEEPROM_PART_RECLAIMING;
		pt->data_end = ee->layout == SIEEEPROM_SG ? SG_HEADER : 0;
		struct stats s = {ee, pt, 0};
		int32_t next;
		int ret = walk_part(ee, i, account, &s, &next);
		if (ret == SIEEEPROM_ERR_CORRUPT) {
			pt->corrupt = ee->corrupt = true;
			pt->stop = pt->base + (uint32_t)next;
		} else if (ret < 0) {
			return ret;
		}
		pt->next = next < 0 ? 0 : (uint32_t)next;
		if (pt->data_end > pt->next + (ee->layout == SIEEEPROM_SG ? SG_ENTRY : NSG_SLOT))
			pt->corrupt = ee->corrupt = true;
		ee->rounding += s.rounding;
		ee->pendings += pt->pending != SIEEEPROM_NO_ENTRY;
	}
	if (reclaiming > 1)
		ee->corrupt = true;
	return 0;
}

void sieeeprom_order(const sieeeprom *ee, uint8_t order[SIEEEPROM_MAX_PARTS]) {
	unsigned n = 0;

	for (unsigned pass = 0; pass < 2; pass++)
		for (unsigned i = 0; i < ee->nparts; i++)
			if ((ee->part[i].status == SIEEEPROM_PART_RECLAIMING) == (pass == 1))
				order[n++] = (uint8_t)i;
}

int sieeeprom_walk(const sieeeprom *ee, int (*fn)(void *arg, const sieeeprom_rec *r), void *arg) {
	uint8_t order[SIEEEPROM_MAX_PARTS];

	sieeeprom_order(ee, order);
	for (unsigned k = 0; k < ee->nparts; k++) {
		int ret = sieeeprom_walk_part(ee, order[k], fn, arg);
		if (ret > 0 || (ret < 0 && ret != SIEEEPROM_ERR_CORRUPT))
			return ret;
	}
	return 0;
}

struct finder {
	uint32_t id;
	sieeeprom_rec *out;
};

static int match(void *arg, const sieeeprom_rec *r) {
	struct finder *f = arg;

	if (r->state != SIEEEPROM_VALID || r->id != f->id)
		return 0;
	copy(f->out, r, sizeof(*r));
	return 1;
}

void sieeeprom_payload(
        const sieeeprom *ee, sieeeprom_rec *r, const uint8_t *first, const uint8_t *last) {
	uint32_t meta;

	if (ee->kind == SIEEEPROM_EEFULL) {
		r->version = *first;
		r->extended = (r->version & 0x80u) && r->version != 0xFF;
		meta = r->extended ? 6u : 1u;
		r->data_pos = meta;
	} else {
		r->version = ee->layout == SIEEEPROM_SG ? *last : r->aux;
		r->extended = (r->version & 0x80u) != 0;
		meta = (ee->layout == SIEEEPROM_SG ? 1u : 0u) + (r->extended ? 5u : 0u);
		r->data_pos = 0;
	}
	r->data_len = r->size >= meta ? r->size - meta : 0;
}

int sieeeprom_find(const sieeeprom *ee, uint32_t id, sieeeprom_rec *r) {
	struct finder f = {id, r};
	int ret = sieeeprom_walk(ee, match, &f);
	uint8_t first = 0xFF, last = 0xFF;

	if (ret < 0)
		return ret;
	if (ret == 0)
		return SIEEEPROM_ERR_NOTFOUND;
	if (r->size == 0)
		return SIEEEPROM_ERR_CORRUPT;
	if ((ret = sieeeprom_read_record(ee, r, 0, &first, 1)) < 0 ||
	        (ret = sieeeprom_read_record(ee, r, r->size - 1, &last, 1)) < 0)
		return ret;
	sieeeprom_payload(ee, r, &first, &last);
	uint32_t meta = ee->kind == SIEEEPROM_EEFULL ? r->data_pos : r->size - r->data_len;
	return r->size < meta ? SIEEEPROM_ERR_CORRUPT : 0;
}

int sieeeprom_read_record(
        const sieeeprom *ee, const sieeeprom_rec *r, uint32_t pos, void *buf, uint32_t len) {
	uint8_t *out = buf;

	if (pos > r->size || len > r->size - pos)
		return SIEEEPROM_ERR_RANGE;
	if (pos < r->head_len) {
		uint32_t n = r->head_len - pos < len ? r->head_len - pos : len;
		int ret = sieeeprom_rd(ee, r->head_off + pos, out, n);
		if (ret < 0)
			return ret;
		out += n;
		pos += n;
		len -= n;
	}
	while (len) {
		uint32_t j = pos - r->head_len, rem = r->tail_len - 1 - j;
		uint32_t n = rem % HALF + 1 < len ? rem % HALF + 1 : len;
		int ret = sieeeprom_rd(ee, sieeeprom_tail_at(r->entry, r->tail_len, j), out, n);
		if (ret < 0)
			return ret;
		out += n;
		pos += n;
		len -= n;
	}
	return 0;
}

int sieeeprom_read(
        const sieeeprom *ee, const sieeeprom_rec *r, uint32_t pos, void *buf, uint32_t len) {
	if (pos > r->data_len || len > r->data_len - pos)
		return SIEEEPROM_ERR_RANGE;
	return sieeeprom_read_record(ee, r, r->data_pos + pos, buf, len);
}

const uint8_t *sieeeprom_flat(const sieeeprom *ee, const sieeeprom_rec *r) {
	const uint8_t *map = ee->fl->map;
	uint32_t a = r->data_pos, b = r->data_pos + r->data_len;

	if (!map || r->data_len == 0)
		return NULL;
	if (b <= r->head_len)
		return map + r->head_off + a;
	if (a < r->head_len)
		return NULL;
	uint32_t first = r->tail_len - 1 - (a - r->head_len), last = r->tail_len - (b - r->head_len);
	if (first / HALF != last / HALF)
		return NULL;
	return map + sieeeprom_tail_at(r->entry, r->tail_len, a - r->head_len);
}
