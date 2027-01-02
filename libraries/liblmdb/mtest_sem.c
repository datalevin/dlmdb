#ifdef NDEBUG
#undef NDEBUG
#endif

/* Exercise the real kernel locks, including collisions and process death. */
#include "mdb.c"
#include <assert.h>

#ifdef MDB_USE_SYSV_SEM
#include <sys/wait.h>

static MDB_env *open_env(const char *dir) {
	MDB_env *env;
	assert(mdb_env_create(&env) == 0);
	assert(mdb_env_open(env, dir, MDB_NOTLS, 0600) == 0);
	return env;
}

static void check_transactions(MDB_env *env) {
	MDB_txn *txn;
	assert(mdb_txn_begin(env, NULL, MDB_RDONLY, &txn) == 0);
	mdb_txn_abort(txn);
	assert(mdb_txn_begin(env, NULL, 0, &txn) == 0);
	mdb_txn_abort(txn);
}

static void wait_child(pid_t child) {
	int status;
	assert(waitpid(child, &status, 0) == child);
	assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* A second process must share the locks and leave them live on close. */
static void check_peer(const char *dir, int id) {
	pid_t child = fork();
	assert(child >= 0);
	if (!child) {
		MDB_env *peer = open_env(dir);
		assert(peer->me_txns->mti_semid == id);
		check_transactions(peer);
		mdb_env_close(peer);
		_exit(0);
	}
	wait_child(child);
}

static int crash_writer(const char *dir) {
	int pipefd[2], id;
	pid_t child;
	assert(pipe(pipefd) == 0);
	child = fork();
	assert(child >= 0);
	if (!child) {
		MDB_env *env = open_env(dir);
		MDB_txn *txn;
		close(pipefd[0]);
		assert(mdb_txn_begin(env, NULL, 0, &txn) == 0);
		id = env->me_txns->mti_semid;
		assert(write(pipefd[1], &id, sizeof(id)) == sizeof(id));
		_exit(0);
	}
	close(pipefd[1]);
	wait_child(child);
	assert(read(pipefd[0], &id, sizeof(id)) == sizeof(id));
	close(pipefd[0]);
	return id;
}

static void check_isolation(void) {
	char dir[] = "/tmp/dlmdb-sem-XXXXXX";
	char path[128];
	unsigned base;
	union semun arg;
	unsigned short vals[2] = {3, 4};
	MDB_env *env;
	key_t key;
	int other, id;

	assert(mkdtemp(dir));
	env = open_env(dir);
	base = mdb_sem_base(env->me_txns->mti_semdev, env->me_txns->mti_semino);
	key = mdb_sem_key(base, env->me_txns->mti_semprobe);
	mdb_env_close(env);

	/* Occupy the preferred key without relying on inode allocation. */
	other = semget(key, 2, 0600 | IPC_CREAT | IPC_EXCL);
	assert(other >= 0);
	arg.array = vals;
	assert(semctl(other, 0, SETALL, arg) == 0);
	env = open_env(dir);
	assert(env->me_txns->mti_semid != other);
	check_transactions(env);
	mdb_env_close(env);
	assert(semctl(other, 0, GETVAL) == 3);
	assert(semctl(other, 1, GETVAL) == 4);

	/* Recover the displaced set even after the original key is free. */
	id = crash_writer(dir);
	assert(id != other);
	assert(semctl(other, 0, IPC_RMID) == 0);
	env = open_env(dir);
	assert(env->me_txns->mti_semid == id);
	check_peer(dir, id);
	check_transactions(env);
	mdb_env_close(env);
	assert(semctl(id, 0, GETVAL) < 0 && errno == EINVAL);

	snprintf(path, sizeof(path), "%s/lock.mdb", dir);
	assert(unlink(path) == 0);
	snprintf(path, sizeof(path), "%s/data.mdb", dir);
	assert(unlink(path) == 0);
	assert(rmdir(dir) == 0);
}
#endif

int main(void) {
#ifdef MDB_USE_SYSV_SEM
	check_isolation();
	puts("System V lock isolation and recovery passed");
#endif
	return 0;
}
