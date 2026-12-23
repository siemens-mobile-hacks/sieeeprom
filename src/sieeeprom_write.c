/* SPDX-License-Identifier: MIT */
/* New copies of blocks, deletes, reclaims and the mount's repairs (doc/format.md W, R, M). */
#include <string.h>

#include "sieeeprom_internal.h"

#define CHUNK 64u

static void put32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static int reopen(sieeeprom *ee) {
	const sieeeprom_flash *fl = ee->fl;
	uint8_t *work = ee->work;
	int ret = sieeeprom_open(ee, fl, (enum sieeeprom_kind)ee->kind);

	ee->work = work;
	return ret;
}

/* Programs [off, off + len): even, split at the 1 KiB boundaries. */
static int prog(sieeeprom *ee, uint32_t off, const uint8_t *src, uint32_t len) {
	if ((off | len) & 1u || off > ee->fl->size || len > ee->fl->size - off)
		return SIEEEPROM_ERR_PARAM;
	while (len) {
		uint32_t n = UNIT - off % UNIT;
		if (n > len)
			n = len;
		if (ee->fl->program(ee->fl->ctx, off, src, n) < 0)
			return SIEEEPROM_ERR_IO;
		off += n;
		src += n;
		len -= n;
	}
	return 0;
}

/* A state into the low half of a state word: the high half stays FFFF. NSG programs the half-word,
 * SG the whole word with the high half FFFF (doc/format.md W1, W3). */
static int state(sieeeprom *ee, uint32_t at, uint32_t st) {
	uint8_t w[4] = {(uint8_t)st, (uint8_t)(st >> 8), 0xFF, 0xFF};

	return prog(ee, at, w, ee->layout == SIEEEPROM_SG ? 4 : 2);
}

static int erased(const sieeeprom *ee, uint32_t off, uint32_t len) {
	uint8_t buf[CHUNK];

	while (len) {
		uint32_t n = len < CHUNK ? len : CHUNK;
		int ret = sieeeprom_rd(ee, off, buf, n);
		if (ret < 0)
			return ret;
		for (uint32_t i = 0; i < n; i++)
			if (buf[i] != 0xFF)
				return SIEEEPROM_ERR_DIRTY;
		off += n;
		len -= n;
	}
	return 0;
}

/* Bytes [pos, pos + len) of the planned record. */
static int rec_bytes(
        const sieeeprom *ee, const sieeeprom_plan *p, uint32_t pos, uint8_t *buf, uint32_t len) {
	if (p->patch) {
		int ret = sieeeprom_read_record(ee, &p->old, pos, buf, len);
		if (ret < 0)
			return ret;
		for (uint32_t i = 0; i < len; i++)
			if (pos + i >= p->patch_pos && pos + i - p->patch_pos < p->data_len)
				buf[i] = p->data[pos + i - p->patch_pos];
		return 0;
	}
	for (uint32_t i = 0; i < len; i++) {
		uint32_t k = pos + i;
		if (k < p->prefix_len)
			buf[i] = p->prefix[k];
		else if (k - p->prefix_len < p->data_len)
			buf[i] = p->data[k - p->prefix_len];
		else
			buf[i] = p->suffix[k - p->prefix_len - p->data_len];
	}
	return 0;
}

/* Whether the stock's mount would accept the region for a write (doc/format.md M). */
static int ready(const sieeeprom *ee) {
	uint32_t dups, id;
	int ret = sieeeprom_assess(ee, &dups, &id);

	return ret == SIEEEPROM_ERR_REPAIR ? SIEEEPROM_ERR_REPAIR : ret;
}

/*
 * Where the record goes (doc/format.md W2): the fullest formatted partition with room for it
 * (FFS_FindBlockWithSpace, A05783FC); with the record accounted there the mount's check must still
 * hold, else the stock reclaims first (A0574908-A057494C). exclude: a partition being reclaimed.
 */
