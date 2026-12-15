/* Inspect physical leaf layout as well as results visible to cursors. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#define MDB_REBALANCE_COVERAGE 1
#include "mdb.c"
#include <assert.h>

static MDB_env *
open_env(const char *path, unsigned psize)
{
	MDB_env *env;
	assert(!mdb_env_create(&env));
	assert(!mdb_env_set_mapsize(env, 64UL << 20));
	assert(!mdb_env_set_pagesize(env, psize));
	assert(!mdb_env_set_maxdbs(env, 8));
	assert(!mdb_env_open(env, path, MDB_NOSYNC | MDB_NOLOCK, 0600));
	return env;
}

static void
check_pair(MDB_val key, MDB_val data, unsigned k, unsigned d)
{
	char buf[12];
	snprintf(buf, sizeof(buf), "%08u", k);
	assert(key.mv_size == 8 && !memcmp(key.mv_data, buf, 8));
	snprintf(buf, sizeof(buf), "%08u", d);
	assert(data.mv_size == 8 && !memcmp(data.mv_data, buf, 8));
}

enum { KEYS = 79, BATCH = 8 };

/* Grow many lists together so they share outer leaves before promotion.
 * A cursor used directly for rebalancing can lose the just-appended item.
 */
static void
promote(MDB_env *env, unsigned psize, unsigned batch)
{
	MDB_txn *txn, *parent = NULL;
	MDB_dbi db;
	MDB_cursor *writer, *other;
	unsigned limit = psize / 16 + 16;
	char keys[KEYS][9], values[BATCH * 8 + 1];
	const char *name = batch == 1 ? "scalar" : "bulk";

	memset(mdb_rebalance_paths, 0, sizeof(mdb_rebalance_paths));
	assert(!mdb_txn_begin(env, NULL, 0, &txn));
	assert(!mdb_dbi_open(txn, name, MDB_CREATE | MDB_COUNTED | MDB_DUPSORT |
	    MDB_DUPFIXED | MDB_PREFIX_COMPRESSION, &db));
	if (batch > 1) {
		parent = txn;
		assert(!mdb_txn_begin(env, parent, 0, &txn));
	}
	assert(!mdb_cursor_open(txn, db, &writer));
	assert(!mdb_cursor_open(txn, db, &other));
	for (unsigned k = 0; k < KEYS; k++)
		snprintf(keys[k], sizeof(keys[k]), "%08u", k);
	for (unsigned d = 0; d < limit; d += batch) {
		for (unsigned j = 0; j < batch; j++)
			snprintf(values + j * 8, 9, "%08u", d + j);
		for (unsigned j = 0; j < KEYS; j++) {
			unsigned k = (j * 37 + d * 11) % KEYS;
			unsigned neighbor = (k + 1) % KEYS;
			MDB_val key = {8, keys[k]}, nk = {8, keys[neighbor]};
			MDB_val data[2] = {{8, values}, {batch, NULL}}, a, b;
			if (d)
				assert(!mdb_cursor_get(other, &nk, &b, MDB_SET_KEY));
			assert(!mdb_cursor_put(writer, &key, data,
			    MDB_APPENDDUP | (batch == 1 ? 0 : MDB_MULTIPLE)));
			assert(data[1].mv_size == batch);
			assert(!mdb_cursor_get(writer, &a, &b, MDB_GET_CURRENT));
			check_pair(a, b, k, d + batch - 1);
			if (d) {
				assert(!mdb_cursor_get(other, &a, &b, MDB_GET_CURRENT));
				check_pair(a, b, neighbor, 0);
			}
		}
	}
	assert(mdb_rebalance_paths[MDB_RB_MOVE_LEFT] ||
	    mdb_rebalance_paths[MDB_RB_MOVE_RIGHT]);
	assert(mdb_rebalance_paths[MDB_RB_MERGE_LEFT] ||
	    mdb_rebalance_paths[MDB_RB_MERGE_RIGHT]);
	mdb_cursor_close(other);
	mdb_cursor_close(writer);
	assert(!mdb_txn_commit(txn));
	if (parent)
		assert(!mdb_txn_commit(parent));
}

