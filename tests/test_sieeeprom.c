/* SPDX-License-Identifier: MIT */
/*
 * Host tests on synthetic partitions (tests/nor_sim.c); no stock bytes. With
 * SIEEEPROM_DUMPS="file@offset@size@lite|full,..." (hex offset and size) also on the regions of
 * the user's own fullflashes, read into memory: never written back.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nor_sim.h"
#include "sieeeprom.h"
#include "../src/sieeeprom_internal.h"

static int failures, checks;

#define CHECK(c)        check_((c), #c, __FILE__, __LINE__)
#define CHECK_INT(a, b) check_int_((long)(a), (long)(b), #a, __FILE__, __LINE__)

static void check_(bool ok, const char *what, const char *file, int line) {
	checks++;
	if (!ok) {
		failures++;
		fprintf(stderr, "%s:%d: FAIL %s\n", file, line, what);
	}
}

static void check_int_(long a, long b, const char *what, const char *file, int line) {
	checks++;
	if (a != b) {
		failures++;
		fprintf(stderr, "%s:%d: FAIL %s: %ld, want %ld\n", file, line, what, a, b);
	}
}

struct env {
	struct nor n;
	sieeeprom ee;
	uint8_t work[SIEEEPROM_WORK];
	enum sieeeprom_kind kind;
	enum sieeeprom_layout layout;
};

static int reopen(struct env *e) {
	int ret = sieeeprom_open(&e->ee, &e->n.fl, e->kind);
	e->ee.work = e->work;
	return ret;
}

static void make(struct env *e, enum sieeeprom_kind kind, enum sieeeprom_layout layout,
        unsigned parts, bool mapped) {
	uint32_t ps = layout == SIEEEPROM_SG ? SIEEEPROM_SG_PART : SIEEEPROM_NSG_PART;
	e->kind = kind;
	e->layout = layout;
	nor_init(&e->n, ps * parts, layout == SIEEEPROM_NSG, mapped);
	CHECK_INT(sieeeprom_format(&e->n.fl, kind, layout), 0);
	CHECK_INT(reopen(e), 0);
	CHECK_INT(e->ee.layout, layout);
}

static void fill_pattern(uint8_t *b, uint32_t n, uint32_t seed) {
	for (uint32_t i = 0; i < n; i++)
		b[i] = (uint8_t)(seed * 31u + i * 7u + (i >> 8));
}

/* Block id reads back as version and n bytes of data. */
static bool reads(struct env *e, uint32_t id, uint8_t version, const uint8_t *want, uint32_t n) {
	sieeeprom_rec r;
	static uint8_t buf[0x10000];

	if (sieeeprom_find(&e->ee, id, &r) != 0 || r.version != version || r.data_len != n)
		return false;
	if (sieeeprom_read(&e->ee, &r, 0, buf, n) != 0)
		return false;
	return memcmp(buf, want, n) == 0;
}

static const uint32_t full_sizes[] = {1, 15, 16, 20, 31, 33, 100, 511, 512, 1023, 1024, 1043, 1535,
        1536, 2047, 2334, 3309, 4096, 16385};
static const uint32_t lite_sizes[] = {1, 4, 8, 15, 16, 17, 100, 1023, 1024, 1030, 3000};

static void test_write_read(enum sieeeprom_kind kind, enum sieeeprom_layout layout) {
	struct env e;
	static uint8_t data[20000];
	const uint32_t *sizes = kind == SIEEEPROM_EEFULL ? full_sizes : lite_sizes;
	unsigned n = kind == SIEEEPROM_EEFULL ? sizeof(full_sizes) / 4 : sizeof(lite_sizes) / 4;
	uint32_t base = kind == SIEEEPROM_EEFULL ? 5000 : 0;

	make(&e, kind, layout, kind == SIEEEPROM_EEFULL ? 2 : 1, true);
	for (unsigned i = 0; i < n; i++) {
		uint32_t len = sizes[i] - (kind == SIEEEPROM_EEFULL || layout == SIEEEPROM_SG);
		fill_pattern(data, len, i);
		int ret = sieeeprom_write(&e.ee, base + 10 + i, (uint8_t)i, data, len, false);
		if (len == 0 && kind == SIEEEPROM_EELITE && layout == SIEEEPROM_NSG) {
			CHECK_INT(ret, SIEEEPROM_ERR_PARAM);
			continue;
		}
		CHECK_INT(ret, 0);
	}
	for (unsigned i = 0; i < n; i++) {
		uint32_t len = sizes[i] - (kind == SIEEEPROM_EEFULL || layout == SIEEEPROM_SG);
		if (len == 0 && kind == SIEEEPROM_EELITE && layout == SIEEEPROM_NSG)
			continue;
		fill_pattern(data, len, i);
		CHECK(reads(&e, base + 10 + i, (uint8_t)i, data, len));
	}
	/* The same through read() instead of the map. */
	e.n.fl.map = NULL;
	CHECK_INT(reopen(&e), 0);
	uint32_t len3 = sizes[3] - (kind == SIEEEPROM_EEFULL || layout == SIEEEPROM_SG);
	fill_pattern(data, len3, 3);
	CHECK(reads(&e, base + 13, 3, data, len3));
	CHECK_INT(sieeeprom_check(&e.ee), 0);
	CHECK_INT(e.n.violations, 0);
	CHECK_INT(e.n.set_bits, 0);
	if (e.n.violation)
		fprintf(stderr, "violation: %s\n", e.n.violation);
	nor_free(&e.n);
}