static int place(const sieeeprom *ee, sieeeprom_plan *p, int exclude, bool check) {
	uint32_t storage = sieeeprom_storage(ee, p->size);
	int best = -1;
	bool dead = false;

	for (unsigned i = 0; i < ee->nparts; i++) {
		const struct sieeeprom_part *pt = &ee->part[i];
		if ((int)i == exclude || pt->corrupt || pt->status != SIEEEPROM_PART_OK)
			continue;
		dead |= pt->used != pt->valid;
		uint32_t free = pt->next > pt->data_end ? pt->next - pt->data_end : 0;
		if (free < storage)
			continue;
		if (best < 0 || free < ee->part[best].next - ee->part[best].data_end)
			best = (int)i;
	}
	bool can_reclaim = ee->kind == SIEEEPROM_EEFULL && ee->nparts > 1 && dead;
	if (best < 0)
		return can_reclaim && exclude < 0 ? SIEEEPROM_ERR_RECLAIM : SIEEEPROM_ERR_NOSPC;
	if (check && !sieeeprom_reclaimable(ee, (unsigned)best, storage))
		return can_reclaim ? SIEEEPROM_ERR_RECLAIM : SIEEEPROM_ERR_NOSPC;

	const struct sieeeprom_part *pt = &ee->part[best];
	struct geom g;
	sieeeprom_geom(ee, p->size, &g);
	p->part = (uint8_t)best;
	p->entry = pt->base + pt->next;
	p->fit_lo = p->entry - 2 * g.pad;
	p->data_field = pt->data_end;
	p->head_off = pt->base + pt->data_end;
	p->head_len = g.head_len;
	p->head_units = g.head_units;
	p->tail_len = g.tail_len;
	if (ee->layout == SIEEEPROM_SG)
		return erased(ee, p->entry, SG_ENTRY) < 0 || erased(ee, p->head_off, p->head_len) < 0
		               ? SIEEEPROM_ERR_DIRTY
		               : 0;
	if (erased(ee, p->fit_lo, p->entry + NSG_SLOT - p->fit_lo) < 0 ||
	        erased(ee, p->head_off, p->head_units) < 0)
		return SIEEEPROM_ERR_DIRTY;
	return 0;
}

int sieeeprom_plan_write(const sieeeprom *ee, uint32_t id, uint8_t version, const void *data,
        uint32_t len, sieeeprom_plan *p) {
	int ret = ready(ee);

	if (ret < 0)
		return ret;
	memset(p, 0, sizeof(*p));
	if (!data && len)
		return SIEEEPROM_ERR_PARAM;
	if (ee->kind == SIEEEPROM_EEFULL) {
		/* A version with bit 7 has 5 more bytes the library doesn't know (doc/format.md S6). */
		if (id < SIEEEPROM_FULL_BASE || id - SIEEEPROM_FULL_BASE > 0xFFFFFFu ||
		        ((version & 0x80u) && version != 0xFF))
			return SIEEEPROM_ERR_PARAM;
		p->id = id - SIEEEPROM_FULL_BASE;
		p->prefix[0] = version;
		p->prefix_len = 1;
	} else {
		if (id >= SIEEEPROM_FULL_BASE || (version & 0x80u))
			return SIEEEPROM_ERR_PARAM;
		p->id = id;
		if (ee->layout == SIEEEPROM_SG) {
			p->suffix[0] = version;
			p->suffix_len = 1;
		} else {
			p->id |= (uint32_t)version << 24;
		}
	}
	p->data = data;
	p->data_len = len;
	p->size = p->prefix_len + len + p->suffix_len;
	if (p->size == 0 || p->size < len)
		return SIEEEPROM_ERR_PARAM;
	sieeeprom_rec old;
	ret = sieeeprom_find(ee, id, &old);
	if (ret < 0 && ret != SIEEEPROM_ERR_NOTFOUND && ret != SIEEEPROM_ERR_CORRUPT)
		return ret;
	p->old_entry = ret == SIEEEPROM_ERR_NOTFOUND ? SIEEEPROM_NO_ENTRY : old.entry;
	return place(ee, p, -1, true);
}

