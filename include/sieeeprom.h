/* SPDX-License-Identifier: MIT */
/*
 * sieeeprom: the EEPROM of Siemens SGOLD, SGOLD2 and SGOLD2 ELKA phones (EELITE and EEFULL), read
 * and written as the stock firmware does (doc/format.md).
 *
 * No operating system, no allocation, no locks, no static state: every function works on the
 * caller's structures, and the flash is reached only through struct sieeeprom_flash. The read
 * path (sieeeprom.c) calls no library function either, so that it can run before a C library is
 * reachable; the write path is in sieeeprom_write.c.
 *
 * A region is one EEPROM area of whole partitions: one EELITE partition, or the EEFULL pair.
 * Offsets are bytes from the region's start.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SIEEEPROM_OK           0
#define SIEEEPROM_ERR_IO       (-1) /* a callback failed */
#define SIEEEPROM_ERR_NOTFOUND (-2) /* no partition, or no valid copy of the block */
#define SIEEEPROM_ERR_CORRUPT  (-3) /* something the stock's mount would stop on */
#define SIEEEPROM_ERR_PARAM    (-4)
#define SIEEEPROM_ERR_NOSPC    (-5)  /* no room, even after a reclaim */
#define SIEEEPROM_ERR_RECLAIM  (-6)  /* no room without a reclaim (sieeeprom_reclaim) */
#define SIEEEPROM_ERR_REPAIR   (-7)  /* a cut left states the stock repairs (sieeeprom_repair) */
#define SIEEEPROM_ERR_VERIFY   (-8)  /* the flash doesn't read back what was programmed */
#define SIEEEPROM_ERR_DIRTY    (-9)  /* bytes the write would program aren't erased */
#define SIEEEPROM_ERR_RANGE    (-10) /* outside the block, or larger than the buffer */

enum sieeeprom_kind {
	SIEEEPROM_EELITE = 0,
	SIEEEPROM_EEFULL = 1,
};

enum sieeeprom_layout {
	SIEEEPROM_NONE = 0,
	/* ELKA (EL71, E71, S68): 256 KiB partitions, the header in the last 32 bytes, 32-byte index
	 * slots from the top, small records inline under their entry, larger ones in 1 KiB units. */
	SIEEEPROM_NSG = 1,
	/* SGOLD and SGOLD2 (S65, S66, S75): 128 KiB partitions, the header in the first 16 bytes,
	 * 16-byte entries from the top, the data packed from the bottom. */
	SIEEEPROM_SG = 2,
};

#define SIEEEPROM_NSG_PART  0x40000u
#define SIEEEPROM_SG_PART   0x20000u
#define SIEEEPROM_MAX_PARTS 4u
#define SIEEEPROM_FULL_BASE 5000u /* EEFULL ids are stored less this */
#define SIEEEPROM_NO_ENTRY  0xFFFFFFFFu

/* Entry and header states (doc/format.md S2); every change clears bits. */
#define SIEEEPROM_FREE     0xFFFFFFFFu
#define SIEEEPROM_ALLOC    0xFFFFFFFCu
#define SIEEEPROM_WRITING  0xFFFFFFF0u
#define SIEEEPROM_VALID    0xFFFFFFC0u
#define SIEEEPROM_OBSOLETE 0xFFFFFF00u
#define SIEEEPROM_UNKNOWN  0u
/* Header states: formatted, and being reclaimed. */
#define SIEEEPROM_FORMATTED  SIEEEPROM_WRITING
#define SIEEEPROM_RECLAIMING SIEEEPROM_VALID