static void put32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/* An external EEFULL record with an inline tail, laid out by hand as doc/format.md S5 says:
 * 1044 bytes, 1024 in the data area at 0, the last 20 under the entry, 16 in the slot under it
 * and the first 4 right-aligned in the slot under that. FW89's reader read them all from 0. */
static void test_external_tail(void) {
	struct env e;
	uint8_t rec[1044];
	const uint32_t P = SIEEEPROM_NSG_PART, at = P - 64;

	make(&e, SIEEEPROM_EEFULL, SIEEEPROM_NSG, 2, true);
	fill_pattern(rec, sizeof(rec), 9);
	rec[0] = 3; /* the version */
	uint8_t *p = e.n.mem;
	put32(p + at, SIEEEPROM_VALID);
	put32(p + at + 4, 5168 - 5000);
	put32(p + at + 8, sizeof(rec));
	put32(p + at + 12, 0);
	memcpy(p, rec, 1024);
	memcpy(p + at - 32, rec + 1028, 16);
	memcpy(p + at - 64 + 12, rec + 1024, 4);
	CHECK_INT(reopen(&e), 0);
	CHECK(reads(&e, 5168, 3, rec + 1, sizeof(rec) - 1));
	CHECK_INT(e.ee.part[0].next, at - 96);
	CHECK_INT(e.ee.part[0].data_end, 1024);
	CHECK_INT(sieeeprom_check(&e.ee), 0);
	sieeeprom_rec r;
	CHECK_INT(sieeeprom_find(&e.ee, 5168, &r), 0);
	CHECK(sieeeprom_flat(&e.ee, &r) == NULL);
	/* And an ELKA EELITE block of 8 bytes: right-aligned in the slot under its entry, the version
	 * in the id word. */
	struct env l;
	make(&l, SIEEEPROM_EELITE, SIEEEPROM_NSG, 1, true);
	p = l.n.mem;
	put32(p + at, SIEEEPROM_VALID);
	put32(p + at + 4, 66u | 2u << 24);
	put32(p + at + 8, 8);
	memcpy(p + at - 32 + 8, "\x11\x22\x33\x44\x55\x66\x77\x88", 8);
	CHECK_INT(reopen(&l), 0);
	CHECK(reads(&l, 66, 2, (const uint8_t *)"\x11\x22\x33\x44\x55\x66\x77\x88", 8));
	CHECK_INT(sieeeprom_find(&l.ee, 66, &r), 0);
	CHECK(sieeeprom_flat(&l.ee, &r) == p + at - 32 + 8);
	CHECK_INT(l.ee.part[0].next, at - 64);
	nor_free(&e.n);
	nor_free(&l.n);
}

/* The order of one update (doc/format.md W1): FC, the entry, F0, the A halves, C0, then 00. */
struct oplog {
	char op[64];
	uint32_t off[64], len[64];
	uint8_t first[64][2];
	uint8_t bytes[64][64]; /* the first 64 bytes of each program */
	unsigned n;
};

static void log_op(void *arg, char op, uint32_t off, const uint8_t *src, uint32_t len) {
	struct oplog *l = arg;
	if (l->n < 64) {
		l->op[l->n] = op;
		l->off[l->n] = off;
		l->len[l->n] = len;
		if (src) {
			l->first[l->n][0] = src[0];
			l->first[l->n][1] = src[1];
			memcpy(l->bytes[l->n], src, len < 64 ? len : 64);
		}
		l->n++;
	}
}

static void test_order(void) {
	struct env e;
	uint8_t data[20], v[2] = {0x34, 0x12};
	struct oplog log = {0};

	make(&e, SIEEEPROM_EEFULL, SIEEEPROM_NSG, 2, true);
	fill_pattern(data, sizeof(data), 1);
	CHECK_INT(sieeeprom_write(&e.ee, 5436, 1, data, sizeof(data), false), 0);
	sieeeprom_rec old;
	CHECK_INT(sieeeprom_find(&e.ee, 5436, &old), 0);
	e.n.log = log_op;
	e.n.log_arg = &log;
	sieeeprom_plan p;
	CHECK_INT(sieeeprom_plan_update(&e.ee, 5436, 0x12, v, 2, &p), 0);
	CHECK_INT(p.old_entry, old.entry);
	CHECK_INT(p.entry, old.entry - 96);
	CHECK_INT(p.fit_lo, p.entry - 64);
	CHECK_INT(p.head_units, 0);
	CHECK_INT(sieeeprom_apply(&e.ee, &p), 0);
	CHECK_INT(log.n, 7);
	CHECK(log.op[0] == 'P' && log.off[0] == p.entry && log.len[0] == 2 && log.first[0][0] == 0xFC);
	CHECK(log.off[1] == p.entry && log.len[1] == 16);
	CHECK(log.off[2] == p.entry && log.len[2] == 2 && log.first[2][0] == 0xF0);
	CHECK(log.off[3] == p.entry - 64 && log.len[3] == 16);
	CHECK(log.off[4] == p.entry - 32 && log.len[4] == 16);
	CHECK(log.off[5] == p.entry && log.len[5] == 2 && log.first[5][0] == 0xC0);
	CHECK(log.off[6] == old.entry && log.len[6] == 2 && log.first[6][0] == 0x00);
	data[0x12] = 0x34;
	data[0x13] = 0x12;
	CHECK(reads(&e, 5436, 1, data, sizeof(data)));
	CHECK_INT(sieeeprom_plan_update(&e.ee, 5436, 0x12, v, 2, &p), 1);
	CHECK_INT(sieeeprom_plan_update(&e.ee, 5436, 0x13, v, 2, &p), SIEEEPROM_ERR_RANGE);
	CHECK_INT(sieeeprom_plan_update(&e.ee, 5437, 0, v, 2, &p), SIEEEPROM_ERR_NOTFOUND);
	nor_free(&e.n);
}