static void
check_promotions(MDB_env *env, unsigned psize, const char *name)
{
	MDB_dbi db;
	MDB_txn *txn;
	MDB_cursor *cur;
	unsigned n = psize / 16 + 16;
	assert(!mdb_txn_begin(env, NULL, MDB_RDONLY, &txn));
	assert(!mdb_dbi_open(txn, name, 0, &db));
	assert(!mdb_cursor_open(txn, db, &cur));
	for (unsigned k = 0; k < KEYS; k++) {
		MDB_val a, b;
		mdb_size_t count;
		assert(!mdb_cursor_get_rank(cur, k * n + n - 1, &a, &b, 0));
		check_pair(a, b, k, n - 1);
		assert(!mdb_cursor_count(cur, &count) && count == n);
	}
	mdb_cursor_close(cur);
	mdb_txn_abort(txn);
}

static void
prefix_inserts(MDB_env *env)
{
	MDB_dbi db;
	MDB_txn *txn;
	MDB_cursor *cur;
	MDB_val key, data = {1, "v"};
	MDB_prefix_stride_cache *cache;
	MDB_prefix_stride_entry *entry;
	MDB_page *mp;
	char text[64];

	assert(!mdb_txn_begin(env, NULL, 0, &txn));
	assert(!mdb_dbi_open(txn, "prefix", MDB_CREATE | MDB_PREFIX_COMPRESSION, &db));
	assert(!mdb_cursor_open(txn, db, &cur));
	cache = &txn->mt_prefix.stride_cache;
	for (unsigned i = 0; i < 18; i++) {
		int n = snprintf(text, sizeof(text), "prefix/%02u", i);
		key = (MDB_val){(size_t)n, text};
		assert(!mdb_cursor_put(cur, &key, &data, 0));
		mp = cur->mc_pg[cur->mc_top];
		assert(MP_PAD(mp) == mdb_prefix_leaf_maxdecoded(mp));
		entry = mdb_prefix_stride_entry_find_slot(cache->entries,
		    cache->capacity, mp->mp_pgno);
		assert(entry && entry->valid == cache->generation);
		assert(entry->count == NUMKEYS(mp));
	}
	/* Simulate a stale vector whose count would match after insertion. */
	entry->count++;
	key = (MDB_val){20, "prefix/longest-value"};
	assert(!mdb_cursor_put(cur, &key, &data, 0));
	assert(!entry->valid && MP_PAD(mp) == key.mv_size);
	assert(MP_PAD(mp) == mdb_prefix_leaf_maxdecoded(mp));
	assert(!mdb_cursor_del(cur, 0));
	assert(entry->valid && MP_PAD(mp) == mdb_prefix_leaf_maxdecoded(mp));
	key = (MDB_val){1, "a"};
	assert(!mdb_cursor_put(cur, &key, &data, 0));
	/* With zero shared bytes, mdb_prefix_leaf_maxdecoded conservatively
	 * includes the prefix header. Check the actual decoded lengths. */
	assert(MP_PAD(mp) == 9);
	for (unsigned i = 0; i <= 18; i++) {
		assert(!mdb_cursor_get(cur, &key, &data, i ? MDB_NEXT : MDB_FIRST));
		assert(key.mv_size == (i ? 9 : 1));
	}
	mdb_cursor_close(cur);
	assert(!mdb_txn_commit(txn));

	/* A cold writer should need only the stored maximum. */
	assert(!mdb_txn_begin(env, NULL, 0, &txn));
	assert(!mdb_cursor_open(txn, db, &cur));
	key = (MDB_val){3, "zzz"};
	assert(!mdb_cursor_put(cur, &key, &data, 0));
	mp = cur->mc_pg[cur->mc_top];
	cache = &txn->mt_prefix.stride_cache;
	entry = mdb_prefix_stride_entry_find_slot(cache->entries,
	    cache->capacity, mp->mp_pgno);
	assert(!entry || entry->valid != cache->generation);
	assert(MP_PAD(mp) == 9);
	mdb_cursor_close(cur);
	mdb_txn_abort(txn);
}

