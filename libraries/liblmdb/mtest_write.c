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

static MDB_val
dup_number(char *buf, unsigned n)
{
	snprintf(buf, 9, "%08u", n);
	return (MDB_val){8, buf};
}

static void
check_root(MDB_cursor *cur, unsigned leaves, int embedded)
{
	MDB_val key = {3, "ave"}, data;
	MDB_node *node;
	MDB_page *root;
	MDB_db *db;

	assert(!mdb_cursor_get(cur, &key, &data, MDB_SET));
	node = NODEPTR(cur->mc_pg[cur->mc_top], cur->mc_ki[cur->mc_top]);
	db = &cur->mc_xcursor->mx_db;
	root = mdb_duproot(node);
	assert(db->md_leaf_pages == leaves);
	assert(db->md_branch_pages == (leaves > 1 && !embedded));
	assert((db->md_root == P_DUPROOT) == embedded);
	assert((root != NULL) == embedded);
	if (root) {
		assert(IS_BRANCH(root) && IS_SUBP(root) && NUMKEYS(root) == leaves);
		assert(cur->mc_xcursor->mx_cursor.mc_pg[0] == root);
		assert(MP_UPPER(root) >= MP_LOWER(root));
	}
}

/* Force the exact transitions using append-filled LEAF2 pages. The
 * odd-length key also exercises unaligned branch headers and counts. */
static void
duplicate_roots(unsigned psize, unsigned flags)
{
	char dir[] = "./testdb-root-XXXXXX", copy[] = "./testdb-compact-XXXXXX";
	char file[64], buf[9];
	unsigned cap = (psize - PAGEHDRSZ) / 8, n = 3 * cap + 1;
	MDB_env *env;
	MDB_txn *txn, *child;
	MDB_dbi db;
	MDB_cursor *cur, *peer;
	MDB_val key = {3, "ave"}, v, k, d;
	MDB_stat st;

	assert(mkdtemp(dir) && mkdtemp(copy));
	env = open_env(dir, psize);
	assert(!mdb_txn_begin(env, NULL, 0, &txn));
	assert(!mdb_dbi_open(txn, "roots", MDB_CREATE | MDB_DUPFIXED |
	    MDB_DUPSORT | flags, &db));
	assert(!mdb_cursor_open(txn, db, &cur));
	for (unsigned i = 0; i < n; ++i) {
		v = dup_number(buf, i);
		assert(!mdb_cursor_put(cur, &key, &v, MDB_APPENDDUP));
		if (i && i % cap == 0)
			check_root(cur, i / cap + 1, 1);
	}
	assert(!mdb_txn_commit(txn));
	assert(!mdb_env_copy2(env, copy, MDB_CP_COMPACT));

	assert(!mdb_txn_begin(env, NULL, 0, &txn));
	assert(!mdb_cursor_open(txn, db, &cur));
	assert(!mdb_cursor_open(txn, db, &peer));
	check_root(cur, 4, 1);
	check_root(peer, 4, 1);
	assert(!mdb_txn_begin(env, txn, 0, &child));
	v = dup_number(buf, cap);
	assert(!mdb_del(child, db, &key, &v));
	mdb_txn_abort(child);
	v = dup_number(buf, cap);
	assert(!mdb_cursor_get(cur, &key, &v, MDB_GET_BOTH));
	key = (MDB_val){3, "ave"};
	for (unsigned i = n; i <= 4 * cap; ++i) {
		v = dup_number(buf, i);
		assert(!mdb_cursor_put(cur, &key, &v, MDB_APPENDDUP));
	}
	check_root(cur, 5, 0);
	assert(!mdb_cursor_get(peer, &k, &d, MDB_GET_CURRENT));
	v = dup_number(buf, 0);
	assert(!memcmp(d.mv_data, v.mv_data, 8));
	assert(!mdb_cursor_get(peer, &k, &d, MDB_LAST_DUP));
	v = dup_number(buf, 4 * cap);
	assert(!memcmp(d.mv_data, v.mv_data, 8));
	assert(!mdb_txn_commit(txn));

	assert(!mdb_txn_begin(env, NULL, 0, &txn));
	assert(!mdb_cursor_open(txn, db, &cur));
	/* Shrinking back to four leaves keeps the separate root, so a tree
	 * hovering at the limit does not trade a page on every update. It
	 * moves inline once three children remain. */
	pgno_t kept = P_INVALID;
	for (unsigned i = 4 * cap; i >= 32; --i) {
		v = dup_number(buf, i);
		assert(!mdb_del(txn, db, &key, &v));
		if (i == 3 * cap) {
			check_root(cur, 4, 0);
			kept = cur->mc_xcursor->mx_db.md_root;
		} else if (i < 3 * cap && kept != P_INVALID) {
			k = key;
			assert(!mdb_cursor_get(cur, &k, &d, MDB_SET));
			if (cur->mc_xcursor->mx_db.md_leaf_pages == 4)
				assert(cur->mc_xcursor->mx_db.md_root == kept);
		}
		if (i == 2 * cap)
			check_root(cur, 3, 1);
	}
	check_root(cur, 1, 0);
	assert(!mdb_txn_commit(txn));
	mdb_env_close(env);

	env = open_env(copy, psize);
	assert(!mdb_txn_begin(env, NULL, 0, &txn));
	assert(!mdb_dbi_open(txn, "roots", 0, &db));
	assert(!mdb_cursor_open(txn, db, &cur));
	check_root(cur, 4, 1);
	for (unsigned i = 0; i < n; ++i) {
		v = dup_number(buf, i);
		if (flags & MDB_COUNTED)
			assert(!mdb_cursor_get_rank(cur, i, &k, &d, 0));
		else
			assert(!mdb_cursor_get(cur, &k, &d, i ? MDB_NEXT_DUP : MDB_FIRST));
		assert(d.mv_size == 8 && !memcmp(d.mv_data, v.mv_data, 8));
	}
	assert(!mdb_del(txn, db, &key, NULL));
	assert(!mdb_stat(txn, db, &st));
	assert(!st.ms_entries && !st.ms_branch_pages && !st.ms_leaf_pages);
	assert(!mdb_txn_commit(txn));
	mdb_env_close(env);
	snprintf(file, sizeof(file), "%s/data.mdb", dir);
	assert(!unlink(file) && !rmdir(dir));
	snprintf(file, sizeof(file), "%s/data.mdb", copy);
	assert(!unlink(file) && !rmdir(copy));
}