/* A record with an extended version, which only another writer can make, isn't updated. */
static void test_extended(enum sieeeprom_kind kind, enum sieeeprom_layout layout) {
	struct env e;
	uint8_t data[20], v[2] = {0x34, 0x12};
	uint32_t id = kind == SIEEEPROM_EEFULL ? 5436 : 67;
	sieeeprom_rec r;
	sieeeprom_plan p;

	make(&e, kind, layout, kind == SIEEEPROM_EEFULL ? 2 : 1, true);
	fill_pattern(data, sizeof(data), 1);
	CHECK_INT(sieeeprom_write(&e.ee, id, 0x81, data, sizeof(data), false), SIEEEPROM_ERR_PARAM);
	CHECK_INT(sieeeprom_plan_write(&e.ee, id, 1, data, sizeof(data), &p), 0);
	if (kind == SIEEEPROM_EEFULL)
		p.prefix[0] = 0x81;
	else if (layout == SIEEEPROM_SG)
		p.suffix[0] = 0x81;
	else
		p.id = (p.id & 0xFFFFFFu) | 0x81u << 24;
	CHECK_INT(sieeeprom_apply(&e.ee, &p), 0);
	CHECK_INT(sieeeprom_find(&e.ee, id, &r), 0);
	CHECK(r.extended);
	CHECK_INT(sieeeprom_plan_update(&e.ee, id, 0, v, 2, &p), SIEEEPROM_ERR_PARAM);
	CHECK_INT(sieeeprom_update(&e.ee, id, 0, v, 2, true), SIEEEPROM_ERR_PARAM);
	nor_free(&e.n);
}

/*
 * The SG order (doc/format.md W3, the stock S75's trace): each state as the whole word (FC, the
 * entry, F0), the data packed from an odd offset in pieces that end at the 64-byte write buffers,
 * the neighbour bytes of the first and last half-word as they are, then C0 and the old copy's 00.
 */
static void test_order_sg(void) {
	struct env e;
	uint8_t data[28], three[2] = {7, 8};
	struct oplog log = {0};

	make(&e, SIEEEPROM_EEFULL, SIEEEPROM_SG, 2, true);
	/* 16 + 3 + 29 + 28 ... : the next record's data starts at an odd offset, 3 bytes before a
	 * 64-byte boundary. */
	uint8_t pad[44];
	fill_pattern(pad, sizeof(pad), 2);
	CHECK_INT(sieeeprom_write(&e.ee, 5262, 1, three, sizeof(three), false), 0);
	CHECK_INT(sieeeprom_write(&e.ee, 5263, 1, pad, sizeof(pad), false), 0);
	fill_pattern(data, sizeof(data), 1);
	CHECK_INT(sieeeprom_write(&e.ee, 5261, 4, data, sizeof(data), false), 0);
	sieeeprom_rec old;
	CHECK_INT(sieeeprom_find(&e.ee, 5261, &old), 0);
	e.n.log = log_op;
	e.n.log_arg = &log;
	uint8_t v[2] = {0x34, 0x12};
	sieeeprom_plan p;
	CHECK_INT(sieeeprom_plan_update(&e.ee, 5261, 0x10, v, 2, &p), 0);
	CHECK_INT(p.entry, old.entry - 16);
	CHECK_INT(p.head_off, 16 + 3 + 45 + 29);
	CHECK_INT(p.head_off % 64, 29);
	CHECK_INT(sieeeprom_apply(&e.ee, &p), 0);
	static const uint8_t fc[4] = {0xFC, 0xFF, 0xFF, 0xFF}, f0[4] = {0xF0, 0xFF, 0xFF, 0xFF},
	                     c0[4] = {0xC0, 0xFF, 0xFF, 0xFF}, ob[4] = {0x00, 0xFF, 0xFF, 0xFF};
	CHECK_INT(log.n, 6);
	CHECK(log.off[0] == p.entry && log.len[0] == 4 && memcmp(log.bytes[0], fc, 4) == 0);
	CHECK(log.off[1] == p.entry && log.len[1] == 16 && memcmp(log.bytes[1], fc, 4) == 0);
	CHECK(log.off[2] == p.entry && log.len[2] == 4 && memcmp(log.bytes[2], f0, 4) == 0);
	/* 29 bytes from 93 (odd): one piece 92-121, byte 92 (the last record's last) as it is. */
	CHECK(log.off[3] == 92 && log.len[3] == 30);
	CHECK(log.bytes[3][0] == e.n.mem[92] && log.bytes[3][1] == 4);
	CHECK(log.bytes[3][1 + 0x11] == 0x34 && log.bytes[3][1 + 0x12] == 0x12);
	CHECK(log.off[4] == p.entry && log.len[4] == 4 && memcmp(log.bytes[4], c0, 4) == 0);
	CHECK(log.off[5] == old.entry && log.len[5] == 4 && memcmp(log.bytes[5], ob, 4) == 0);
	data[0x10] = 0x34;
	data[0x11] = 0x12;
	CHECK(reads(&e, 5261, 4, data, sizeof(data)));
	/* A record across a buffer boundary, ending at an odd offset: two pieces, the last byte's
	 * neighbour FF. */
	uint8_t big[0x50];
	fill_pattern(big, sizeof(big), 5);
	log.n = 0;
	CHECK_INT(sieeeprom_plan_write(&e.ee, 5300, 1, big, sizeof(big), &p), 0);
	CHECK_INT(p.head_off, 122);
	CHECK_INT(sieeeprom_apply(&e.ee, &p), 0);
	/* FC, the entry, F0, 122-127, 128-191, 192-203 (byte 203 erased: FF), C0; no old copy */
	CHECK_INT(log.n, 7);
	CHECK(log.off[3] == 122 && log.len[3] == 6 && log.off[4] == 128 && log.len[4] == 64);
	CHECK(log.off[5] == 192 && log.len[5] == 12 && log.bytes[5][11] == 0xFF);
	CHECK(log.off[6] == p.entry && log.len[6] == 4 && memcmp(log.bytes[6], c0, 4) == 0);
	CHECK(reads(&e, 5300, 1, big, sizeof(big)));
	CHECK_INT(e.n.violations, 0);
	CHECK_INT(e.n.set_bits, 0);
	nor_free(&e.n);
}