typedef struct sieeeprom_flash {
	void *ctx;
	uint32_t size; /* the region, whole partitions */
	/* The region mapped for reading, or NULL: then read() is used. */
	const uint8_t *map;
	int (*read)(void *ctx, uint32_t off, void *buf, uint32_t len);
	/* Only clears bits. off and len are even and a program never crosses a 1 KiB boundary; a
	 * program of 2 bytes is a state word in NSG (the stock's single-word program); in SG it can be
	 * a piece of data, and a state word is 4 bytes. 0 or negative. */
	int (*program)(void *ctx, uint32_t off, const void *src, uint32_t len);
	/* Erases [off, off + len): one whole partition. NULL: the library never erases. */
	int (*erase)(void *ctx, uint32_t off, uint32_t len);
} sieeeprom_flash;

enum sieeeprom_part_status {
	SIEEEPROM_PART_NONE = 0,       /* no header of the kind: unformatted */
	SIEEEPROM_PART_OK = 1,         /* formatted */
	SIEEEPROM_PART_RECLAIMING = 2, /* header state FFFFFFC0: a reclaim under way */
};

struct sieeeprom_part {
	uint32_t base;         /* region offset */
	uint8_t status;        /* enum sieeeprom_part_status */
	bool corrupt;          /* its index stops where the stock's mount would stop */
	uint16_t counter;      /* the header's erase counter */
	uint32_t header_state; /* rounded */
	uint32_t next;         /* partition offset of the next entry */
	uint32_t data_end;     /* partition offset where the data area's free space starts */
	uint32_t entries;
	uint32_t valid;   /* bytes the valid records take (entry, slots, data) */
	uint32_t used;    /* bytes all records take */
	uint32_t pending; /* region offset of an entry left allocated or writing, or NO_ENTRY */
	uint32_t pending_state;
	uint32_t stop; /* region offset of the entry the walk stopped on, when corrupt */
};

typedef struct sieeeprom {
	const sieeeprom_flash *fl;
	uint8_t kind;   /* enum sieeeprom_kind */
	uint8_t layout; /* enum sieeeprom_layout */
	uint8_t nparts;
	uint32_t part_size;
	struct sieeeprom_part part[SIEEEPROM_MAX_PARTS];
	/* What the stock's next mount would repair or stop on (sieeeprom_open): */
	uint32_t rounding; /* state words a cut left between two states */
	uint32_t pendings; /* entries left allocated or writing */
	bool corrupt;
	/* (sieeeprom_check) */
	uint32_t dups;   /* valid copies after the first of their id */
	uint32_t dup_id; /* the first such id */
	/* The writer's buffer of SIEEEPROM_WORK bytes, set by the caller after sieeeprom_open(): a
	 * data-area unit is programmed whole. Needed only to write, move or repair records that have
	 * a part in the data area. */
	uint8_t *work;
} sieeeprom;

#define SIEEEPROM_WORK 1024u

/* One entry and its record. */
typedef struct sieeeprom_rec {
	uint32_t entry; /* region offset of the entry */
	uint32_t state; /* rounded */
	uint32_t raw_state;
	uint32_t id; /* the block's id: EEFULL's with 5000 added */
	uint8_t aux; /* the id word's top byte: the version of an ELKA EELITE block */
	uint8_t part;
	uint32_t size;     /* the record's bytes */
	uint32_t head_off; /* region offset of the part in the data area */
	uint32_t head_len; /* bytes of the record there (0: none) */
	uint32_t tail_len; /* bytes of the record under the entry, its last bytes */
	/* The block in the record (sieeeprom_find): the data and its version. */
	uint32_t data_pos;
	uint32_t data_len;
	uint8_t version;
	bool extended; /* a version with bit 7: 5 more bytes of metadata (doc/format.md) */
} sieeeprom_rec;

/*
 * Reads the region's partitions of the kind and walks their indexes, writing nothing. Returns 0,
 * SIEEEPROM_ERR_NOTFOUND (no header of the kind in the region), SIEEEPROM_ERR_IO or
 * SIEEEPROM_ERR_PARAM. A partition whose index the stock would stop on is marked corrupt
 * (ee->corrupt, part[].corrupt) and read up to there.
 */