static void plan_copy(const sieeeprom_rec *r, uint32_t pos, const void *src, uint32_t len,
        sieeeprom_plan *p, const sieeeprom *ee) {
	memset(p, 0, sizeof(*p));
	p->patch = true;
	p->old = *r;
	p->patch_pos = pos;
	p->data = src;
	p->data_len = len;
	p->size = r->size;
	p->id = (r->id - (ee->kind == SIEEEPROM_EEFULL ? SIEEEPROM_FULL_BASE : 0u)) | (uint32_t)r->aux
	                                                                                      << 24;
	p->old_entry = r->entry;
}

int sieeeprom_plan_update(const sieeeprom *ee, uint32_t id, uint32_t pos, const void *src,
        uint32_t len, sieeeprom_plan *p) {
	sieeeprom_rec old;
	int ret = ready(ee);

	if (ret < 0)
		return ret;
	if ((ret = sieeeprom_find(ee, id, &old)) < 0)
		return ret;
	/* Where such a block's data starts is not established (doc/format.md S6). */
	if (!src || !len || old.extended)
		return SIEEEPROM_ERR_PARAM;
	if (pos > old.data_len || len > old.data_len - pos)
		return SIEEEPROM_ERR_RANGE;
	bool same = true;
	for (uint32_t done = 0; same && done < len;) {
		uint8_t buf[CHUNK];
		uint32_t n = len - done < CHUNK ? len - done : CHUNK;
		if ((ret = sieeeprom_read(ee, &old, pos + done, buf, n)) < 0)
			return ret;
		same = memcmp(buf, (const uint8_t *)src + done, n) == 0;
		done += n;
	}
	if (same)
		return 1;
	plan_copy(&old, old.data_pos + pos, src, len, p, ee);
	return place(ee, p, -1, true);
}

struct at_entry {
	uint32_t entry;
	sieeeprom_rec *out;
};

static int entry_at(void *arg, const sieeeprom_rec *r) {
	struct at_entry *a = arg;

	if (r->entry != a->entry)
		return 0;
	*a->out = *r;
	return 1;
}

static int rec_at(const sieeeprom *ee, uint32_t entry, sieeeprom_rec *r) {
	struct at_entry a = {entry, r};

	return sieeeprom_walk(ee, entry_at, &a) == 1 ? 0 : SIEEEPROM_ERR_NOTFOUND;
}

/* The new record reads back as planned, valid; the old copy reads obsolete. */
static int verify(sieeeprom *ee, const sieeeprom_plan *p, const sieeeprom_plan *orig) {
	sieeeprom_rec r;
	uint8_t a[CHUNK], b[CHUNK];

	if (rec_at(ee, p->entry, &r) < 0 || r.state != SIEEEPROM_VALID || r.size != p->size ||
	        r.head_off != (p->head_len ? p->head_off : r.head_off))
		return SIEEEPROM_ERR_VERIFY;
	for (uint32_t pos = 0; pos < p->size;) {
		uint32_t n = p->size - pos < CHUNK ? p->size - pos : CHUNK;
		if (sieeeprom_read_record(ee, &r, pos, a, n) < 0 || rec_bytes(ee, orig, pos, b, n) < 0 ||
		        memcmp(a, b, n))
			return SIEEEPROM_ERR_VERIFY;
		pos += n;
	}
	if (p->old_entry != SIEEEPROM_NO_ENTRY) {
		uint8_t w[4];
		if (sieeeprom_rd(ee, p->old_entry, w, 4) < 0 ||
		        sieeeprom_round(w[0] | w[1] << 8 | (uint32_t)w[2] << 16 | (uint32_t)w[3] << 24) !=
		                SIEEEPROM_OBSOLETE)
			return SIEEEPROM_ERR_VERIFY;
	}
	return 0;
}

/* A data unit against the record's bytes, which are left in the work buffer: 1 written, 0 still
 * erased, SIEEEPROM_ERR_DIRTY torn. A chip in object mode takes no second program of it. */