/* A random workload against a model, with reclaims when needed. */
struct model {
	uint32_t id[64];
	uint8_t version[64];
	uint32_t len[64];
	uint8_t *data[64];
	unsigned n;
};

static void model_set(
        struct model *m, uint32_t id, uint8_t version, const uint8_t *d, uint32_t len) {
	unsigned i;
	for (i = 0; i < m->n && m->id[i] != id; i++)
		;
	if (i == m->n)
		m->n++;
	m->id[i] = id;
	m->version[i] = version;
	m->len[i] = len;
	free(m->data[i]);
	m->data[i] = malloc(len ? len : 1);
	memcpy(m->data[i], d, len);
}

static bool model_ok(struct env *e, const struct model *m) {
	for (unsigned i = 0; i < m->n; i++)
		if (!reads(e, m->id[i], m->version[i], m->data[i], m->len[i]))
			return false;
	return true;
}

static void model_free(struct model *m) {
	for (unsigned i = 0; i < m->n; i++)
		free(m->data[i]);
}

static void test_workload(enum sieeeprom_kind kind, enum sieeeprom_layout layout, unsigned ops) {
	struct env e;
	struct model m = {0};
	static uint8_t data[6000];
	uint32_t rng = 7, base = kind == SIEEEPROM_EEFULL ? 5000 : 0;
	unsigned reclaims = 0, bad = 0;

	make(&e, kind, layout, 2, true);
	for (unsigned k = 0; k < ops; k++) {
		rng = rng * 1103515245u + 12345u;
		uint32_t id = base + 1 + (rng >> 8) % 40;
		uint32_t len = (rng >> 16) % 8 == 0 ? (rng >> 4) % 5000 + 1 : (rng >> 12) % 40 + 1;
		fill_pattern(data, len, k);
		uint8_t version = (uint8_t)(k & 0x7F);
		int ret = sieeeprom_write(&e.ee, id, version, data, len, true);
		if (ret != 0) {
			fprintf(stderr, "workload op %u id %u len %u: %s\n", k, id, len,
			        sieeeprom_strerror(ret));
			bad++;
			break;
		}
		model_set(&m, id, version, data, len);
		if (sieeeprom_check(&e.ee) != 0 || (k % 50 == 0 && !model_ok(&e, &m))) {
			fprintf(stderr, "workload op %u: check %d\n", k, sieeeprom_check(&e.ee));
			bad++;
			break;
		}
		reclaims = (unsigned)e.n.erases;
	}
	CHECK_INT(bad, 0);
	CHECK(model_ok(&e, &m));
	CHECK(reclaims > 2);
	CHECK_INT(e.n.violations, 0);
	CHECK_INT(e.n.set_bits, 0);
	if (e.n.violation)
		fprintf(stderr, "violation: %s\n", e.n.violation);
	printf("workload kind %d layout %d: %u ops, %u erases\n", kind, layout, ops, reclaims);
	model_free(&m);
	nor_free(&e.n);
}

/*
 * A power cut at every operation of op(): the stock's next mount must neither stop (check isn't
 * CORRUPT) nor lose the block (old or new value), the repairs must leave a region the mount
 * accepts as it is, with the same value, and a write must work after them.
 */
typedef int (*op_fn)(struct env *e, const uint8_t *nv, uint32_t len);

static int op_update(struct env *e, const uint8_t *nv, uint32_t len) {
	return sieeeprom_update(&e->ee, 5436, 0, nv, len, true);
}

