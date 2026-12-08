/* Check visibility, rejection and writer reuse at the publication gate. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "dlmdb.h"
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct gate {
	MDB_env *env;
	MDB_dbi dbi;
	int calls, result;
};

static MDB_val key = {1, "k"};

static void
check_value(MDB_txn *reader, MDB_dbi dbi, const char *expected)
{
	MDB_val value;
	assert(!mdb_get(reader, dbi, &key, &value));
	assert(value.mv_size == strlen(expected));
	assert(!memcmp(value.mv_data, expected, value.mv_size));
}

static int
before_publish(void *ctx)
{
	struct gate *g = ctx;
	MDB_txn *reader;
	++g->calls;
	assert(!mdb_txn_begin(g->env, NULL, MDB_RDONLY, &reader));
	check_value(reader, g->dbi, "old");
	mdb_txn_abort(reader);
	return g->result;
}

int
main(void)
{
	char path[] = "testdb_gate_XXXXXX";
	MDB_txn *txn, *reader, *child;
	MDB_val old = {3, "old"}, next = {3, "new"};
	struct gate g = {0};

	assert(mkdtemp(path));
	assert(!mdb_env_create(&g.env));
	assert(!mdb_env_open(g.env, path, MDB_NOTLS|MDB_NOSYNC, 0600));
	assert(!mdb_txn_begin(g.env, NULL, 0, &txn));
	assert(!mdb_dbi_open(txn, NULL, 0, &g.dbi));
	assert(!mdb_put(txn, g.dbi, &key, &old, 0));
	assert(!mdb_txn_commit(txn));
	assert(!mdb_txn_begin(g.env, NULL, MDB_RDONLY, &reader));

	/* Invalid handles are consumed without running the gate. */
	assert(!mdb_txn_begin(g.env, NULL, MDB_RDONLY, &txn));
	assert(mdb_txn_commit_gated(txn, before_publish, &g) == EINVAL);
	assert(!mdb_txn_begin(g.env, NULL, 0, &txn));
	assert(!mdb_txn_begin(g.env, txn, 0, &child));
	assert(mdb_txn_commit_gated(child, before_publish, &g) == EINVAL);
	mdb_txn_abort(txn);
	assert(!g.calls);

	/* Empty writers and dirty writers propagate the callback result. */
	g.result = ECANCELED;
	assert(!mdb_txn_begin(g.env, NULL, 0, &txn));
	assert(mdb_txn_commit_gated(txn, before_publish, &g) == g.result);
	assert(!mdb_txn_begin(g.env, NULL, 0, &txn));
	assert(!mdb_put(txn, g.dbi, &key, &next, 0));
	assert(mdb_txn_commit_gated(txn, before_publish, &g) == g.result);
	assert(g.calls == 2);

	assert(!mdb_txn_begin(g.env, NULL, 0, &txn));
	check_value(txn, g.dbi, "old");
	assert(!mdb_put(txn, g.dbi, &key, &next, 0));
	g.result = 0;
	assert(!mdb_txn_commit_gated(txn, before_publish, &g));
	assert(g.calls == 3);
	check_value(reader, g.dbi, "old");
	mdb_txn_abort(reader);
	assert(!mdb_txn_begin(g.env, NULL, MDB_RDONLY, &reader));
	check_value(reader, g.dbi, "new");
	mdb_txn_abort(reader);
	mdb_env_close(g.env);
	assert(!chdir(path));
	assert(!unlink("data.mdb"));
	assert(!unlink("lock.mdb"));
	assert(!chdir(".."));
	assert(!rmdir(path));
	return 0;
}