static int unit_state(sieeeprom *ee, const sieeeprom_plan *p, uint32_t u) {
	uint32_t n = p->head_len - u < UNIT ? p->head_len - u : UNIT;
	bool same = true, blank = true;
	int ret;

	memset(ee->work, 0xFF, UNIT);
	if ((ret = rec_bytes(ee, p, u, ee->work, n)) < 0)
		return ret;
	for (uint32_t at = 0; at < UNIT; at += CHUNK) {
		uint8_t buf[CHUNK];
		if ((ret = sieeeprom_rd(ee, p->head_off + u + at, buf, CHUNK)) < 0)
			return ret;
		same = same && !memcmp(buf, ee->work + at, CHUNK);
		for (uint32_t i = 0; i < CHUNK; i++)
			blank = blank && buf[i] == 0xFF;
	}
	return same ? 1 : blank ? 0 : SIEEEPROM_ERR_DIRTY;
}

/*
 * The stock's order (doc/format.md W1). skip: steps a cut already made (a move the mount
 * finishes, M3): 0 all, 3 from the data on.
 */
static int program_plan(sieeeprom *ee, const sieeeprom_plan *p, int skip) {
	uint8_t e[16];
	int ret = 0;

	if (ee->layout != SIEEEPROM_SG && p->head_units && !ee->work)
		return SIEEEPROM_ERR_PARAM; /* the NSG data units go through the work buffer */
	put32(e, SIEEEPROM_ALLOC);
	put32(e + 4, p->id);
	put32(e + 8, p->size);
	put32(e + 12, p->data_field);
	if (skip < 1 && (ret = state(ee, p->entry, SIEEEPROM_ALLOC)) < 0)
		return ret;
	if (skip < 2 && (ret = prog(ee, p->entry, e, sizeof(e))) < 0)
		return ret;
	if (skip < 3 && (ret = state(ee, p->entry, SIEEEPROM_WRITING)) < 0)
		return ret;
	if (ee->layout == SIEEEPROM_SG) {
		/* Packed byte after byte, in pieces that end at the 64-byte write buffers; a neighbour
		 * byte in the first or last half-word is programmed as it is (doc/format.md W3). */
		uint32_t start = p->head_off & ~1u, end = (p->head_off + p->head_len + 1) & ~1u;
		for (uint32_t off = start; off < end;) {
			uint8_t buf[SG_BUFFER];
			uint32_t n = SG_BUFFER - off % SG_BUFFER;
			if (n > end - off)
				n = end - off;
			if ((ret = sieeeprom_rd(ee, off, buf, n)) < 0)
				return ret;
			uint32_t lo = off < p->head_off ? p->head_off - off : 0;
			uint32_t hi = off + n > p->head_off + p->head_len ? p->head_off + p->head_len - off : n;
			if ((ret = rec_bytes(ee, p, off + lo - p->head_off, buf + lo, hi - lo)) < 0 ||
			        (ret = prog(ee, off, buf, n)) < 0)
				return ret;
			off += n;
		}
	} else {
		for (uint32_t u = 0; u < p->head_units; u += UNIT) {
			if ((ret = unit_state(ee, p, u)) < 0)
				return ret;
			if (ret == 0 && (ret = prog(ee, p->head_off + u, ee->work, UNIT)) < 0)
				return ret;
		}
		/* The A halves under the entry, the lowest first; FF where the tail doesn't reach. */
		uint32_t slots = (p->tail_len + HALF - 1) / HALF;
		for (uint32_t k = slots; k >= 1; k--) {
			uint8_t half[HALF];
			uint32_t at = p->entry - NSG_SLOT * k;
			memset(half, 0xFF, sizeof(half));
			for (uint32_t j = 0; j < p->tail_len; j++) {
				uint32_t a = sieeeprom_tail_at(p->entry, p->tail_len, j);
				if (a >= at && a < at + HALF &&
				        (ret = rec_bytes(ee, p, p->head_len + j, &half[a - at], 1)) < 0)
					return ret;
			}
			if ((ret = prog(ee, at, half, HALF)) < 0)
				return ret;
		}
	}
	if ((ret = state(ee, p->entry, SIEEEPROM_VALID)) < 0)
		return ret;
	if (p->old_entry != SIEEEPROM_NO_ENTRY &&
	        (ret = state(ee, p->old_entry, SIEEEPROM_OBSOLETE)) < 0)
		return ret;
	return 0;
}