static int op_write_big(struct env *e, const uint8_t *nv, uint32_t len) {
	return sieeeprom_write(&e->ee, 5436, 1, nv, len, true);
}

static int op_lite(struct env *e, const uint8_t *nv, uint32_t len) {
	return sieeeprom_write(&e->ee, 67, 2, nv, len, false);
}

static int op_reclaim(struct env *e, const uint8_t *nv, uint32_t len) {
	(void)nv;
	(void)len;
	return sieeeprom_reclaim(&e->ee);
}

/* A second cut at every operation of the repair after a cut: the block stays readable, and a repair
 * after it ends clean. */
static unsigned recut_test(const char *name, const struct env *cut, uint32_t id, uint8_t ver,
        const uint8_t *val, uint32_t len) {
	uint32_t size = cut->n.fl.size;
	unsigned bad = 0;

	for (long j = 0; bad < 3; j++) {
		struct env e = *cut;
		nor_init(&e.n, size, cut->n.elka, true);
		nor_load(&e.n, cut->n.mem, size);
		memcpy(e.n.unit_mode, cut->n.unit_mode, size / 1024);
		CHECK_INT(reopen(&e), 0);
		nor_cut_after(&e.n, j, (uint32_t)j + 77);
		(void)sieeeprom_repair(&e.ee);
		bool was_cut = e.n.cut;
		nor_power_on(&e.n);
		CHECK_INT(reopen(&e), 0);
		bool kept = reads(&e, id, ver, val, len);
		int rep = sieeeprom_repair(&e.ee);
		CHECK_INT(reopen(&e), 0);
		int chk = sieeeprom_check(&e.ee);
		if (!kept || rep || chk || !reads(&e, id, ver, val, len) || e.n.violations) {
			fprintf(stderr, "%s: repair cut %ld: kept %d repair %d check %d %s\n", name, j, kept, rep,
			        chk, e.n.violation ? e.n.violation : "");
			bad++;
		}
		nor_free(&e.n);
		if (!was_cut)
			break;
	}
	return bad;
}

static void cut_test(const char *name, struct env *proto, uint32_t id, const uint8_t *oldv,
        uint32_t oldlen, uint8_t oldver, const uint8_t *newv, uint32_t newlen, uint8_t newver,
        op_fn op) {
	struct env e;
	uint32_t size = proto->n.fl.size;
	unsigned bad = 0;
	long total = -1;

	for (long k = 0;; k++) {
		e = *proto;
		nor_init(&e.n, size, proto->n.elka, true);
		nor_load(&e.n, proto->n.mem, size);
		CHECK_INT(reopen(&e), 0);
		nor_cut_after(&e.n, k, (uint32_t)k + 1);
		int ret = op(&e, newv, newlen);
		bool was_cut = e.n.cut;
		nor_power_on(&e.n);
		if (!was_cut) {
			CHECK_INT(ret, 0);
			total = k;
			nor_free(&e.n);
			break;
		}
		CHECK_INT(reopen(&e), 0);
		int chk = sieeeprom_check(&e.ee);
		bool is_old = reads(&e, id, oldver, oldv, oldlen);
		bool is_new = reads(&e, id, newver, newv, newlen);
		if (chk == SIEEEPROM_ERR_CORRUPT || (!is_old && !is_new)) {
			fprintf(stderr, "%s: cut %ld: check %d old %d new %d\n", name, k, chk, is_old, is_new);
			bad++;
		}
		if (op == op_reclaim)
			bad += recut_test(name, &e, id, oldver, oldv, oldlen);
		int rep = sieeeprom_repair(&e.ee);
		CHECK_INT(reopen(&e), 0);
		int chk2 = sieeeprom_check(&e.ee);
		bool same =
		        is_old ? reads(&e, id, oldver, oldv, oldlen) : reads(&e, id, newver, newv, newlen);
		if (rep != 0 || chk2 != 0 || !same) {
			fprintf(stderr, "%s: cut %ld: repair %d, check %d, same %d\n", name, k, rep, chk2,
			        same);
			bad++;
		}
		uint8_t z[3] = {1, 2, 3};
		if (sieeeprom_write(&e.ee, id == 5436 ? 5437 : id + 1, 0, z, 3, true) != 0) {
			fprintf(stderr, "%s: cut %ld: no write after the repair\n", name, k);
			bad++;
		}
		if (e.n.violations) {
			fprintf(stderr, "%s: cut %ld: %s\n", name, k, e.n.violation);
			bad++;
		}
		nor_free(&e.n);
		if (bad > 5)
			break;
	}
	CHECK_INT(bad, 0);
	printf("%s: a cut at each of %ld operations\n", name, total + 1);
}

