/* SPDX-License-Identifier: MIT */
/*
 * sieeeprom: a fullflash's EELITE or EEFULL, listed, read, checked, and written into a copy.
 *
 *   sieeeprom list   FILE OFFSET SIZE lite|full
 *   sieeeprom get    FILE OFFSET SIZE lite|full ID [--raw]
 *   sieeeprom check  FILE OFFSET SIZE lite|full
 *   sieeeprom write  FILE OFFSET SIZE lite|full ID VERSION HEX --out COPY [--reclaim]
 *   sieeeprom update FILE OFFSET SIZE lite|full ID POS HEX --out COPY [--reclaim]
 *   sieeeprom repair FILE OFFSET SIZE lite|full --out COPY
 *   sieeeprom reclaim FILE OFFSET SIZE full --out COPY
 *
 * FILE is a fullflash, or - for the region alone on stdin. OFFSET and SIZE are hex; an address
 * from A0000000 is taken as its offset. FILE is never written: the writers copy it to COPY and
 * change the copy. get prints "version V size N", " extended" for a version with metadata, and
 * " at OFFSET" when the data is one run (its offset in FILE), then the data in hex; with --raw
 * the data alone. check exits 0 when the stock's mount would find nothing to do, 3 when it would repair
 * something, 4 when it would stop.
 */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sieeeprom.h"

static uint8_t *image;
static size_t image_len;
static uint32_t region_off;

static int r_read(void *ctx, uint32_t off, void *buf, uint32_t len) {
	(void)ctx;
	memcpy(buf, image + region_off + off, len);
	return 0;
}

static int r_program(void *ctx, uint32_t off, const void *src, uint32_t len) {
	const uint8_t *s = src;
	(void)ctx;
	for (uint32_t i = 0; i < len; i++)
		image[region_off + off + i] &= s[i];
	return 0;
}

static int r_erase(void *ctx, uint32_t off, uint32_t len) {
	(void)ctx;
	memset(image + region_off + off, 0xFF, len);
	return 0;
}

static int usage(void) {
	fprintf(stderr, "usage: sieeeprom list|get|check|write|update|repair|reclaim FILE OFFSET SIZE "
	                "lite|full [ARGS] (see tools/sieeeprom.c)\n");
	return 2;
}

static uint32_t hex(const char *s) {
	unsigned long v = strtoul(s, NULL, 16);
	return (uint32_t)(v >= 0xA0000000ul ? v - 0xA0000000ul : v);
}

static uint8_t *read_all(const char *path, size_t *len) {
	FILE *f = strcmp(path, "-") ? fopen(path, "rb") : stdin;
	size_t cap = 1 << 20, n = 0;
	uint8_t *buf = malloc(cap);

	if (!f)
		return NULL;
	for (size_t got; (got = fread(buf + n, 1, cap - n, f)) > 0;) {
		n += got;
		if (n == cap)
			buf = realloc(buf, cap *= 2);
	}
	if (f != stdin)
		fclose(f);
	*len = n;
	return buf;
}

static size_t unhex(const char *s, uint8_t *out, size_t max) {
	size_t n = 0;
	while (s[0] && s[1] && n < max) {
		char b[3] = {s[0], s[1], 0};
		out[n++] = (uint8_t)strtoul(b, NULL, 16);
		s += 2;
	}
	return n;
}

static const char *state_name(uint32_t st) {
	switch (st) {
		case SIEEEPROM_ALLOC:
			return "allocated";
		case SIEEEPROM_WRITING:
			return "writing";
		case SIEEEPROM_VALID:
			return "valid";
		case SIEEEPROM_OBSOLETE:
			return "obsolete";
	}
	return "?";
}

static int list_one(void *arg, const sieeeprom_rec *r) {
	const sieeeprom *ee = arg;
	printf("%08X %-9s id %-6u aux %02X size %-6u", region_off + r->entry, state_name(r->state),
	        r->id, r->aux, r->size);
	if (r->head_len)
		printf(" data %08X+%u", region_off + r->head_off, r->head_len);
	if (r->tail_len)
		printf(" inline %u", r->tail_len);
	if (r->state == SIEEEPROM_VALID) {
		sieeeprom_rec f;
		if (sieeeprom_find(ee, r->id, &f) == 0 && f.entry == r->entry)
			printf(" version %u", f.version);
	}
	printf("\n");
	return 0;
}

static int report(sieeeprom *ee) {
	int ret = sieeeprom_check(ee);

	for (unsigned i = 0; i < ee->nparts; i++) {
		const struct sieeeprom_part *pt = &ee->part[i];
		static const char *st[] = {"none", "formatted", "reclaiming"};
		printf("partition %u at %08X: %s", i, region_off + pt->base, st[pt->status]);
		if (pt->status != SIEEEPROM_PART_NONE)
			printf(", counter %u, %u entries, next %05X, data end %05X, free %u, valid %u, used "
			       "%u%s",
			        pt->counter, pt->entries, pt->next, pt->data_end,
			        pt->next > pt->data_end ? pt->next - pt->data_end : 0, pt->valid, pt->used,
			        pt->corrupt ? ", CORRUPT" : "");
		if (pt->pending != SIEEEPROM_NO_ENTRY)
			printf(", %s entry at %08X", state_name(pt->pending_state), region_off + pt->pending);
		printf("\n");
	}
	printf("%s: %u later copies%s, %u states between two, %u unfinished entries\n",
	        sieeeprom_strerror(ret), ee->dups, "", ee->rounding, ee->pendings);
	return ret == 0 ? 0 : ret == SIEEEPROM_ERR_REPAIR ? 3 : 4;
}

