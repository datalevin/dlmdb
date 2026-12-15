/* pagesize_bench.c - compare DB page sizes on Datalevin-shaped DBIs
 *
 * One environment per page size holds two DBIs laid out like Datalevin's
 * datom indexes:
 *
 *   datalevin/eav  DUPSORT|COUNTED|PREFIX_COMPRESSION
 *                  key  = eid (8 bytes, big endian)
 *                  data = aid(4) + type(1) + value + 0x00 + 8 zero bytes
 *   datalevin/ave  same flags plus DUPFIXED
 *                  key  = aid(4) + type(1) + value + 0x00
 *                  data = eid(8) + 8 zero bytes (fixed 16 bytes)
 *
 * Every entity has 8 attributes of mixed cardinality, so AVE holds both
 * unique keys (one dup) and very long dup lists (status, active, city).
 * All page sizes see the same seeded data and operations.
 *
 * mdb.c is included so each commit's dirty pages can be counted: they
 * are the pages the commit writes, i.e. its write volume.
 */
#include "mdb.c"

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define NATTRS		8
#define MAXENC		64
#define TAILSZ		8
#define AVE_DUPSZ	16

#define T_STRING	0xfa
#define T_LONG		0xc1
#define T_REF		0xc4
#define T_BOOL		0xc5
#define T_INST		0xc6

#define A_ID		1	/* unique string */
#define A_STATUS	2	/* long, 20 values */
#define A_SCORE		3	/* long, 0..999999, updated */
#define A_FRIEND	4	/* ref */
#define A_NAME		5	/* string 8..24 chars, updated */
#define A_CITY		6	/* long, 1000 values */
#define A_ACTIVE	7	/* bool */
#define A_CREATED	8	/* instant, grows with eid */

#define SCORE_DOMAIN	1000000ULL

#define CHECK(expr) do { int rc_ = (expr); if (rc_) { \
	fprintf(stderr, "%s:%d: %s: %s\n", __FILE__, __LINE__, #expr, \
	    mdb_strerror(rc_)); exit(1); } } while (0)

typedef struct cfg {
	unsigned psizes[8];
	int npsizes;
	uint64_t entities;
	uint64_t batch;
	uint64_t append_txns;
	uint64_t update_txns;
	uint64_t per_txn;
	uint64_t lookups;
	uint64_t scans;
	uint64_t counts;
	uint64_t scan_width;
	uint64_t count_width;
	int runs;
	int nosync;
	int noprefix;
	int nometasync;
	const char *path;
	size_t mapsize;
} cfg_t;

typedef struct result {
	unsigned psize;
	double load_s;
	double append_ms, append_p50, append_p99;
	double update_ms, update_p50, update_p99;
	double eav_get_us, ave_get_us, ave_scan_us, ave_count_us;
	double ave_list_ms, eav_count_us;
	double load_pages, append_pages, update_pages;	/* dirty per txn */
	MDB_stat eav, ave;
	uint64_t file_bytes;
	int maxkey;
} result_t;

/* Pages a commit of txn will write (no WRITEMAP, nothing spilled) */
static uint64_t
dirty_pages(MDB_txn *txn)
{
	MDB_ID2L dl = txn->mt_u.dirty_list;
	uint64_t n = 0;
	for (unsigned i = 1; i <= dl[0].mid; i++) {
		MDB_page *mp = dl[i].mptr;
		n += IS_OVERFLOW(mp) ? mp->mp_pages : 1;
	}
	return n;
}

static uint32_t *versions;	/* per entity, for updated attributes */
static uint64_t total_entities;

static double
now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static uint64_t
mix64(uint64_t x)
{
	x += 0x9e3779b97f4a7c15ULL;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
	return x ^ (x >> 31);
}

static uint64_t rng_state;
static uint64_t
rnd(void)
{
	return mix64(rng_state++);
}

static void
put_be64(unsigned char *p, uint64_t v)
{
	for (int i = 7; i >= 0; i--) { p[i] = v & 0xff; v >>= 8; }
}