static void test_cuts(void) {
	struct env e;
	static uint8_t oldv[3400], newv[3400], fillb[600];

	/* An inline update in an EEFULL pair. */
	make(&e, SIEEEPROM_EEFULL, SIEEEPROM_NSG, 2, true);
	fill_pattern(oldv, 20, 1);
	CHECK_INT(sieeeprom_write(&e.ee, 5436, 1, oldv, 20, false), 0);
	memcpy(newv, oldv, 20);
	newv[0] ^= 0x55;
	cut_test("nsg update", &e, 5436, oldv, 20, 1, newv, 20, 1, op_update);
	/* An external record with an inline tail replacing an inline one. */
	fill_pattern(newv, 3308, 2);
	cut_test("nsg external", &e, 5436, oldv, 20, 1, newv, 3308, 1, op_write_big);
	nor_free(&e.n);

	/* The same on an SG pair (S75), the data packed from an odd offset. */
	make(&e, SIEEEPROM_EEFULL, SIEEEPROM_SG, 2, true);
	CHECK_INT(sieeeprom_write(&e.ee, 5001, 0, oldv, 4, false), 0);
	CHECK_INT(sieeeprom_write(&e.ee, 5436, 1, oldv, 20, false), 0);
	cut_test("sg update", &e, 5436, oldv, 20, 1, newv, 20, 1, op_update);
	nor_free(&e.n);

	/* A reclaim: a partition of rewrites, the other nearly full. */
	make(&e, SIEEEPROM_EEFULL, SIEEEPROM_NSG, 2, true);
	CHECK_INT(sieeeprom_write(&e.ee, 5436, 1, oldv, 20, false), 0);
	for (unsigned k = 0; k < 700; k++) {
		fill_pattern(fillb, 300, k);
		if (sieeeprom_write(&e.ee, 5100 + k % 7, 0, fillb, 300, false) != 0)
			break;
	}
	CHECK_INT(sieeeprom_check(&e.ee), 0);
	cut_test("nsg reclaim", &e, 5436, oldv, 20, 1, oldv, 20, 1, op_reclaim);
	nor_free(&e.n);

	/* A reclaim that moves whole data units. */
	make(&e, SIEEEPROM_EEFULL, SIEEEPROM_NSG, 2, true);
	fill_pattern(oldv, 2900, 3);
	CHECK_INT(sieeeprom_write(&e.ee, 5436, 1, oldv, 2900, false), 0);
	for (unsigned k = 0; k < 700; k++) {
		fill_pattern(fillb, 300, k);
		if (sieeeprom_write(&e.ee, 5100 + k % 7, 0, fillb, 300, false) != 0)
			break;
	}
	CHECK_INT(sieeeprom_check(&e.ee), 0);
	cut_test("nsg reclaim units", &e, 5436, oldv, 2900, 1, oldv, 2900, 1, op_reclaim);
	/* Without a work buffer the reclaim is refused before it marks the partition. */
	e.ee.work = NULL;
	CHECK_INT(sieeeprom_reclaim(&e.ee), SIEEEPROM_ERR_PARAM);
	CHECK_INT(reopen(&e), 0);
	CHECK_INT(sieeeprom_check(&e.ee), 0);
	nor_free(&e.n);

	/* ELKA EELITE: an inline block replaced by one of 1030 bytes, two whole 1 KiB units. */
	make(&e, SIEEEPROM_EELITE, SIEEEPROM_NSG, 1, true);
	CHECK_INT(sieeeprom_write(&e.ee, 67, 1, oldv, 16, false), 0);
	cut_test("nsg eelite", &e, 67, oldv, 16, 1, newv, 1030, 2, op_lite);
	nor_free(&e.n);
	make(&e, SIEEEPROM_EELITE, SIEEEPROM_SG, 1, true);
	CHECK_INT(sieeeprom_write(&e.ee, 67, 1, oldv, 15, false), 0);
	cut_test("sg eelite", &e, 67, oldv, 15, 1, newv, 1029, 2, op_lite);
	nor_free(&e.n);
}

/* A torn data unit in a move when the other partition has no room for a second copy: the repair
 * refuses and changes nothing. */
static void test_torn_no_room(void) {
	struct env e;
	static uint8_t val[2900], before[2 * SIEEEPROM_NSG_PART];
	unsigned blocks = 0, refused = 0;

	make(&e, SIEEEPROM_EEFULL, SIEEEPROM_NSG, 2, true);
	for (unsigned k = 0; k < 4; k++) {
		fill_pattern(val, sizeof(val), k);
		CHECK_INT(sieeeprom_write(&e.ee, 5001, 0, val, sizeof(val), false), 0);
	}
	for (;; blocks++) {
		fill_pattern(val, sizeof(val), blocks);
		if (sieeeprom_write(&e.ee, 5100 + blocks, 0, val, sizeof(val), false) != 0)
			break;
	}
	CHECK(blocks > 20);
	memcpy(before, e.n.mem, sizeof(before));
	for (long k = 4; k < 8; k++) {
		struct env c = e;
		nor_init(&c.n, sizeof(before), true, true);
		nor_load(&c.n, before, sizeof(before));
		CHECK_INT(reopen(&c), 0);
		nor_cut_after(&c.n, k, (uint32_t)k);
		CHECK(sieeeprom_reclaim(&c.ee) < 0);
		nor_power_on(&c.n);
		CHECK_INT(reopen(&c), 0);
		unsigned programs = (unsigned)c.n.programs;
		int ret = sieeeprom_repair(&c.ee);
		if (ret == SIEEEPROM_ERR_NOSPC) {
			refused++;
			CHECK_INT(c.n.programs, programs);
		} else {
			CHECK_INT(ret, 0);
		}
		CHECK_INT(reopen(&c), 0);
		for (unsigned i = 0; i < blocks; i++) {
			fill_pattern(val, sizeof(val), i);
			CHECK(reads(&c, 5100 + i, 0, val, sizeof(val)));
		}
		CHECK_INT(c.n.violations, 0);
		nor_free(&c.n);
	}
	CHECK(refused > 0);
	nor_free(&e.n);
}