int main(int argc, char **argv) {
	if (argc < 6)
		return usage();
	const char *cmd = argv[1], *path = argv[2], *out = NULL;
	bool reclaim = false, raw = false;
	int nargs = 0;
	char *args[8];

	for (int i = 6; i < argc; i++) {
		if (!strcmp(argv[i], "--out") && i + 1 < argc)
			out = argv[++i];
		else if (!strcmp(argv[i], "--reclaim"))
			reclaim = true;
		else if (!strcmp(argv[i], "--raw"))
			raw = true;
		else if (nargs < 8)
			args[nargs++] = argv[i];
	}
	image = read_all(path, &image_len);
	if (!image) {
		perror(path);
		return 2;
	}
	region_off = strcmp(path, "-") ? hex(argv[3]) : 0;
	uint32_t size = hex(argv[4]);
	if (region_off > image_len || size > image_len - region_off) {
		fprintf(stderr, "%s: the region %X+%X is outside the file\n", path, region_off, size);
		return 2;
	}
	enum sieeeprom_kind kind = !strcmp(argv[5], "full") ? SIEEEPROM_EEFULL : SIEEEPROM_EELITE;
	bool writes = !strcmp(cmd, "write") || !strcmp(cmd, "update") || !strcmp(cmd, "repair") ||
	              !strcmp(cmd, "reclaim");
	sieeeprom_flash fl = {NULL, size, image + region_off, r_read, r_program, writes ? r_erase : NULL};
	sieeeprom ee;
	static uint8_t work[SIEEEPROM_WORK];
	int ret = sieeeprom_open(&ee, &fl, kind);
	ee.work = work;

	if (ret < 0) {
		fprintf(stderr, "%s: %s\n", path, sieeeprom_strerror(ret));
		return 1;
	}
	if (!strcmp(cmd, "list")) {
		sieeeprom_walk(&ee, list_one, &ee);
		return 0;
	}
	if (!strcmp(cmd, "check"))
		return report(&ee);
	if (!strcmp(cmd, "get") && nargs == 1) {
		sieeeprom_rec r;
		if ((ret = sieeeprom_find(&ee, (uint32_t)strtoul(args[0], NULL, 0), &r)) < 0) {
			fprintf(stderr, "%s: %s\n", args[0], sieeeprom_strerror(ret));
			return 1;
		}
		uint8_t *buf = malloc(r.data_len + 1);
		if ((ret = sieeeprom_read(&ee, &r, 0, buf, r.data_len)) < 0) {
			fprintf(stderr, "%s: %s\n", args[0], sieeeprom_strerror(ret));
			return 1;
		}
		if (raw) {
			fwrite(buf, 1, r.data_len, stdout);
		} else {
			const uint8_t *flat = sieeeprom_flat(&ee, &r);
			printf("version %u size %u%s", r.version, r.data_len, r.extended ? " extended" : "");
			if (flat)
				printf(" at %X", (unsigned)(flat - image));
			printf("\n");
			for (uint32_t i = 0; i < r.data_len; i++)
				printf("%02x%s", buf[i], i % 32 == 31 || i + 1 == r.data_len ? "\n" : "");
		}
		free(buf);
		return 0;
	}
	if (!writes || !out)
		return usage();
	char a[PATH_MAX], b[PATH_MAX];
	if (strcmp(path, "-") && realpath(path, a) && realpath(out, b) && !strcmp(a, b)) {
		fprintf(stderr, "%s: the writers change a copy, never the file itself\n", out);
		return 2;
	}
	static uint8_t data[0x20000];
	if (!strcmp(cmd, "write") && nargs == 3) {
		size_t n = unhex(args[2], data, sizeof(data));
		ret = sieeeprom_write(&ee, (uint32_t)strtoul(args[0], NULL, 0),
		        (uint8_t)strtoul(args[1], NULL, 0), data, (uint32_t)n, reclaim);
	} else if (!strcmp(cmd, "update") && nargs == 3) {
		size_t n = unhex(args[2], data, sizeof(data));
		ret = sieeeprom_update(&ee, (uint32_t)strtoul(args[0], NULL, 0),
		        (uint32_t)strtoul(args[1], NULL, 0), data, (uint32_t)n, reclaim);
	} else if (!strcmp(cmd, "repair") && nargs == 0) {
		ret = sieeeprom_repair(&ee);
	} else if (!strcmp(cmd, "reclaim") && nargs == 0) {
		ret = sieeeprom_reclaim(&ee);
	} else {
		return usage();
	}
	if (ret < 0) {
		fprintf(stderr, "%s: %s\n", cmd, sieeeprom_strerror(ret));
		return 1;
	}
	FILE *f = fopen(out, "wb");
	if (!f || fwrite(image, 1, image_len, f) != image_len || fclose(f)) {
		perror(out);
		return 2;
	}
	return report(&ee);
}