/* After a move the old record is obsolete but still where it was: it is read for the check. */
static int apply(sieeeprom *ee, const sieeeprom_plan *p, int skip) {
	int ret = program_plan(ee, p, skip);

	if (ret < 0)
		return ret;
	if ((ret = reopen(ee)) < 0)
		return ret;
	return verify(ee, p, p);
}

int sieeeprom_apply(sieeeprom *ee, const sieeeprom_plan *p) {
	return apply(ee, p, 0);
}

int sieeeprom_delete(sieeeprom *ee, uint32_t id) {
	sieeeprom_rec r;
	int ret = ready(ee);

	if (ret < 0)
		return ret;
	if ((ret = sieeeprom_find(ee, id, &r)) < 0)
		return ret;
	if ((ret = state(ee, r.entry, SIEEEPROM_OBSOLETE)) < 0 || (ret = reopen(ee)) < 0)
		return ret;
	return sieeeprom_find(ee, id, &r) == SIEEEPROM_ERR_NOTFOUND ? 0 : SIEEEPROM_ERR_VERIFY;
}

/* The header (doc/format.md S1) the stock's format writes: state FC, the 16 bytes, F0. */
static int format_header(sieeeprom *ee, unsigned part, uint16_t counter) {
	static const char names[2][8] = {"EELITE", "EEFULL"};
	uint32_t at = sieeeprom_header_at(ee, part);
	uint8_t h[16];
	int ret;

	memcpy(h, names[ee->kind], 8);
	h[8] = (uint8_t)counter;
	h[9] = (uint8_t)(counter >> 8);
	h[10] = h[11] = 0;
	put32(h + 12, SIEEEPROM_ALLOC);
	if ((ret = state(ee, at + 12, SIEEEPROM_ALLOC)) < 0 || (ret = prog(ee, at, h, sizeof(h))) < 0)
		return ret;
	return state(ee, at + 12, SIEEEPROM_FORMATTED);
}

static int erase_part(sieeeprom *ee, unsigned part) {
	return ee->fl->erase(ee->fl->ctx, ee->part[part].base, ee->part_size) < 0 ? SIEEEPROM_ERR_IO
	                                                                          : 0;
}

struct first_valid {
	sieeeprom_rec *out;
};

static int first_valid(void *arg, const sieeeprom_rec *r) {
	struct first_valid *f = arg;

	if (r->state != SIEEEPROM_VALID)
		return 0;
	*f->out = *r;
	return 1;
}

static int first_in(const sieeeprom *ee, unsigned part, sieeeprom_rec *r) {
	struct first_valid f = {r};

	return sieeeprom_walk_part(ee, part, first_valid, &f) == 1;
}

/* The moves of a reclaim, the erase and the new header (doc/format.md R2, R3). */
static int finish_reclaim(sieeeprom *ee, unsigned v) {
	uint16_t counter = ee->part[v].counter;
	sieeeprom_rec r;
	int ret;

	while (first_in(ee, v, &r)) {
		if (sieeeprom_has_earlier(ee, &r)) {
			if ((ret = state(ee, r.entry, SIEEEPROM_OBSOLETE)) < 0 || (ret = reopen(ee)) < 0)
				return ret;
			continue;
		}
		sieeeprom_plan p;
		plan_copy(&r, 0, NULL, 0, &p, ee);
		if ((ret = place(ee, &p, (int)v, false)) < 0 || (ret = apply(ee, &p, 0)) < 0)
			return ret;
	}
	static const uint8_t zero[4];
	if ((ret = prog(ee, sieeeprom_header_at(ee, v) + 12, zero, sizeof(zero))) < 0 ||
	        (ret = erase_part(ee, v)) < 0 ||
	        (ret = format_header(ee, v, (uint16_t)(counter + 1))) < 0)
		return ret;
	return reopen(ee);
}