int sieeeprom_open(sieeeprom *ee, const sieeeprom_flash *fl, enum sieeeprom_kind kind);

/*
 * Every entry in the order of the stock's mount (partitions in region order, one being reclaimed
 * last; each from its top entry down: the oldest first). fn's non-zero return stops the walk and
 * is returned.
 */
int sieeeprom_walk(const sieeeprom *ee, int (*fn)(void *arg, const sieeeprom_rec *r), void *arg);

/* The copy of block id the stock keeps: the first valid one its mount finds. 0,
 * SIEEEPROM_ERR_NOTFOUND or SIEEEPROM_ERR_CORRUPT (a record too short for its metadata). */
int sieeeprom_find(const sieeeprom *ee, uint32_t id, sieeeprom_rec *r);

/* Bytes [pos, pos + len) of the block's data (sieeeprom_read) or of the whole record
 * (sieeeprom_read_record). SIEEEPROM_ERR_RANGE past the end. */
int sieeeprom_read(
        const sieeeprom *ee, const sieeeprom_rec *r, uint32_t pos, void *buf, uint32_t len);
int sieeeprom_read_record(
        const sieeeprom *ee, const sieeeprom_rec *r, uint32_t pos, void *buf, uint32_t len);

/* The block's data where it lies in the mapped region, or NULL when there is no map or it isn't
 * one run (inline bytes in more than one slot, or a head with an inline tail). */
const uint8_t *sieeeprom_flat(const sieeeprom *ee, const sieeeprom_rec *r);

/*
 * What the stock's next mount would do with the region, read only: counts later valid copies of
 * an id into ee->dups and ee->dup_id (the walk is quadratic in the entries). 0 when it would find
 * nothing to change, SIEEEPROM_ERR_REPAIR when it would repair something (sieeeprom_repair),
 * SIEEEPROM_ERR_CORRUPT when it would stop, except at an interrupted move whose two records
 * differ in size (0xa4): that gives SIEEEPROM_ERR_REPAIR too.
 */
int sieeeprom_check(sieeeprom *ee);

/* What a record of size bytes takes of a partition: its entry, its inline slots and its data
 * units (the stock's memman_get_entry_storage_size). */
uint32_t sieeeprom_storage(const sieeeprom *ee, uint32_t size);

/*
 * The mount's last check (doc/format.md M4): the partition with the most room must be able to
 * take the valid records of the one a reclaim would take next. True when it holds or doesn't
 * apply (EELITE, one partition). extra adds a record of that storage to partition part first
 * (SIEEEPROM_MAX_PARTS: none).
 */
bool sieeeprom_reclaimable(const sieeeprom *ee, unsigned part, uint32_t extra);

/* ---- Writing (sieeeprom_write.c) ---- */

/* A new copy of a block, planned on the region as it is (sieeeprom_plan_*), then programmed
 * (sieeeprom_apply). The ranges it programs: [fit_lo, entry + slot) of the index, [head_off,
 * head_off + head_units) of the data area (SG: [head_off, head_off + head_len) widened to even
 * offsets, the neighbour bytes programmed as they are), and the old copy's state word at
 * old_entry. */
typedef struct sieeeprom_plan {
	uint32_t id; /* the id as stored: EEFULL's less 5000, ELKA EELITE's with its version */
	uint32_t size;
	uint8_t part;
	uint32_t entry;
	uint32_t fit_lo;
	uint32_t head_off;
	uint32_t head_len;   /* record bytes in the data area */
	uint32_t head_units; /* bytes of whole 1 KiB units programmed there */
	uint32_t tail_len;
	uint32_t data_field; /* the entry's +12: the data area offset in the partition */
	uint32_t old_entry;  /* SIEEEPROM_NO_ENTRY for a new block */
	/* The record's bytes: prefix, then data (or the old record patched), then suffix. */
	uint8_t prefix[6];
	uint8_t prefix_len;
	uint8_t suffix[1];
	uint8_t suffix_len;
	const uint8_t *data;
	uint32_t data_len;
	/* update: the old record with [patch_pos, + data_len) replaced by data */
	bool patch;
	uint32_t patch_pos;
	sieeeprom_rec old;
} sieeeprom_plan;

