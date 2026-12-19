/* SPDX-License-Identifier: MIT */
#include <stdlib.h>
#include <string.h>

#include "nor_sim.h"

static uint32_t rnd(struct nor *n) {
	n->rng = n->rng * 1103515245u + 12345u;
	return n->rng >> 8;
}

static void violate(struct nor *n, const char *what) {
	n->violations++;
	if (!n->violation)
		n->violation = what;
}

/* Whether the operation runs: false after the cut; the one at the cut is torn (*torn). */
static bool step(struct nor *n, bool *torn) {
	*torn = false;
	if (n->cut)
		return false;
	if (n->cut_after == 0) {
		n->cut = true;
		*torn = true;
		return true;
	}
	if (n->cut_after > 0)
		n->cut_after--;
	return true;
}

static int nread(void *ctx, uint32_t off, void *buf, uint32_t len) {
	struct nor *n = ctx;

	if (off > n->fl.size || len > n->fl.size - off)
		return -1;
	memcpy(buf, n->mem + off, len);
	return 0;
}

static void check_elka(struct nor *n, uint32_t off, uint32_t len) {
	uint32_t u = off / 1024;

	if (len == 1024 && off % 1024 == 0) {
		if (n->unit_mode[u])
			violate(n, "whole-unit program into a unit already programmed");
		n->unit_mode[u] = 2;
		return;
	}
	if (off % 32 + len > 16)
		violate(n, "program outside one A half");
	if (n->unit_mode[u] == 2)
		violate(n, "A-half program into a unit in object mode");
	n->unit_mode[u] = 1;
}

static int nprogram(void *ctx, uint32_t off, const void *src, uint32_t len) {
	struct nor *n = ctx;
	const uint8_t *s = src;
	bool torn;

	if (off > n->fl.size || len > n->fl.size - off || (off | len) & 1u ||
	        off / 1024 != (off + len - 1) / 1024) {
		violate(n, "program parameters");
		return -1;
	}
	if (!step(n, &torn))
		return -1;
	n->programs++;
	if (n->log)
		n->log(n->log_arg, 'P', off, s, len);
	if (n->elka)
		check_elka(n, off, len);
	for (uint32_t i = 0; i < len; i++) {
		uint8_t old = n->mem[off + i], want = s[i];
		if (want & ~old)
			n->set_bits++;
		uint8_t now = old & want;
		if (torn)
			now = old & (want | (uint8_t)rnd(n));
		n->mem[off + i] = now;
	}
	return torn ? -1 : 0;
}

static int nerase(void *ctx, uint32_t off, uint32_t len) {
	struct nor *n = ctx;
	bool torn;

	if (off > n->fl.size || len > n->fl.size - off) {
		violate(n, "erase parameters");
		return -1;
	}
	if (!step(n, &torn))
		return -1;
	n->erases++;
	if (n->log)
		n->log(n->log_arg, 'E', off, NULL, len);
	for (uint32_t i = 0; i < len; i++)
		if (!torn || rnd(n) & 1)
			n->mem[off + i] = 0xFF;
	memset(n->unit_mode + off / 1024, 0, len / 1024);
	return torn ? -1 : 0;
}

void nor_init(struct nor *n, uint32_t size, bool elka, bool mapped) {
	memset(n, 0, sizeof(*n));
	n->mem = malloc(size);
	n->unit_mode = calloc(size / 1024 + 1, 1);
	memset(n->mem, 0xFF, size);
	n->elka = elka;
	n->cut_after = -1;
	n->rng = 1;
	n->fl.ctx = n;
	n->fl.size = size;
	n->fl.map = mapped ? n->mem : NULL;
	n->fl.read = nread;
	n->fl.program = nprogram;
	n->fl.erase = nerase;
}

void nor_free(struct nor *n) {
	free(n->mem);
	free(n->unit_mode);
}

void nor_load(struct nor *n, const void *data, uint32_t len) {
	memcpy(n->mem, data, len);
	/* A loaded image's units are taken as they look: written whole if anything differs from FF
	 * outside A halves. */
	for (uint32_t u = 0; u < len / 1024; u++) {
		const uint8_t *p = n->mem + u * 1024;
		uint8_t mode = 0;
		for (uint32_t i = 0; i < 1024; i++)
			if (p[i] != 0xFF)
				mode = i % 32 >= 16 ? 2 : (mode ? mode : 1);
		n->unit_mode[u] = mode;
	}
}

void nor_cut_after(struct nor *n, long ops, uint32_t seed) {
	n->cut_after = ops;
	n->cut = false;
	n->rng = seed ? seed : 1;
}

void nor_power_on(struct nor *n) {
	n->cut = false;
	n->cut_after = -1;
}