int sieeeprom_reclaim(sieeeprom *ee) {
	int best, ret = ready(ee);

	if (ret < 0)
		return ret;
	if (ee->kind != SIEEEPROM_EEFULL || ee->nparts < 2 || !ee->fl->erase ||
	        (ee->layout != SIEEEPROM_SG && !ee->work))
		return SIEEEPROM_ERR_PARAM;
	int v = sieeeprom_victim(ee, SIEEEPROM_MAX_PARTS, 0, &best);
	if (v < 0 || best < 0 || v == best)
		return SIEEEPROM_ERR_NOSPC;
	uint32_t free = ee->part[best].next - ee->part[best].data_end;
	if (ee->part[v].valid > free)
		return SIEEEPROM_ERR_NOSPC;
	if ((ret = state(ee, sieeeprom_header_at(ee, (unsigned)v) + 12, SIEEEPROM_RECLAIMING)) < 0 ||
	        (ret = reopen(ee)) < 0)
		return ret;
	return finish_reclaim(ee, (unsigned)v);
}

struct rounding {
	sieeeprom *ee;
	int ret;
};

static int round_one(void *arg, const sieeeprom_rec *r) {
	struct rounding *s = arg;

	if (r->raw_state != r->state && (s->ret = state(s->ee, r->entry, r->state)) < 0)
		return 1;
	return 0;
}

static int obsolete_later(void *arg, const sieeeprom_rec *r) {
	struct rounding *s = arg;

	if (r->state == SIEEEPROM_VALID && sieeeprom_has_earlier(s->ee, r) &&
	        (s->ret = state(s->ee, r->entry, SIEEEPROM_OBSOLETE)) < 0)
		return 1;
	return 0;
}

/* The entry a cut left allocated or writing, made a deleted record (doc/format.md M2). */
static int delete_pending(sieeeprom *ee, uint32_t entry, uint32_t st) {
	uint8_t e[16];
	int ret;

	if (st == SIEEEPROM_ALLOC) {
		memset(e, 0, sizeof(e));
		put32(e, SIEEEPROM_ALLOC);
		if ((ret = prog(ee, entry, e, sizeof(e))) < 0 || (ret = state(ee, entry, 0xFFFFFF3Cu)) < 0)
			return ret;
	} else if ((ret = state(ee, entry, 0xFFFFFF30u)) < 0) {
		return ret;
	}
	return state(ee, entry, SIEEEPROM_OBSOLETE);
}

/*
 * The entry of a move with a torn data unit. The stock saves the block to a scratch block, erases
 * it and writes it back without the torn data (doc/format.md M3). The library has no scratch
 * block: it deletes the entry, and finish_reclaim copies the record again below it. Only when all
 * that is left to move still fits, else nothing is changed and the stock can still finish it.
 */
static int abandon_move(sieeeprom *ee, unsigned v, unsigned dest) {
	const struct sieeeprom_part *pt = &ee->part[dest];
	uint32_t best = 0;

	for (unsigned i = 0; i < ee->nparts; i++) {
		const struct sieeeprom_part *q = &ee->part[i];
		uint32_t free = q->next > q->data_end ? q->next - q->data_end : 0;
		if (q->status == SIEEEPROM_PART_OK && free > best)
			best = free;
	}
	if (ee->part[v].valid > best)
		return SIEEEPROM_ERR_NOSPC;
	return delete_pending(ee, pt->pending, pt->pending_state);
}

