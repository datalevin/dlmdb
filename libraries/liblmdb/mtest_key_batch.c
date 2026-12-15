/* Ordered exact lookups must preserve every binding for a matched key. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "dlmdb.h"
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(call) assert((call) == MDB_SUCCESS)

static MDB_env *
open_env(void)
{
	MDB_env *env;
	CHECK(mdb_env_create(&env));
	CHECK(mdb_env_set_mapsize(env, 16u << 20));
	CHECK(mdb_env_open(env, NULL, MDB_INMEMORY | MDB_NOTLS, 0600));
	return env;
}

/* Use a non-power-of-two count, missing groups on both sides of hits,
 * and enough keys for several leaves. Compare with a full cursor walk. */
static void
check_layout(unsigned flags)
{
	enum { N = 4097, REQUESTS = N * 3 };
	static unsigned char bytes[N][8];
	static unsigned int ids[N];
	static MDB_val keys[N], requests[REQUESTS];
	unsigned char seen[REQUESTS] = {0};
	MDB_env *env = open_env();
	MDB_txn *txn;
	MDB_dbi dbi;
	MDB_cursor *cur, *ref;
	MDB_key_batch *batch;
	MDB_dup_projector *projector = NULL;
	MDB_val first = {1, "a"}, last = {1, "z"}, k, v;

	CHECK(mdb_txn_begin(env, NULL, 0, &txn));
	CHECK(mdb_dbi_open(txn, NULL, flags, &dbi));
	for (unsigned int i = 0; i < N; i++) {
		ids[i] = 3457 * i;
		for (unsigned j = 0; j < 4; j++)
			bytes[i][7-j] = (unsigned char)(ids[i] >> (8*j));
		keys[i] = (flags & MDB_INTEGERKEY) ?
		    (MDB_val){sizeof(ids[i]), &ids[i]} : (MDB_val){8, bytes[i]};
		if (i % 4) {
			CHECK(mdb_put(txn, dbi, &keys[i], &first, 0));
			if (flags & MDB_DUPSORT)
				CHECK(mdb_put(txn, dbi, &keys[i], &last, 0));
		}
	}
	CHECK(mdb_txn_commit(txn));
	CHECK(mdb_txn_begin(env, NULL, MDB_RDONLY, &txn));
	CHECK(mdb_cursor_open(txn, dbi, &cur));
	CHECK(mdb_cursor_open(txn, dbi, &ref));
	if (flags & MDB_DUPSORT)
		CHECK(mdb_dup_projector_create(&projector, &last, 1));
	for (size_t i = 0; i < REQUESTS; i++)
		requests[i] = keys[(i * 997) % N];
	CHECK(mdb_key_batch_create(&batch, cur, requests, REQUESTS));
	int rc = mdb_cursor_get(ref, &k, NULL, MDB_FIRST);
	while (!rc) {
		const size_t *indices;
		size_t count;
		MDB_val actual;
		CHECK(mdb_key_batch_next(batch, &actual, &v, &indices, &count));
		assert(!mdb_cmp(txn, dbi, &actual, &k));
		assert(v.mv_size == 1 && !memcmp(v.mv_data, "a", 1));
		assert(count == 3);
		for (size_t j = 0; j < count; j++) {
			size_t pos = indices[j];
			assert(pos < REQUESTS && !seen[pos]);
			assert(!j || pos > indices[j-1]);
			assert(!mdb_cmp(txn, dbi, &requests[pos], &k));
			seen[pos] = 1;
		}
		if (projector) {
			unsigned char present;
			CHECK(mdb_cursor_project_dup(cur, projector, &v, &present));
			assert(present && v.mv_size == 1 && !memcmp(v.mv_data, "z", 1));
			CHECK(mdb_cursor_get(cur, &actual, &v, MDB_NEXT_DUP));
			assert(v.mv_size == 1 && !memcmp(v.mv_data, "z", 1));
		}
		rc = mdb_cursor_get(ref, &k, NULL, MDB_NEXT_NODUP);
	}
	assert(rc == MDB_NOTFOUND);
	for (int i = 0; i < 2; i++)
		assert(mdb_key_batch_next(batch, NULL, NULL, NULL, NULL)
		    == MDB_NOTFOUND);
	for (size_t i = 0; i < REQUESTS; i++) {
		size_t id = (i * 997) % N;
		assert(seen[i] == (id % 4 != 0));
		assert(requests[i].mv_data == keys[id].mv_data);
	}
	mdb_key_batch_destroy(batch);
	mdb_dup_projector_destroy(projector);
	mdb_cursor_close(cur);
	mdb_cursor_close(ref);
	mdb_txn_abort(txn);
	mdb_env_close(env);
}

/* Comparator-equivalent requests may have different lengths and bytes. */
static int
compare_initial(const MDB_val *a, const MDB_val *b)
{
	return *(unsigned char *)a->mv_data - *(unsigned char *)b->mv_data;
}