static void
put_be32(unsigned char *p, uint32_t v)
{
	p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

static size_t
enc_long(unsigned char *p, unsigned char type, int64_t v)
{
	p[0] = type;
	put_be64(p + 1, (uint64_t)v ^ 0x8000000000000000ULL);
	p[9] = 0;
	return 10;
}

static size_t
enc_string(unsigned char *p, uint64_t h, size_t len)
{
	static const char alpha[] = "abcdefghijklmnopqrstuvwxyz";
	p[0] = T_STRING;
	for (size_t i = 0; i < len; i++) {
		if (i % 8 == 0)
			h = mix64(h);
		p[1 + i] = alpha[(h >> ((i % 8) * 8)) % 26];
	}
	p[1 + len] = 0;
	return len + 2;
}

/* aid(4) + type + value + 0x00 for attribute aid of entity eid */
static size_t
enc_attr(unsigned char *p, uint64_t eid, unsigned aid, uint32_t ver)
{
	uint64_t h = mix64(eid * 131 + aid * 7 + ((uint64_t)ver << 40));
	size_t n;

	put_be32(p, aid);
	p += 4;
	switch (aid) {
	case A_ID: {
		char buf[24];
		int len = snprintf(buf, sizeof(buf), "u-%010" PRIu64, eid);
		p[0] = T_STRING;
		memcpy(p + 1, buf, len);
		p[1 + len] = 0;
		n = len + 2;
		break;
	}
	case A_STATUS: n = enc_long(p, T_LONG, h % 20); break;
	case A_SCORE:  n = enc_long(p, T_LONG, h % SCORE_DOMAIN); break;
	case A_FRIEND: n = enc_long(p, T_REF, 1 + h % total_entities); break;
	case A_NAME:   n = enc_string(p, h, 8 + h % 17); break;
	case A_CITY:   n = enc_long(p, T_LONG, h % 1000); break;
	case A_ACTIVE: p[0] = T_BOOL; p[1] = h & 1; p[2] = 0; n = 3; break;
	default:       n = enc_long(p, T_INST,
	    1700000000000LL + (int64_t)eid * 1000 + (int64_t)(h % 997)); break;
	}
	return n + 4;
}

static uint32_t
ver_of(uint64_t eid, unsigned aid)
{
	return (aid == A_SCORE || aid == A_NAME) ? versions[eid] : 0;
}

static void
put_datom(MDB_txn *txn, MDB_dbi eav, MDB_dbi ave, uint64_t eid,
    unsigned aid, uint32_t ver, int del)
{
	unsigned char ek[8], ed[MAXENC + TAILSZ], ak[MAXENC], ad[AVE_DUPSZ];
	size_t n = enc_attr(ak, eid, aid, ver);
	MDB_val k, d;

	put_be64(ek, eid);
	memcpy(ed, ak, n);
	memset(ed + n, 0, TAILSZ);
	put_be64(ad, eid);
	memset(ad + 8, 0, 8);

	k.mv_data = ek; k.mv_size = 8;
	d.mv_data = ed; d.mv_size = n + TAILSZ;
	if (del)
		CHECK(mdb_del(txn, eav, &k, &d));
	else
		CHECK(mdb_put(txn, eav, &k, &d, 0));
	k.mv_data = ak; k.mv_size = n;
	d.mv_data = ad; d.mv_size = AVE_DUPSZ;
	if (del)
		CHECK(mdb_del(txn, ave, &k, &d));
	else
		CHECK(mdb_put(txn, ave, &k, &d, 0));
}

static void
add_entity(MDB_txn *txn, MDB_dbi eav, MDB_dbi ave, uint64_t eid)
{
	for (unsigned aid = 1; aid <= NATTRS; aid++)
		put_datom(txn, eav, ave, eid, aid, 0, 0);
}

static int
cmp_double(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

static double
median(double *v, int n)
{
	qsort(v, n, sizeof(*v), cmp_double);
	return v[n / 2];
}

static void
open_env(const cfg_t *c, unsigned psize, const char *dir, MDB_env **envp,
    MDB_dbi *eav, MDB_dbi *ave, int create)
{
	MDB_env *env;
	MDB_txn *txn;
	unsigned base = MDB_CREATE | MDB_DUPSORT | MDB_COUNTED |
	    (c->noprefix ? 0 : MDB_PREFIX_COMPRESSION);

	CHECK(mdb_env_create(&env));
	CHECK(mdb_env_set_pagesize(env, psize));
	CHECK(mdb_env_set_mapsize(env, c->mapsize));
	CHECK(mdb_env_set_maxdbs(env, 4));
	CHECK(mdb_env_open(env, dir, (c->nosync ? MDB_NOSYNC : 0) |
	    (c->nometasync ? MDB_NOMETASYNC : 0), 0664));
	CHECK(mdb_txn_begin(env, NULL, 0, &txn));
	CHECK(mdb_dbi_open(txn, "datalevin/eav", create ? base : 0, eav));
	CHECK(mdb_dbi_open(txn, "datalevin/ave",
	    create ? base | MDB_DUPFIXED : 0, ave));
	CHECK(mdb_txn_commit(txn));
	*envp = env;
}

/* Small write txns; returns total ms, fills p50/p99 */
static double
write_txns(MDB_env *env, MDB_dbi eav, MDB_dbi ave, const cfg_t *c,
    uint64_t ntxn, int update, uint64_t *next_eid, double *p50, double *p99,
    double *pages)
{
	double *lat = malloc(ntxn * sizeof(double)), total = 0;
	uint64_t dirty = 0;
	MDB_txn *txn;

	for (uint64_t t = 0; t < ntxn; t++) {
		double t0 = now_s();
		CHECK(mdb_txn_begin(env, NULL, 0, &txn));
		for (uint64_t i = 0; i < c->per_txn; i++) {
			if (update) {
				uint64_t eid = 1 + rnd() % *next_eid;
				if (eid >= *next_eid)
					eid = *next_eid - 1;
				put_datom(txn, eav, ave, eid, A_SCORE, versions[eid], 1);
				put_datom(txn, eav, ave, eid, A_NAME, versions[eid], 1);
				versions[eid]++;
				put_datom(txn, eav, ave, eid, A_SCORE, versions[eid], 0);
				put_datom(txn, eav, ave, eid, A_NAME, versions[eid], 0);
			} else {
				add_entity(txn, eav, ave, (*next_eid)++);
			}
		}
		dirty += dirty_pages(txn);
		CHECK(mdb_txn_commit(txn));
		lat[t] = (now_s() - t0) * 1e3;
		total += lat[t];
	}
	qsort(lat, ntxn, sizeof(double), cmp_double);
	*p50 = lat[ntxn / 2];
	*p99 = lat[(ntxn * 99) / 100];
	*pages = (double)dirty / ntxn;
	free(lat);
	return total;
}

static void
score_key(unsigned char *buf, MDB_val *v, uint64_t score)
{
	put_be32(buf, A_SCORE);
	v->mv_size = 4 + enc_long(buf + 4, T_LONG, (int64_t)score);
	v->mv_data = buf;
}

static void
read_bench(MDB_env *env, MDB_dbi eav, MDB_dbi ave, const cfg_t *c,
    uint64_t nent, result_t *r)
{
	double s_eav[16], s_ave[16], s_scan[16], s_cnt[16], s_list[16], s_all[16];
	uint64_t sink = 0;
	int runs = c->runs > 16 ? 16 : c->runs;

	for (int run = 0; run < runs; run++) {
		MDB_txn *txn;
		MDB_cursor *ce, *ca;
		MDB_val k, d;
		unsigned char kb[MAXENC], lb[MAXENC], hb[MAXENC];
		double t0;

		rng_state = 0xfeed0000 + run;
		CHECK(mdb_txn_begin(env, NULL, MDB_RDONLY, &txn));
		CHECK(mdb_cursor_open(txn, eav, &ce));
		CHECK(mdb_cursor_open(txn, ave, &ca));

		/* EAV: fetch all datoms of a random entity */
		t0 = now_s();
		for (uint64_t i = 0; i < c->lookups; i++) {
			uint64_t eid = 1 + rnd() % nent;
			put_be64(kb, eid);
			k.mv_data = kb; k.mv_size = 8;
			int rc = mdb_cursor_get(ce, &k, &d, MDB_SET_KEY);
			while (rc == 0) {
				sink += d.mv_size;
				rc = mdb_cursor_get(ce, &k, &d, MDB_NEXT_DUP);
			}
		}
		s_eav[run] = (now_s() - t0) * 1e6 / c->lookups;

		/* AVE: unique-value lookup (:user/id -> eid) */
		t0 = now_s();
		for (uint64_t i = 0; i < c->lookups; i++) {
			uint64_t eid = 1 + rnd() % nent;
			k.mv_size = enc_attr(kb, eid, A_ID, 0);
			k.mv_data = kb;
			CHECK(mdb_cursor_get(ca, &k, &d, MDB_SET_KEY));
			sink += *(unsigned char *)d.mv_data;
		}
		s_ave[run] = (now_s() - t0) * 1e6 / c->lookups;

		/* AVE: range scan over :user/score */
		t0 = now_s();
		for (uint64_t i = 0; i < c->scans; i++) {
			uint64_t lo = rnd() % (SCORE_DOMAIN - c->scan_width);
			MDB_val hi;
			score_key(kb, &k, lo);
			score_key(hb, &hi, lo + c->scan_width);
			int rc = mdb_cursor_get(ca, &k, &d, MDB_SET_RANGE);
			while (rc == 0) {
				size_t m = k.mv_size < hi.mv_size ? k.mv_size : hi.mv_size;
				int cmp = memcmp(k.mv_data, hi.mv_data, m);
				if (cmp > 0 || (cmp == 0 && k.mv_size > hi.mv_size))
					break;
				sink += d.mv_size;
				rc = mdb_cursor_get(ca, &k, &d, MDB_NEXT);
			}
		}
		s_scan[run] = (now_s() - t0) * 1e6 / c->scans;

		/* AVE: counted range over :user/score */
		t0 = now_s();
		for (uint64_t i = 0; i < c->counts; i++) {
			uint64_t lo = rnd() % (SCORE_DOMAIN - c->count_width), cnt;
			MDB_val lv, hv;
			score_key(lb, &lv, lo);
			score_key(hb, &hv, lo + c->count_width);
			CHECK(mdb_range_count_values(txn, ave, &lv, &hv,
			    MDB_COUNT_LOWER_INCL | MDB_COUNT_UPPER_INCL, &cnt));
			sink += cnt;
		}
		s_cnt[run] = (now_s() - t0) * 1e6 / c->counts;

		/* AVE: walk one long DUPFIXED list (:user/status = 7) */
		t0 = now_s();
		put_be32(kb, A_STATUS);
		k.mv_size = 4 + enc_long(kb + 4, T_LONG, 7);
		k.mv_data = kb;
		{
			int rc = mdb_cursor_get(ca, &k, &d, MDB_SET_KEY);
			while (rc == 0) {
				sink += d.mv_size;
				rc = mdb_cursor_get(ca, &k, &d, MDB_NEXT_DUP);
			}
		}
		s_list[run] = (now_s() - t0) * 1e3;

		/* EAV: counted entity-range (how many datoms for 1000 eids) */
		t0 = now_s();
		for (uint64_t i = 0; i < c->counts; i++) {
			uint64_t lo = 1 + rnd() % (nent > 1000 ? nent - 1000 : 1), cnt;
			MDB_val lv, hv;
			put_be64(lb, lo); put_be64(hb, lo + 1000);
			lv.mv_data = lb; lv.mv_size = 8;
			hv.mv_data = hb; hv.mv_size = 8;
			CHECK(mdb_range_count_values(txn, eav, &lv, &hv,
			    MDB_COUNT_LOWER_INCL, &cnt));
			sink += cnt;
		}
		s_all[run] = (now_s() - t0) * 1e6 / c->counts;

		mdb_cursor_close(ce);
		mdb_cursor_close(ca);
		mdb_txn_abort(txn);
	}
	if (sink == 42)
		putchar(' ');
	r->eav_get_us = median(s_eav, runs);
	r->ave_get_us = median(s_ave, runs);
	r->ave_scan_us = median(s_scan, runs);
	r->ave_count_us = median(s_cnt, runs);
	r->ave_list_ms = median(s_list, runs);
	r->eav_count_us = median(s_all, runs);
}

/* Cross-check counts against the model and against a naive walk */
static void
verify(MDB_env *env, MDB_dbi eav, MDB_dbi ave, uint64_t nent)
{
	MDB_txn *txn;
	MDB_cursor *cur;
	MDB_val k, d, lv, hv;
	uint64_t n_eav, n_ave, cnt, naive = 0;
	unsigned char lb[MAXENC], hb[MAXENC];
	int rc;

	CHECK(mdb_txn_begin(env, NULL, MDB_RDONLY, &txn));
	CHECK(mdb_count_all(txn, eav, 0, &n_eav));
	CHECK(mdb_count_all(txn, ave, 0, &n_ave));
	if (n_eav != nent * NATTRS || n_ave != nent * NATTRS) {
		fprintf(stderr, "verify: count_all eav %" PRIu64 " ave %" PRIu64
		    " expected %" PRIu64 "\n", n_eav, n_ave, nent * NATTRS);
		exit(1);
	}
	score_key(lb, &lv, 250000);
	score_key(hb, &hv, 750000);
	CHECK(mdb_range_count_values(txn, ave, &lv, &hv,
	    MDB_COUNT_LOWER_INCL | MDB_COUNT_UPPER_INCL, &cnt));
	CHECK(mdb_cursor_open(txn, ave, &cur));
	k = lv;
	rc = mdb_cursor_get(cur, &k, &d, MDB_SET_RANGE);
	while (rc == 0) {
		size_t m = k.mv_size < hv.mv_size ? k.mv_size : hv.mv_size;
		int c = memcmp(k.mv_data, hv.mv_data, m);
		if (c > 0 || (c == 0 && k.mv_size > hv.mv_size))
			break;
		naive++;
		rc = mdb_cursor_get(cur, &k, &d, MDB_NEXT);
	}
	if (cnt != naive) {
		fprintf(stderr, "verify: range count %" PRIu64 " != walk %" PRIu64
		    "\n", cnt, naive);
		exit(1);
	}
	/* Every entity's EAV datoms must match the model exactly */
	mdb_cursor_close(cur);
	CHECK(mdb_cursor_open(txn, eav, &cur));
	rng_state = 0xc0ffee;
	for (int i = 0; i < 2000; i++) {
		uint64_t eid = 1 + rnd() % nent;
		unsigned char kb[8], exp[MAXENC];
		unsigned aid = 0;
		put_be64(kb, eid);
		k.mv_data = kb; k.mv_size = 8;
		rc = mdb_cursor_get(cur, &k, &d, MDB_SET_KEY);
		while (rc == 0) {
			size_t n;
			aid++;
			n = enc_attr(exp, eid, aid, ver_of(eid, aid));
			if (d.mv_size != n + TAILSZ || memcmp(d.mv_data, exp, n)) {
				fprintf(stderr, "verify: eid %" PRIu64 " aid %u mismatch\n",
				    eid, aid);
				exit(1);
			}
			rc = mdb_cursor_get(cur, &k, &d, MDB_NEXT_DUP);
		}
		if (aid != NATTRS) {
			fprintf(stderr, "verify: eid %" PRIu64 " has %u datoms\n",
			    eid, aid);
			exit(1);
		}
	}
	mdb_cursor_close(cur);
	mdb_txn_abort(txn);
}

static void
run_one(const cfg_t *c, unsigned psize, result_t *r)
{
	char dir[1024];
	MDB_env *env;
	MDB_dbi eav, ave;
	MDB_txn *txn;
	MDB_envinfo info;
	uint64_t next_eid = 1, nloads = 0;
	double t0;

	snprintf(dir, sizeof(dir), "%s_%u", c->path, psize);
	{
		char cmd[1100];
		snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
		if (system(cmd)) {}
	}
	mkdir(dir, 0775);
	memset(r, 0, sizeof(*r));
	r->psize = psize;
	memset(versions, 0, (c->entities + c->append_txns * c->per_txn + 2)
	    * sizeof(uint32_t));
	total_entities = c->entities;

	open_env(c, psize, dir, &env, &eav, &ave, 1);
	r->maxkey = mdb_env_get_maxkeysize(env);

	/* Bulk load in entity order, as a transaction log import would */
	t0 = now_s();
	while (next_eid <= c->entities) {
		CHECK(mdb_txn_begin(env, NULL, 0, &txn));
		for (uint64_t i = 0; i < c->batch && next_eid <= c->entities; i++)
			add_entity(txn, eav, ave, next_eid++);
		r->load_pages += dirty_pages(txn);
		nloads++;
		CHECK(mdb_txn_commit(txn));
	}
	r->load_s = now_s() - t0;
	r->load_pages /= nloads;

	rng_state = 0xabc0001;
	r->append_ms = write_txns(env, eav, ave, c, c->append_txns, 0,
	    &next_eid, &r->append_p50, &r->append_p99, &r->append_pages) / c->append_txns;
	rng_state = 0xabc0002;
	r->update_ms = write_txns(env, eav, ave, c, c->update_txns, 1,
	    &next_eid, &r->update_p50, &r->update_p99, &r->update_pages) / c->update_txns;

	verify(env, eav, ave, next_eid - 1);
	read_bench(env, eav, ave, c, next_eid - 1, r);

	CHECK(mdb_txn_begin(env, NULL, MDB_RDONLY, &txn));
	CHECK(mdb_stat(txn, eav, &r->eav));
	CHECK(mdb_stat(txn, ave, &r->ave));
	mdb_txn_abort(txn);
	CHECK(mdb_env_info(env, &info));
	r->file_bytes = (uint64_t)(info.me_last_pgno + 1) * psize;
	mdb_env_close(env);
}

static void
usage(const char *p)
{
	fprintf(stderr,
	    "usage: %s [--psizes 4096,8192,16384,32768] [--entities N]\n"
	    "  [--batch N] [--append-txns N] [--update-txns N] [--per-txn N]\n"
	    "  [--lookups N] [--scans N] [--counts N] [--runs N]\n"
	    "  [--mapsize BYTES] [--path PREFIX] [--nosync] [--nometasync] [--no-prefix]\n", p);
	exit(2);
}

int
main(int argc, char **argv)
{
	cfg_t c = {
		.psizes = { 4096, 8192, 16384, 32768 }, .npsizes = 4,
		.entities = 1000000, .batch = 100000,
		.append_txns = 2000, .update_txns = 2000, .per_txn = 10,
		.lookups = 200000, .scans = 2000, .counts = 20000,
		.scan_width = 1000, .count_width = 100000,
		.runs = 3, .path = "testdb_pagesize",
		.mapsize = (size_t)16 << 30,
	};
	result_t res[8];

	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		const char *v = i + 1 < argc ? argv[i + 1] : NULL;
		if (!strcmp(a, "--nosync")) { c.nosync = 1; continue; }
		if (!strcmp(a, "--no-prefix")) { c.noprefix = 1; continue; }
		if (!strcmp(a, "--nometasync")) { c.nometasync = 1; continue; }
		if (!v) usage(argv[0]);
		i++;
		if (!strcmp(a, "--psizes")) {
			char *s = strdup(v), *tok, *save;
			c.npsizes = 0;
			for (tok = strtok_r(s, ",", &save); tok && c.npsizes < 8;
			    tok = strtok_r(NULL, ",", &save))
				c.psizes[c.npsizes++] = (unsigned)strtoul(tok, NULL, 0);
			free(s);
		} else if (!strcmp(a, "--entities")) c.entities = strtoull(v, NULL, 0);
		else if (!strcmp(a, "--batch")) c.batch = strtoull(v, NULL, 0);
		else if (!strcmp(a, "--append-txns")) c.append_txns = strtoull(v, NULL, 0);
		else if (!strcmp(a, "--update-txns")) c.update_txns = strtoull(v, NULL, 0);
		else if (!strcmp(a, "--per-txn")) c.per_txn = strtoull(v, NULL, 0);
		else if (!strcmp(a, "--lookups")) c.lookups = strtoull(v, NULL, 0);
		else if (!strcmp(a, "--scans")) c.scans = strtoull(v, NULL, 0);
		else if (!strcmp(a, "--counts")) c.counts = strtoull(v, NULL, 0);
		else if (!strcmp(a, "--runs")) c.runs = atoi(v);
		else if (!strcmp(a, "--mapsize")) c.mapsize = strtoull(v, NULL, 0);
		else if (!strcmp(a, "--path")) c.path = v;
		else usage(argv[0]);
	}
	if (c.append_txns < 1 || c.update_txns < 1 || c.runs < 1)
		usage(argv[0]);
	versions = calloc(c.entities + c.append_txns * c.per_txn + 2,
	    sizeof(uint32_t));

	printf("entities %" PRIu64 " x %d attrs, load batch %" PRIu64
	    ", %" PRIu64 " append + %" PRIu64 " update txns of %" PRIu64
	    " entities, %s%s\n", c.entities, NATTRS, c.batch, c.append_txns,
	    c.update_txns, c.per_txn, c.nosync ? "NOSYNC" : c.nometasync ? "NOMETASYNC" : "sync commits",
	    c.noprefix ? ", no prefix compression" : "");

	for (int i = 0; i < c.npsizes; i++) {
		run_one(&c, c.psizes[i], &res[i]);
		fprintf(stderr, "  done psize %u\n", c.psizes[i]);
	}

	printf("\n%-34s", "page size");
	for (int i = 0; i < c.npsizes; i++) printf("%12u", res[i].psize);
	printf("\n");
#define ROW(label, fmt, ...) do { printf("%-34s", label); \
	for (int i = 0; i < c.npsizes; i++) { result_t *r = &res[i]; \
		printf(fmt, __VA_ARGS__); } printf("\n"); } while (0)
	ROW("max key size", "%12d", r->maxkey);
	ROW("file size MB", "%12.1f", r->file_bytes / 1048576.0);
	ROW("eav depth", "%12u", r->eav.ms_depth);
	ROW("eav branch pages", "%12zu", r->eav.ms_branch_pages);
	ROW("eav leaf pages", "%12zu", r->eav.ms_leaf_pages);
	ROW("eav overflow pages", "%12zu", r->eav.ms_overflow_pages);
	ROW("ave depth", "%12u", r->ave.ms_depth);
	ROW("ave branch pages", "%12zu", r->ave.ms_branch_pages);
	ROW("ave leaf pages", "%12zu", r->ave.ms_leaf_pages);
	printf("-- writes\n");
	ROW("bulk load s", "%12.2f", r->load_s);
	ROW("append txn ms (mean)", "%12.3f", r->append_ms);
	ROW("append txn ms p50/p99", "%6.2f/%-5.2f", r->append_p50, r->append_p99);
	ROW("update txn ms (mean)", "%12.3f", r->update_ms);
	ROW("update txn ms p50/p99", "%6.2f/%-5.2f", r->update_p50, r->update_p99);
	ROW("load txn written MB", "%12.1f", r->load_pages * r->psize / 1048576.0);
	ROW("append txn pages written", "%12.1f", r->append_pages);
	ROW("append txn KB written", "%12.0f", r->append_pages * r->psize / 1024.0);
	ROW("update txn pages written", "%12.1f", r->update_pages);
	ROW("update txn KB written", "%12.0f", r->update_pages * r->psize / 1024.0);
	printf("-- reads (median of %d runs)\n", c.runs);
	ROW("eav entity fetch us", "%12.3f", r->eav_get_us);
	ROW("ave unique lookup us", "%12.3f", r->ave_get_us);
	ROW("ave range scan ~1k datoms us", "%12.2f", r->ave_scan_us);
	ROW("ave range count ~100k us", "%12.2f", r->ave_count_us);
	ROW("eav range count 1k eids us", "%12.2f", r->eav_count_us);
	ROW("ave walk 1/20 dup list ms", "%12.2f", r->ave_list_ms);
	return 0;
}