/* A move a cut stopped: the reclaim's first valid record into the entry left (M3). */
static int finish_move(sieeeprom *ee, unsigned v, unsigned dest) {
	const struct sieeeprom_part *pt = &ee->part[dest];
	sieeeprom_rec r;
	uint8_t e[16];
	int ret;

	if (!first_in(ee, v, &r))
		return delete_pending(ee, pt->pending, pt->pending_state);
	if ((ret = sieeeprom_rd(ee, pt->pending, e, sizeof(e))) < 0)
		return ret;
	uint32_t size = e[8] | e[9] << 8 | (uint32_t)e[10] << 16 | (uint32_t)e[11] << 24;
	if (pt->pending_state == SIEEEPROM_WRITING && size != r.size)
		return SIEEEPROM_ERR_CORRUPT; /* 0xa4 */
	sieeeprom_plan p;
	struct geom g;
	plan_copy(&r, 0, NULL, 0, &p, ee);
	sieeeprom_geom(ee, r.size, &g);
	p.part = (uint8_t)dest;
	p.entry = pt->pending;
	p.fit_lo = p.entry - (ee->layout == SIEEEPROM_SG ? 0 : 2 * g.pad);
	p.data_field =
	        pt->pending_state == SIEEEPROM_WRITING
	                ? (uint32_t)(e[12] | e[13] << 8 | (uint32_t)e[14] << 16 | (uint32_t)e[15] << 24)
	                : pt->data_end;
	p.head_off = pt->base + p.data_field;
	p.head_len = g.head_len;
	p.head_units = g.head_units;
	p.tail_len = g.tail_len;
	bool writing = pt->pending_state == SIEEEPROM_WRITING;
	if (writing && ee->layout != SIEEEPROM_SG && p.head_units) {
		if (!ee->work)
			return SIEEEPROM_ERR_PARAM;
		for (uint32_t u = 0; u < p.head_units; u += UNIT)
			if ((ret = unit_state(ee, &p, u)) < 0)
				return ret == SIEEEPROM_ERR_DIRTY ? abandon_move(ee, v, dest) : ret;
	}
	return apply(ee, &p, writing ? 3 : 0);
}

int sieeeprom_repair(sieeeprom *ee) {
	uint32_t dups, id;
	int ret = sieeeprom_assess(ee, &dups, &id);

	if (ret != SIEEEPROM_ERR_REPAIR)
		return ret;
	struct rounding s = {ee, 0};
	for (unsigned i = 0; i < ee->nparts; i++) {
		const struct sieeeprom_part *pt = &ee->part[i];
		uint8_t w[4];
		if (pt->status == SIEEEPROM_PART_NONE)
			continue;
		uint32_t at = sieeeprom_header_at(ee, i) + 12;
		if ((ret = sieeeprom_rd(ee, at, w, 4)) < 0)
			return ret;
		if ((w[0] | w[1] << 8 | (uint32_t)w[2] << 16 | (uint32_t)w[3] << 24) != pt->header_state &&
		        (ret = state(ee, at, pt->header_state)) < 0)
			return ret;
	}
	sieeeprom_walk(ee, round_one, &s);
	if (s.ret < 0 || (ret = reopen(ee)) < 0)
		return s.ret < 0 ? s.ret : ret;
	sieeeprom_walk(ee, obsolete_later, &s);
	if (s.ret < 0 || (ret = reopen(ee)) < 0)
		return s.ret < 0 ? s.ret : ret;

	int v = -1;
	for (unsigned i = 0; i < ee->nparts; i++)
		if (ee->part[i].status == SIEEEPROM_PART_RECLAIMING)
			v = (int)i;
	for (unsigned i = 0; i < ee->nparts; i++) {
		const struct sieeeprom_part *pt = &ee->part[i];
		if (pt->pending == SIEEEPROM_NO_ENTRY)
			continue;
		ret = v >= 0 ? finish_move(ee, (unsigned)v, i)
		             : delete_pending(ee, pt->pending, pt->pending_state);
		if (ret < 0 || (ret = reopen(ee)) < 0)
			return ret;
	}
	if (v >= 0) {
		if (!ee->fl->erase)
			return SIEEEPROM_ERR_REPAIR;
		if ((ret = finish_reclaim(ee, (unsigned)v)) < 0)
			return ret;
	}
	if (ee->kind == SIEEEPROM_EEFULL) {
		uint32_t lo = 0xFFFF, hi = 0;
		for (unsigned i = 0; i < ee->nparts; i++)
			if (ee->part[i].status != SIEEEPROM_PART_NONE) {
				lo = ee->part[i].counter < lo ? ee->part[i].counter : lo;
				hi = ee->part[i].counter > hi ? ee->part[i].counter : hi;
			}
		for (unsigned i = 0; i < ee->nparts; i++) {
			if (ee->part[i].status != SIEEEPROM_PART_NONE)
				continue;
			if (!ee->fl->erase)
				return SIEEEPROM_ERR_REPAIR;
			if ((ret = erase_part(ee, i)) < 0 ||
			        (ret = format_header(ee, i, (uint16_t)((lo + hi) / 2))) < 0)
				return ret;
		}
		if ((ret = reopen(ee)) < 0)
			return ret;
	}
	return sieeeprom_assess(ee, &dups, &id);
}