/* An owner with no space for the directory must stay a single leaf.
 * Once some keys are removed, the next update can reclaim the root. */
static void
crowded_root(MDB_env *env, unsigned psize)
{
	MDB_txn *txn;
	MDB_cursor *cur, *peer;
	MDB_dbi db;
	char buf[9], keybuf[9];
	MDB_val key = {3, "ave"}, v, k, d;
	unsigned cap = (psize - PAGEHDRSZ) / 8;

	assert(!mdb_txn_begin(env, NULL, 0, &txn));
	assert(!mdb_dbi_open(txn, "crowded", MDB_CREATE | MDB_DUPFIXED |
	    MDB_DUPSORT | MDB_COUNTED, &db));
	assert(!mdb_cursor_open(txn, db, &cur));
	for (unsigned i = 0; i < cap; ++i) {
		v = dup_number(buf, i);
		assert(!mdb_cursor_put(cur, &key, &v, MDB_APPENDDUP));
	}
	for (unsigned i = 0; SIZELEFT(cur->mc_pg[0]) >= DUPROOT_SIZE; ++i) {
		k = dup_number(keybuf, i);
		assert(!mdb_cursor_put(cur, &k, &v, 0));
		assert(cur->mc_top == 0);
	}
	v = dup_number(buf, cap);
	assert(!mdb_cursor_put(cur, &key, &v, MDB_APPENDDUP));
	check_root(cur, 2, 0);
	assert(cur->mc_top == 0);
	assert(!mdb_txn_commit(txn));

	assert(!mdb_txn_begin(env, NULL, 0, &txn));
	assert(!mdb_cursor_open(txn, db, &cur));
	assert(!mdb_cursor_open(txn, db, &peer));
	check_root(peer, 2, 0);
	for (unsigned i = 0; i < 8; ++i) {
		k = dup_number(keybuf, i);
		assert(!mdb_del(txn, db, &k, NULL));
	}
	v = dup_number(buf, cap + 1);
	assert(!mdb_cursor_put(cur, &key, &v, MDB_APPENDDUP));
	check_root(cur, 2, 1);
	assert(!mdb_cursor_get(peer, &k, &d, MDB_LAST_DUP));
	assert(d.mv_size == 8 && !memcmp(d.mv_data, v.mv_data, 8));
	assert(!mdb_txn_commit(txn));

	assert(!mdb_txn_begin(env, NULL, 0, &txn));
	assert(!mdb_drop(txn, db, 1));
	assert(!mdb_txn_commit(txn));
}

/* A full inline root (four counted children, 8-byte separators) has no
 * spare byte. A separator that grows anyway must move the root to a page
 * rather than split it in place, since an inline root has no page number. */