/* A size whose rounding wraps is damage, in every layout. */
static void test_huge_size(void) {
	static const uint32_t sizes[] = {0xFFFFFFFF, 0xFFFFFFFD, 0xFFFFFE01, 0x80000000, 0x40001};

	for (unsigned l = 0; l < 4; l++) {
		struct env e;
		enum sieeeprom_kind kind = l & 1 ? SIEEEPROM_EEFULL : SIEEEPROM_EELITE;
		uint32_t id = kind == SIEEEPROM_EEFULL ? 5436 : 67;
		uint8_t v[20] = {1};
		sieeeprom_rec r;
		make(&e, kind, l & 2 ? SIEEEPROM_SG : SIEEEPROM_NSG, kind == SIEEEPROM_EEFULL ? 2 : 1, true);
		CHECK_INT(sieeeprom_write(&e.ee, id, 1, v, sizeof(v), false), 0);
		CHECK_INT(sieeeprom_find(&e.ee, id, &r), 0);
		for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
			put32(e.n.mem + r.entry + 8, sizes[i]);
			sieeeprom_rec x;
			CHECK_INT(reopen(&e), 0);
			CHECK_INT(sieeeprom_check(&e.ee), SIEEEPROM_ERR_CORRUPT);
			CHECK(sieeeprom_find(&e.ee, id, &x) < 0);
		}
		nor_free(&e.n);
	}
}

/* Two valid copies (a cut between W1 steps 5 and 6): the stock keeps the first its mount finds,
 * the older one above in the same partition (doc/format.md M1); repair obsoletes the other. */
static void test_duplicates(void) {
	struct env e;
	uint8_t a[20], b[20];

	make(&e, SIEEEPROM_EEFULL, SIEEEPROM_NSG, 2, true);
	fill_pattern(a, 20, 1);
	fill_pattern(b, 20, 2);
	CHECK_INT(sieeeprom_write(&e.ee, 5436, 1, a, 20, false), 0);
	sieeeprom_plan p;
	CHECK_INT(sieeeprom_plan_write(&e.ee, 5436, 1, b, 20, &p), 0);
	/* FC, entry, F0, two halves, C0, then the cut: the old copy's 00 torn, put back as it was. */
	nor_cut_after(&e.n, 6, 1);
	CHECK(sieeeprom_apply(&e.ee, &p) < 0);
	nor_power_on(&e.n);
	e.n.mem[p.old_entry] = 0xC0;
	CHECK_INT(reopen(&e), 0);
	CHECK_INT(sieeeprom_check(&e.ee), SIEEEPROM_ERR_REPAIR);
	CHECK_INT(e.ee.dups, 1);
	CHECK(reads(&e, 5436, 1, a, 20));
	CHECK_INT(sieeeprom_plan_write(&e.ee, 5436, 1, b, 20, &p), SIEEEPROM_ERR_REPAIR);
	CHECK_INT(sieeeprom_repair(&e.ee), 0);
	CHECK(reads(&e, 5436, 1, a, 20));
	CHECK_INT(sieeeprom_check(&e.ee), 0);
	nor_free(&e.n);
}

/* ---- The user's fullflashes, read only ---- */

static uint8_t *load(const char *path, uint32_t off, uint32_t size) {
	FILE *f = fopen(path, "rb");
	uint8_t *buf = malloc(size);
	if (!f || fseek(f, off, SEEK_SET) || fread(buf, 1, size, f) != size) {
		if (f)
			fclose(f);
		free(buf);
		return NULL;
	}
	fclose(f);
	return buf;
}

struct listing {
	struct env *e;
	unsigned valid, bad;
};

static int each_valid(void *arg, const sieeeprom_rec *r) {
	struct listing *l = arg;
	static uint8_t buf[0x20000];
	sieeeprom_rec f;

	if (r->state != SIEEEPROM_VALID)
		return 0;
	l->valid++;
	if (sieeeprom_find(&l->e->ee, r->id, &f) != 0 || f.entry != r->entry ||
	        sieeeprom_read(&l->e->ee, &f, 0, buf, f.data_len) != 0)
		l->bad++;
	return 0;
}

/* Every valid block of the original reads the same after the updates and reclaims, but id. */
struct same_arg {
	struct env *orig, *now;
	uint32_t id;
	unsigned diff, blocks;
};

static int same_block(void *arg, const sieeeprom_rec *r) {
	struct same_arg *s = arg;
	static uint8_t a[0x20000], b[0x20000];
	sieeeprom_rec x, y;

	if (r->state != SIEEEPROM_VALID || r->id == s->id ||
	        sieeeprom_find(&s->orig->ee, r->id, &x) != 0 || x.entry != r->entry)
		return 0;
	s->blocks++;
	if (sieeeprom_find(&s->now->ee, r->id, &y) != 0 || y.data_len != x.data_len ||
	        y.version != x.version || sieeeprom_read(&s->orig->ee, &x, 0, a, x.data_len) != 0 ||
	        sieeeprom_read(&s->now->ee, &y, 0, b, y.data_len) != 0 || memcmp(a, b, x.data_len)) {
		fprintf(stderr, "block %u differs after the reclaims\n", r->id);
		s->diff++;
	}
	return 0;
}

