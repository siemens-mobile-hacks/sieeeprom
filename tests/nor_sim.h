/* SPDX-License-Identifier: MIT */
/*
 * A NOR flash for the tests, with power cuts.
 *
 * A program only clears bits (a 1 over a 0 stays 0 and is counted). With the ELKA rule (NSG
 * regions, the EL71 family's 1 KiB program regions, FW89 doc/hw/nor-flash.md fact 16) a program
 * lies inside one A half (bytes 0-15 of a 32-byte segment), or is one whole aligned 1 KiB unit,
 * once: a unit taken by A-half programs takes no whole-unit program and the other way round.
 * A cut stops the flash after a given number of operations: the operation in progress is torn
 * (each byte of a program old, new or between; an erase leaves old and erased bytes mixed) and
 * every later one fails until nor_power_on().
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "sieeeprom.h"

struct nor {
	sieeeprom_flash fl;
	uint8_t *mem;
	uint8_t *unit_mode; /* per 1 KiB: 0 untouched, 1 A halves, 2 whole */
	bool elka;
	long cut_after; /* operations before the cut, -1: none */
	bool cut;
	uint32_t rng;
	unsigned long programs, erases, set_bits, violations;
	const char *violation;
	/* The operation log: what was programmed where, for the order tests. */
	void (*log)(void *arg, char op, uint32_t off, const uint8_t *src, uint32_t len);
	void *log_arg;
};

void nor_init(struct nor *n, uint32_t size, bool elka, bool mapped);
void nor_free(struct nor *n);
void nor_load(struct nor *n, const void *data, uint32_t len);
void nor_cut_after(struct nor *n, long ops, uint32_t seed);
void nor_power_on(struct nor *n);
