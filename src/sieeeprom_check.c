/* SPDX-License-Identifier: MIT */
/* What the stock's mount would repair or stop on, read only (doc/format.md M1-M4). */
#include "sieeeprom_internal.h"

struct later {
	const sieeeprom *ee;
	uint32_t id, entry;
	bool seen, found;
};

/* Whether a valid copy of id comes before entry in the mount's order. */
static int earlier(void *arg, const sieeeprom_rec *r) {
	struct later *l = arg;

	if (r->entry == l->entry)
		return 1;
	if (r->state == SIEEEPROM_VALID && r->id == l->id) {
		l->found = true;
		return 1;
	}
	return 0;
}

bool sieeeprom_has_earlier(const sieeeprom *ee, const sieeeprom_rec *r) {
	struct later l = {ee, r->id, r->entry, false, false};

	sieeeprom_walk(ee, earlier, &l);
	return l.found;
}

struct dups {
	const sieeeprom *ee;
	uint32_t n, id, in_reclaim;
};

/* Later copies in the partition being reclaimed are its moves' old copies: deleted, no error. */
static int dup(void *arg, const sieeeprom_rec *r) {
	struct dups *d = arg;

	if (r->state != SIEEEPROM_VALID || !sieeeprom_has_earlier(d->ee, r))
		return 0;
	if (d->ee->part[r->part].status == SIEEEPROM_PART_RECLAIMING) {
		d->in_reclaim++;
		return 0;
	}
	if (!d->n++)
		d->id = r->id;
	return 0;
}

int sieeeprom_assess(const sieeeprom *ee, uint32_t *dups, uint32_t *dup_id) {
	struct dups d = {ee, 0, 0, 0};
	unsigned reclaiming = 0, formatted = 0;
	bool pending_in_reclaim = false;

	sieeeprom_walk(ee, dup, &d);
	*dups = d.n + d.in_reclaim;
	*dup_id = d.id;
	for (unsigned i = 0; i < ee->nparts; i++) {
		const struct sieeeprom_part *pt = &ee->part[i];
		reclaiming += pt->status == SIEEEPROM_PART_RECLAIMING;
		formatted += pt->status != SIEEEPROM_PART_NONE;
		pending_in_reclaim |=
		        pt->status == SIEEEPROM_PART_RECLAIMING && pt->pending != SIEEEPROM_NO_ENTRY;
	}
	/* Two later copies in one mount, or one while a partition is being reclaimed: 0xb2, 0xb3
	 * (A05737A4-A05737D4); an unfinished entry in the partition being reclaimed: 0xb4. */
	if (ee->corrupt || d.n > 1 || (d.n && reclaiming) || pending_in_reclaim)
		return SIEEEPROM_ERR_CORRUPT;
	if (!reclaiming && !sieeeprom_reclaimable(ee, SIEEEPROM_MAX_PARTS, 0))
		return SIEEEPROM_ERR_CORRUPT;
	bool unformatted = ee->kind == SIEEEPROM_EEFULL && formatted < ee->nparts;
	if (*dups || ee->rounding || ee->pendings || reclaiming || unformatted)
		return SIEEEPROM_ERR_REPAIR;
	return 0;
}

int sieeeprom_check(sieeeprom *ee) {
	return sieeeprom_assess(ee, &ee->dups, &ee->dup_id);
}

struct room {
	uint32_t free, valid;
	bool dead, ok;
};

static void rooms(
        const sieeeprom *ee, unsigned part, uint32_t extra, struct room r[SIEEEPROM_MAX_PARTS]) {
	for (unsigned i = 0; i < ee->nparts; i++) {
		const struct sieeeprom_part *pt = &ee->part[i];
		r[i].ok = pt->status == SIEEEPROM_PART_OK;
		r[i].free = pt->next > pt->data_end ? pt->next - pt->data_end : 0;
		r[i].valid = pt->valid;
		r[i].dead = pt->used != pt->valid;
		if (i == part) {
			r[i].free = r[i].free > extra ? r[i].free - extra : 0;
			r[i].valid += extra;
		}
	}
}

/*
 * The partition with the most room (the first of equal ones) and the one a reclaim would take
 * next (FFS_RecalculateBlockStatistics, A05789C8; doc/format.md M4): of the partitions with
 * dead space, the one whose valid records take least, else the one with the most room; the one
 * with the most room only when it holds nothing valid. -1 when there is none.
 */
int sieeeprom_victim(const sieeeprom *ee, unsigned part, uint32_t extra, int *best_out) {
	struct room r[SIEEEPROM_MAX_PARTS];
	int best = -1, victim = -1;

	rooms(ee, part, extra, r);
	for (unsigned i = 0; i < ee->nparts; i++)
		if (r[i].ok && (best < 0 || r[i].free > r[best].free))
			best = (int)i;
	for (int pass = 0; pass < 2 && victim < 0; pass++)
		for (unsigned i = 0; i < ee->nparts; i++) {
			if (!r[i].ok || ((int)i == best && r[i].valid) || (pass == 0 && !r[i].dead))
				continue;
			if (victim < 0 ||
			        (pass == 0 ? r[i].valid < r[victim].valid : r[i].free > r[victim].free))
				victim = (int)i;
		}
	if (best_out)
		*best_out = best;
	return victim;
}

bool sieeeprom_reclaimable(const sieeeprom *ee, unsigned part, uint32_t extra) {
	struct room r[SIEEEPROM_MAX_PARTS];
	int best;

	if (ee->kind != SIEEEPROM_EEFULL)
		return true;
	for (unsigned i = 0; i < ee->nparts; i++)
		if (ee->part[i].status == SIEEEPROM_PART_RECLAIMING)
			return true;
	int victim = sieeeprom_victim(ee, part, extra, &best);
	if (victim < 0 || best < 0)
		return true;
	rooms(ee, part, extra, r);
	return r[best].free >= r[victim].valid;
}