int sieeeprom_write(sieeeprom *ee, uint32_t id, uint8_t version, const void *data, uint32_t len,
        bool allow_reclaim) {
	for (unsigned tries = 0; tries <= ee->nparts; tries++) {
		sieeeprom_plan p;
		int ret = sieeeprom_plan_write(ee, id, version, data, len, &p);
		if (ret == SIEEEPROM_ERR_RECLAIM && allow_reclaim && ee->fl->erase) {
			if ((ret = sieeeprom_reclaim(ee)) < 0)
				return ret;
			continue;
		}
		return ret < 0 ? ret : sieeeprom_apply(ee, &p);
	}
	return SIEEEPROM_ERR_NOSPC;
}

int sieeeprom_update(sieeeprom *ee, uint32_t id, uint32_t pos, const void *src, uint32_t len,
        bool allow_reclaim) {
	for (unsigned tries = 0; tries <= ee->nparts; tries++) {
		sieeeprom_plan p;
		int ret = sieeeprom_plan_update(ee, id, pos, src, len, &p);
		if (ret == SIEEEPROM_ERR_RECLAIM && allow_reclaim && ee->fl->erase) {
			if ((ret = sieeeprom_reclaim(ee)) < 0)
				return ret;
			continue;
		}
		if (ret == 1)
			return 0;
		return ret < 0 ? ret : sieeeprom_apply(ee, &p);
	}
	return SIEEEPROM_ERR_NOSPC;
}

int sieeeprom_format(
        const sieeeprom_flash *fl, enum sieeeprom_kind kind, enum sieeeprom_layout layout) {
	sieeeprom ee;
	int ret;

	memset(&ee, 0, sizeof(ee));
	ee.fl = fl;
	ee.kind = (uint8_t)kind;
	ee.layout = (uint8_t)layout;
	ee.part_size = layout == SIEEEPROM_SG ? SIEEEPROM_SG_PART : SIEEEPROM_NSG_PART;
	if (!fl || !fl->program || layout == SIEEEPROM_NONE || fl->size % ee.part_size ||
	        fl->size / ee.part_size > SIEEEPROM_MAX_PARTS)
		return SIEEEPROM_ERR_PARAM;
	ee.nparts = (uint8_t)(fl->size / ee.part_size);
	for (unsigned i = 0; i < ee.nparts; i++) {
		ee.part[i].base = i * ee.part_size;
		if (fl->erase && (ret = erase_part(&ee, i)) < 0)
			return ret;
		if ((ret = format_header(&ee, i, 0)) < 0)
			return ret;
	}
	return 0;
}

const char *sieeeprom_strerror(int err) {
	switch (err) {
		case SIEEEPROM_OK:
			return "ok";
		case SIEEEPROM_ERR_IO:
			return "flash error";
		case SIEEEPROM_ERR_NOTFOUND:
			return "not found";
		case SIEEEPROM_ERR_CORRUPT:
			return "corrupt";
		case SIEEEPROM_ERR_PARAM:
			return "bad parameter";
		case SIEEEPROM_ERR_NOSPC:
			return "no room";
		case SIEEEPROM_ERR_RECLAIM:
			return "no room without a reclaim";
		case SIEEEPROM_ERR_REPAIR:
			return "needs the mount's repairs";
		case SIEEEPROM_ERR_VERIFY:
			return "read back differs";
		case SIEEEPROM_ERR_DIRTY:
			return "not erased where it would write";
		case SIEEEPROM_ERR_RANGE:
			return "out of range";
	}
	return "unknown error";
}