static unsigned
inline_free(MDB_cursor *cur)
{
	MDB_val k, v;
	assert(!mdb_cursor_get(cur, &k, &v, MDB_GET_CURRENT));
	assert(v.mv_size == 1 && !memcmp(v.mv_data, "a", 1));
	MDB_page *sp = cur->mc_xcursor->mx_cursor.mc_pg[0];
	assert(IS_SUBP(sp));
	return SIZELEFT(sp);
}

/* The live cursor must survive both a partial compaction and no movement. */
static void
replace(MDB_env *env)
{
	MDB_txn *txn, *child;
	MDB_dbi db;
	MDB_cursor *cur;
	MDB_val key = {1, "k"}, first = {1, "a"}, old = {3, "old"};
	MDB_val large = {13, "longest-value"}, small = {1, "b"}, v;
	unsigned overhead = NODESIZE + sizeof(indx_t);

	assert(!mdb_txn_begin(env, NULL, 0, &txn));
	assert(!mdb_dbi_open(txn, "eav", MDB_CREATE | MDB_DUPSORT | MDB_COUNTED, &db));
	assert(!mdb_put(txn, db, &key, &first, 0));
	assert(!mdb_put(txn, db, &key, &old, 0));
	assert(!mdb_cursor_open(txn, db, &cur));
	assert(!mdb_cursor_get(cur, &key, &v, MDB_SET));
	assert(!mdb_del_with_hint(txn, db, &key, &old, large.mv_size));
	assert(inline_free(cur) == overhead + EVEN(old.mv_size));
	assert(!mdb_put(txn, db, &key, &large, 0));
	assert(!inline_free(cur));
	assert(!mdb_del_with_hint(txn, db, &key, &large, small.mv_size));
	assert(inline_free(cur) == overhead + EVEN(small.mv_size));
	assert(!mdb_put(txn, db, &key, &small, 0));
	assert(!inline_free(cur));
	assert(!mdb_txn_begin(env, txn, 0, &child));
	assert(!mdb_del_with_hint(child, db, &key, &small, small.mv_size));
	mdb_txn_abort(child);
	assert(!inline_free(cur));
	assert(!mdb_del_with_hint(txn, db, &key, &small, small.mv_size));
	assert(inline_free(cur) == overhead + EVEN(small.mv_size));
	/* An already present replacement must not grow the reservation.
	 * The next ordinary delete reclaims all remaining space. */
	assert(!mdb_put(txn, db, &key, &first, 0));
	assert(!mdb_put(txn, db, &key, &small, 0));
	assert(!inline_free(cur));
	assert(!mdb_del(txn, db, &key, &small));
	assert(!inline_free(cur));
	assert(!mdb_put(txn, db, &key, &small, 0));
	assert(!mdb_del_with_hint(txn, db, &key, &small, SIZE_MAX));
	assert(!inline_free(cur));
	assert(mdb_del_with_hint(txn, db, &key, &small, 1) == MDB_NOTFOUND);
	key = (MDB_val){1, "k"};
	assert(!mdb_del_with_hint(txn, db, &key, &first, 1));
	assert(mdb_get(txn, db, &key, &v) == MDB_NOTFOUND);
	mdb_cursor_close(cur);
	assert(!mdb_txn_commit(txn));
}

int
main(void)
{
	for (unsigned psize = 4096; psize <= 16384; psize *= 4) {
		char dir[] = "./testdb-write-XXXXXX", file[64];
		assert(mkdtemp(dir));
		MDB_env *env = open_env(dir, psize);
		promote(env, psize, 1);
		promote(env, psize, BATCH);
		prefix_inserts(env);
		replace(env);
		mdb_env_close(env);
		env = open_env(dir, psize);
		check_promotions(env, psize, "scalar");
		check_promotions(env, psize, "bulk");
		mdb_env_close(env);
		snprintf(file, sizeof(file), "%s/data.mdb", dir);
		assert(!unlink(file) && !rmdir(dir));
	}
	puts("write optimizations passed at 4 and 16 KiB");
	return 0;
}