static void test_dump(const char *path, uint32_t off, uint32_t size, enum sieeeprom_kind kind) {
	uint8_t *img = load(path, off, size);
	struct env e;

	if (!img) {
		fprintf(stderr, "%s: can't read %x@%x\n", path, size, off);
		failures++;
		return;
	}
	e.kind = kind;
	nor_init(&e.n, size, false, true);
	nor_load(&e.n, img, size);
	CHECK_INT(reopen(&e), 0);
	e.n.elka = e.ee.layout == SIEEEPROM_NSG;
	struct listing l = {&e, 0, 0};
	sieeeprom_walk(&e.ee, each_valid, &l);
	int chk = sieeeprom_check(&e.ee);
	printf("dump %s@%x: %s, %u partitions, %u valid blocks, check %s\n", kind ? "EEFULL" : "EELITE",
	        off, e.ee.layout == SIEEEPROM_NSG ? "ELKA" : "SG", e.ee.nparts, l.valid,
	        sieeeprom_strerror(chk));
	CHECK_INT(chk, 0);
	CHECK_INT(l.bad, 0);
	if (kind == SIEEEPROM_EEFULL && e.ee.nparts == 2) {
		/* On the copy in memory: rewrite a block until reclaims happen; every other block reads
		 * as before. */
		sieeeprom_rec r;
		uint32_t id = sieeeprom_find(&e.ee, 5436, &r) == 0 ? 5436 : 5009;
		CHECK_INT(sieeeprom_find(&e.ee, id, &r), 0);
		uint8_t *before = malloc(size);
		memcpy(before, e.n.mem, size);
		unsigned erases = 0;
		for (unsigned k = 0; k < 4000 && e.n.erases < 2; k++) {
			uint8_t v = (uint8_t)k;
			int ret = sieeeprom_update(&e.ee, id, 0, &v, 1, true);
			if (ret != 0) {
				fprintf(stderr, "dump update %u: %s\n", k, sieeeprom_strerror(ret));
				failures++;
				break;
			}
			if (sieeeprom_check(&e.ee) != 0) {
				fprintf(stderr, "dump update %u: check %d\n", k, sieeeprom_check(&e.ee));
				failures++;
				break;
			}
			erases = (unsigned)e.n.erases;
		}
		CHECK(erases >= 1);
		/* Every block of the original reads the same, but id's first byte. */
		struct env o = e;
		nor_init(&o.n, size, false, true);
		nor_load(&o.n, before, size);
		CHECK_INT(reopen(&o), 0);
		struct same_arg s = {&o, &e, id, 0, 0};
		sieeeprom_walk(&o.ee, same_block, &s);
		CHECK_INT(s.diff, 0);
		CHECK(s.blocks > 0);
		CHECK_INT(e.n.violations, 0);
		printf("  %u updates of %u: %u reclaims\n", 4000u, id, erases);
		free(before);
		nor_free(&o.n);
	}
	nor_free(&e.n);
	free(img);
}

static void test_dumps(void) {
	const char *env = getenv("SIEEEPROM_DUMPS");
	if (!env || !*env) {
		printf("SIEEEPROM_DUMPS not set: the fullflash checks skipped\n");
		return;
	}
	char *list = strdup(env), *save = NULL;
	for (char *item = strtok_r(list, ",", &save); item; item = strtok_r(NULL, ",", &save)) {
		char *a = strchr(item, '@'), *b = a ? strchr(a + 1, '@') : NULL,
		     *c = b ? strchr(b + 1, '@') : NULL;
		if (!c) {
			fprintf(stderr, "SIEEEPROM_DUMPS: %s: want file@offset@size@lite|full\n", item);
			failures++;
			continue;
		}
		*a = *b = *c = 0;
		test_dump(item, (uint32_t)strtoul(a + 1, NULL, 16), (uint32_t)strtoul(b + 1, NULL, 16),
		        strcmp(c + 1, "full") == 0 ? SIEEEPROM_EEFULL : SIEEEPROM_EELITE);
	}
	free(list);
}

int main(void) {
	if (getenv("SIEEEPROM_DUMPS_ONLY")) {
		test_dumps();
		printf("test_dumps: %d checks, %d failures\n", checks, failures);
		return failures != 0;
	}
	test_write_read(SIEEEPROM_EEFULL, SIEEEPROM_NSG);
	test_write_read(SIEEEPROM_EELITE, SIEEEPROM_NSG);
	test_write_read(SIEEEPROM_EEFULL, SIEEEPROM_SG);
	test_write_read(SIEEEPROM_EELITE, SIEEEPROM_SG);
	test_external_tail();
	for (int layout = SIEEEPROM_NSG; layout <= SIEEEPROM_SG; layout++) {
		test_extended(SIEEEPROM_EEFULL, (enum sieeeprom_layout)layout);
		test_extended(SIEEEPROM_EELITE, (enum sieeeprom_layout)layout);
	}
	test_order();
	test_order_sg();
	test_duplicates();
	test_workload(SIEEEPROM_EEFULL, SIEEEPROM_NSG, 3000);
	test_workload(SIEEEPROM_EEFULL, SIEEEPROM_SG, 3000);
	test_cuts();
	test_torn_no_room();
	test_huge_size();
	printf("test_sieeeprom: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}
