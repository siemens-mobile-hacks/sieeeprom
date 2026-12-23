/* SPDX-License-Identifier: MIT */
/* Shared by the read path (sieeeprom.c) and the write path (sieeeprom_write.c). */
#pragma once

#include "sieeeprom.h"

#define NSG_HEADER 32u
#define NSG_SLOT   32u
#define SG_HEADER  16u
#define SG_ENTRY   16u
#define SG_BUFFER  64u    /* SG data is programmed in pieces within these (the stock's buffers) */
#define HALF       16u    /* the A half of an NSG slot */
#define UNIT       1024u  /* the data area's allocation unit (2^10, the geometry at A08BA1AC) */
#define FULL_TAIL  0x200u /* EEFULL: a remainder up to this stays inline (1 KiB / 2) */
#define LITE_TAIL  16u    /* ELKA EELITE: records up to 16 bytes are inline (2^4) */
#define STATE_MASK 0xAAAAAAAAu

/* Where a record of a given size lies (doc/format.md S4, S5). */
struct geom {
	uint32_t head_len;   /* record bytes in the data area */
	uint32_t head_units; /* bytes the data area gives it */
	uint32_t tail_len;   /* record bytes inline (NSG) */
	uint32_t pad;        /* index bytes for the inline part: 16 per slot (NSG) */
};

void sieeeprom_geom(const sieeeprom *ee, uint32_t size, struct geom *g);
uint32_t sieeeprom_round(uint32_t raw);
/* Region offset of the header's first byte and of its state word. */
uint32_t sieeeprom_header_at(const sieeeprom *ee, unsigned part);
/* Region offset of inline byte j (0 is the first) of a tail of n bytes under the entry. */
uint32_t sieeeprom_tail_at(uint32_t entry, uint32_t n, uint32_t j);
int sieeeprom_rd(const sieeeprom *ee, uint32_t off, void *buf, uint32_t len);
/* Every entry of one partition, top down. */
int sieeeprom_walk_part(const sieeeprom *ee, unsigned part,
        int (*fn)(void *arg, const sieeeprom_rec *r), void *arg);
/* The partitions in the mount's order: the one being reclaimed last. */
void sieeeprom_order(const sieeeprom *ee, uint8_t order[SIEEEPROM_MAX_PARTS]);
void sieeeprom_payload(
        const sieeeprom *ee, sieeeprom_rec *r, const uint8_t *first, const uint8_t *last);
/* Whether a valid copy of r's id comes before it in the mount's order. */
bool sieeeprom_has_earlier(const sieeeprom *ee, const sieeeprom_rec *r);
/* The partition a reclaim takes next, with a record of extra bytes accounted to part first; the
 * one with the most room in *best. -1 when there is none. */
int sieeeprom_victim(const sieeeprom *ee, unsigned part, uint32_t extra, int *best);
/* sieeeprom_check() on a const handle: the later copies into *dups and *dup_id. */
int sieeeprom_assess(const sieeeprom *ee, uint32_t *dups, uint32_t *dup_id);