static void
grown_separator(MDB_env *env, unsigned psize)
{
	MDB_txn *txn;
	MDB_cursor *cur, *sub;
	MDB_dbi db;
	MDB_val key = {3, "ave"}, v, d;
	MDB_page *mini;
	char buf[9], wide[10];
	unsigned cap = (psize - PAGEHDRSZ) / 8, n = 3 * cap + 1, seen = 1;

	assert(!mdb_txn_begin(env, NULL, 0, &txn));
	assert(!mdb_dbi_open(txn, "grown", MDB_CREATE | MDB_DUPFIXED |
	    MDB_DUPSORT | MDB_COUNTED, &db));
	assert(!mdb_cursor_open(txn, db, &cur));
	for (unsigned i = 0; i < n; ++i) {
		v = dup_number(buf, i);
		assert(!mdb_cursor_put(cur, &key, &v, MDB_APPENDDUP));
	}
	check_root(cur, 4, 1);
	sub = &cur->mc_xcursor->mx_cursor;
	mini = sub->mc_pg[0];
	assert(SIZELEFT(mini) == 0);

	sub->mc_top = 0;
	sub->mc_ki[0] = 1;
	memcpy(wide, NODEKEY(mini, NODEPTR(mini, 1)), 8);
	wide[8] = wide[9] = 0;
	v = (MDB_val){sizeof(wide), wide};
	assert(!mdb_update_key(sub, &v));
	sub->mc_top = 1;
	assert(sub->mc_db->md_root != P_DUPROOT);
	assert(sub->mc_pg[0] != mini && !IS_SUBP(sub->mc_pg[0]));
	assert(MP_PGNO(sub->mc_pg[0]) == sub->mc_db->md_root);
	assert(NUMKEYS(sub->mc_pg[0]) == 4);
	assert(NODEKSZ(NODEPTR(sub->mc_pg[0], 1)) == sizeof(wide));

	/* Walk the leaves through the new root page. */
	sub->mc_ki[0] = 0;
	assert(!mdb_cursor_get(cur, &key, &d, MDB_FIRST_DUP));
	while (!mdb_cursor_get(cur, &key, &d, MDB_NEXT_DUP))
		seen++;
	assert(seen == n);
	assert(sub->mc_db->md_root != P_DUPROOT && !IS_SUBP(sub->mc_pg[0]));
	mdb_txn_abort(txn);
}

/* Empty v2 and v3 stores differ only in the meta version. Exercise a
 * would-be inline root, then check that even compaction preserves v2. */
static void
legacy_roots(void)
{
	char dir[] = "./testdb-v2-XXXXXX", copy[] = "./testdb-v2copy-XXXXXX";
	char file[64], buf[9];
	const uint32_t version = MDB_DATA_VERSION_LEGACY;
	const unsigned psize = 4096;
	MDB_env *env;
	MDB_txn *txn;
	MDB_cursor *cur;
	MDB_dbi db;
	MDB_val key = {3, "ave"}, v;
	FILE *data;

	assert(mkdtemp(dir) && mkdtemp(copy));
	env = open_env(dir, psize);
	assert(env->me_metas[0]->mm_version == MDB_DATA_VERSION);
	mdb_env_close(env);
	snprintf(file, sizeof(file), "%s/data.mdb", dir);
	data = fopen(file, "r+b");
	assert(data);
	for (unsigned i = 0; i < NUM_METAS; ++i) {
		long off = i * psize + PAGEHDRSZ + offsetof(MDB_meta, mm_version);
		assert(!fseek(data, off, SEEK_SET));
		assert(fwrite(&version, sizeof(version), 1, data) == 1);
	}
	assert(!fclose(data));
	env = open_env(dir, psize);
	assert(!mdb_txn_begin(env, NULL, 0, &txn));
	assert(!mdb_dbi_open(txn, "roots", MDB_CREATE | MDB_DUPSORT |
	    MDB_DUPFIXED | MDB_COUNTED, &db));
	assert(!mdb_cursor_open(txn, db, &cur));
	for (unsigned i = 0; i < 600; ++i) {
		v = dup_number(buf, i);
		assert(!mdb_cursor_put(cur, &key, &v, MDB_APPENDDUP));
	}
	check_root(cur, 2, 0);
	assert(!mdb_txn_commit(txn));
	assert(!mdb_env_copy2(env, copy, MDB_CP_COMPACT));
	mdb_env_close(env);
	assert(!unlink(file) && !rmdir(dir));

	env = open_env(copy, psize);
	assert(env->me_metas[0]->mm_version == version);
	assert(!mdb_txn_begin(env, NULL, MDB_RDONLY, &txn));
	assert(!mdb_dbi_open(txn, "roots", 0, &db));
	assert(!mdb_cursor_open(txn, db, &cur));
	check_root(cur, 2, 0);
	v = dup_number(buf, 599);
	assert(!mdb_cursor_get(cur, &key, &v, MDB_GET_BOTH));
	mdb_txn_abort(txn);
	mdb_env_close(env);
	snprintf(file, sizeof(file), "%s/data.mdb", copy);
	assert(!unlink(file) && !rmdir(copy));
}

int
main(void)
{
	legacy_roots();
	for (unsigned psize = 4096; psize <= 16384; psize *= 4) {
		char dir[] = "./testdb-write-XXXXXX", file[64];
		assert(mkdtemp(dir));
		MDB_env *env = open_env(dir, psize);
		duplicate_roots(psize, 0);
		duplicate_roots(psize, MDB_COUNTED | MDB_PREFIX_COMPRESSION);
		crowded_root(env, psize);
		grown_separator(env, psize);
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