/*
 * A whole block: version and len bytes of data (EEFULL: the version byte first; ELKA EELITE: the
 * version in the entry; SG EELITE: the version byte last). The block's copy now, if any, becomes
 * obsolete when the new one is valid. 0, SIEEEPROM_ERR_RECLAIM, SIEEEPROM_ERR_NOSPC,
 * SIEEEPROM_ERR_REPAIR, SIEEEPROM_ERR_CORRUPT, SIEEEPROM_ERR_DIRTY or SIEEEPROM_ERR_PARAM.
 */
int sieeeprom_plan_write(const sieeeprom *ee, uint32_t id, uint8_t version, const void *data,
        uint32_t len, sieeeprom_plan *p);

/* len bytes at pos of block id's data, the rest of the block as it is. As plan_write, and 1
 * when the block holds those bytes already (nothing to write), SIEEEPROM_ERR_NOTFOUND,
 * SIEEEPROM_ERR_RANGE; SIEEEPROM_ERR_PARAM also for a record with extended set (doc/format.md S6).
 * src must stay valid until sieeeprom_apply(). */
int sieeeprom_plan_update(const sieeeprom *ee, uint32_t id, uint32_t pos, const void *src,
        uint32_t len, sieeeprom_plan *p);

/*
 * Programs a plan in the stock's order (doc/format.md W1): the entry allocated, its fields,
 * writing, the data, valid, then the old copy obsolete; reads the record back and opens the
 * region again (ee is updated). A cut at any point leaves what the stock's mount resolves.
 * 0, SIEEEPROM_ERR_PARAM (NSG data units without a work buffer), SIEEEPROM_ERR_DIRTY (a torn data
 * unit), SIEEEPROM_ERR_IO (stopped there) or SIEEEPROM_ERR_VERIFY.
 */
int sieeeprom_apply(sieeeprom *ee, const sieeeprom_plan *p);

/* Block id's valid copy made obsolete (the stock's delete). 0 or an error. */
int sieeeprom_delete(sieeeprom *ee, uint32_t id);

/*
 * One reclaim of an EEFULL partition (doc/format.md R1-R4): the one the stock would take; its
 * valid records moved to the others in the stock's order, then erased and formatted with its
 * erase counter one higher. Needs fl->erase. A cut leaves what sieeeprom_repair() finishes.
 */
int sieeeprom_reclaim(sieeeprom *ee);

/*
 * The repairs the stock's mount makes (doc/format.md M1-M3): state words a cut left between two
 * states rounded, the entry a cut left allocated or writing deleted (or, in a reclaim, its move
 * finished), later valid copies of an id made obsolete, an interrupted reclaim finished and a
 * partition without a valid header formatted (these two need fl->erase). Nothing when there is
 * nothing to repair. 0 or an error.
 */
int sieeeprom_repair(sieeeprom *ee);

/* The convenience: plan, reclaim when allowed and needed (allow_reclaim and fl->erase), apply. */
int sieeeprom_write(sieeeprom *ee, uint32_t id, uint8_t version, const void *data, uint32_t len,
        bool allow_reclaim);
int sieeeprom_update(sieeeprom *ee, uint32_t id, uint32_t pos, const void *src, uint32_t len,
        bool allow_reclaim);

/* Formats a region of erased (or erasable) partitions empty: a header with counter 0 each. */
int sieeeprom_format(
        const sieeeprom_flash *fl, enum sieeeprom_kind kind, enum sieeeprom_layout layout);

const char *sieeeprom_strerror(int err);

#ifdef __cplusplus
}
#endif