static void
check_groups(void)
{
	MDB_env *env = open_env();
	MDB_txn *txn;
	MDB_dbi dbi;
	MDB_cursor *cur;
	MDB_key_batch *batch;
	MDB_val a = {1, "a"}, b = {1, "b"}, c = {1, "c"}, k, v;
	MDB_val input[] = {c, {2, "ab"}, b, a, {3, "cab"}};
	const size_t *indices;
	size_t count;

	CHECK(mdb_txn_begin(env, NULL, 0, &txn));
	CHECK(mdb_dbi_open(txn, NULL, 0, &dbi));
	CHECK(mdb_set_compare(txn, dbi, compare_initial));
	CHECK(mdb_put(txn, dbi, &a, &c, 0));
	CHECK(mdb_put(txn, dbi, &c, &a, 0));
	CHECK(mdb_cursor_open(txn, dbi, &cur));
	assert(mdb_key_batch_create(&batch, cur, input, 5) == MDB_INCOMPATIBLE);
	assert(!batch);
	mdb_cursor_close(cur);
	CHECK(mdb_txn_commit(txn));
	CHECK(mdb_txn_begin(env, NULL, MDB_RDONLY, &txn));
	CHECK(mdb_cursor_open(txn, dbi, &cur));
	CHECK(mdb_key_batch_create(&batch, cur, input, 5));
	CHECK(mdb_key_batch_next(batch, &k, &v, &indices, &count));
	assert(count == 2 && indices[0] == 1 && indices[1] == 3);
	assert(k.mv_size == 2 && k.mv_data == input[1].mv_data);
	assert(v.mv_size == 1 && !memcmp(v.mv_data, "c", 1));
	CHECK(mdb_key_batch_next(batch, NULL, NULL, NULL, &count));
	assert(count == 2 && indices[0] == 1 && indices[1] == 3);
	CHECK(mdb_cursor_get(cur, &k, &v, MDB_GET_CURRENT));
	assert(k.mv_size == 1 && !memcmp(k.mv_data, "c", 1));
	assert(mdb_key_batch_next(batch, &k, NULL, NULL, NULL) == MDB_NOTFOUND);
	mdb_key_batch_destroy(batch);

	MDB_val sorted[] = {a, a, b, c};
	CHECK(mdb_key_batch_create(&batch, cur, sorted, 4));
	CHECK(mdb_key_batch_next(batch, &k, NULL, &indices, &count));
	assert(count == 2 && indices[0] == 0 && indices[1] == 1);
	CHECK(mdb_key_batch_next(batch, &k, NULL, &indices, &count));
	assert(count == 1 && indices[0] == 3);
	mdb_key_batch_destroy(batch);
	CHECK(mdb_key_batch_create(&batch, cur, NULL, 0));
	assert(mdb_key_batch_next(batch, &k, NULL, NULL, NULL) == MDB_NOTFOUND);
	mdb_key_batch_destroy(batch);

	/* Repeated misses are skipped, even when there are no hits. */
	MDB_val missing[] = {b, b, b};
	CHECK(mdb_key_batch_create(&batch, cur, missing, 3));
	assert(mdb_key_batch_next(batch, &k, NULL, NULL, NULL) == MDB_NOTFOUND);
	mdb_key_batch_destroy(batch);

	MDB_val bad = {0, "a"};
	assert(mdb_key_batch_create(&batch, cur, &bad, 1) == MDB_BAD_VALSIZE);
	bad = (MDB_val){1, NULL};
	assert(mdb_key_batch_create(&batch, cur, &bad, 1) == EINVAL);
	bad.mv_size = (size_t)mdb_env_get_maxkeysize(env) + 1;
	assert(mdb_key_batch_create(&batch, cur, &bad, 1) == MDB_BAD_VALSIZE);
	assert(mdb_key_batch_create(&batch, cur, NULL, 1) == EINVAL);
	assert(mdb_key_batch_create(&batch, cur, input, SIZE_MAX) == EINVAL);
	assert(!batch);
	mdb_key_batch_destroy(NULL);

	CHECK(mdb_key_batch_create(&batch, cur, &a, 1));
	CHECK(mdb_env_set_interrupt(env, 1));
	assert(mdb_key_batch_next(batch, &k, NULL, NULL, NULL) == EINTR);
	CHECK(mdb_env_set_interrupt(env, 0));
	assert(mdb_key_batch_next(batch, &k, NULL, NULL, NULL) == MDB_BAD_TXN);
	mdb_key_batch_destroy(batch);
	mdb_cursor_close(cur);
	mdb_txn_abort(txn);
	mdb_env_close(env);
}

int
main(void)
{
	check_groups();
	check_layout(0);
	check_layout(MDB_REVERSEKEY);
	check_layout(MDB_INTEGERKEY);
	check_layout(MDB_PREFIX_COMPRESSION | MDB_COUNTED | MDB_DUPSORT);
	check_layout(MDB_DUPFIXED | MDB_DUPSORT);
	puts("sorted key batch tests passed");
	return 0;
}
