# Makefile for liblmdb (Lightning memory-mapped database library).

########################################################################
# Configuration. The compiler options must enable threaded compilation.
#
# Preprocessor macros (for CPPFLAGS) of interest...
# Note that the defaults should already be correct for most
# platforms; you should not need to change any of these.
# Read their descriptions in mdb.c if you do:
#
# - MDB_USE_POSIX_MUTEX, MDB_USE_POSIX_SEM, MDB_USE_SYSV_SEM
# - MDB_DSYNC
# - MDB_FDATASYNC
# - MDB_FDATASYNC_WORKS
# - MDB_USE_PWRITEV
# - MDB_USE_ROBUST
#
# There may be other macros in mdb.c of interest. You should
# read mdb.c before changing any of them.
#
CC	= gcc
AR	= ar
W	= -W -Wall -Wno-unused-parameter -Wbad-function-cast -Wuninitialized
THREADS = -pthread
OPT = -O2 -g
CFLAGS	= $(THREADS) $(OPT) $(W) $(XCFLAGS)
LDLIBS	=
SOLIBS	=
SOEXT	= .so
prefix	?= /usr/local
exec_prefix = $(prefix)
bindir = $(exec_prefix)/bin
libdir = $(exec_prefix)/lib
includedir = $(prefix)/include
datarootdir = $(prefix)/share
mandir = $(datarootdir)/man

########################################################################

IHDRS	= dlmdb.h
LIBS	= libdlmdb.a
SHLIBS	= libdlmdb$(SOEXT)
ILIBS	= $(LIBS) $(SHLIBS)
LINKLIBS	= $(LIBS)
IPROGS	= dlmdb_stat dlmdb_copy dlmdb_dump dlmdb_load dlmdb_drop
IDOCS	= mdb_stat.1 mdb_copy.1 mdb_dump.1 mdb_load.1 mdb_drop.1
PROGS	= $(IPROGS) mtest mtest2 mtest3 mtest4 mtest5 mtest_count mtest_prefix mtest_prefix_rebalance mtest_prefix_generation mtest_write mtest_reader mtest_cursor_reuse mtest_copy mtest_sem mtest_commit_gate mtest_inmem mtest_leaf2 mtest_overflow mtest_memory mtest_dup_projection mtest_key_batch count_bench compress_bench cursor_reuse_bench sample_bench dup_iter_bench dup_projection_bench leaf2_bench inmem_bench startup_bench seek_bench pagesize_bench

all:	$(ILIBS) $(PROGS)

install: $(ILIBS) $(IPROGS) $(IHDRS)
	mkdir -p $(DESTDIR)$(bindir)
	mkdir -p $(DESTDIR)$(libdir)
	mkdir -p $(DESTDIR)$(includedir)
	mkdir -p $(DESTDIR)$(mandir)/man1
	for f in $(IPROGS); do cp $$f $(DESTDIR)$(bindir); done
	for f in $(ILIBS); do cp $$f $(DESTDIR)$(libdir); done
	for f in $(IHDRS); do cp $$f $(DESTDIR)$(includedir); done
	for f in $(IDOCS); do cp $$f $(DESTDIR)$(mandir)/man1/dl$$f; done

clean:
	rm -rf $(PROGS) *.[ao] *.[ls]o *~ testdb

test:	all
	rm -rf testdb && mkdir testdb
	./mtest && ./dlmdb_stat -L testdb
	./mtest2
	./mtest3
	./mtest4
	./mtest5
	rm -rf testdb_prefix*
	./mtest_prefix
	./mtest_prefix_rebalance
	./mtest_prefix_generation
	./mtest_write
	./mtest_reader
	./mtest_cursor_reuse
	./mtest_copy
	./mtest_sem
	./mtest_commit_gate
	./mtest_inmem
	rm -rf testdb_count*
	./mtest_count
	./mtest_leaf2
	./mtest_overflow
	./mtest_memory
	./mtest_dup_projection
	./mtest_key_batch

libdlmdb.a:	mdb.o midl.o
	$(AR) rs $@ mdb.o midl.o

libdlmdb$(SOEXT):	mdb.lo midl.lo
#	$(CC) $(LDFLAGS) -pthread -shared -Wl,-Bsymbolic -o $@ mdb.o midl.o $(SOLIBS)
	$(CC) $(LDFLAGS) -pthread -shared -o $@ mdb.lo midl.lo $(SOLIBS)

dlmdb_stat: mdb_stat.o $(LINKLIBS)
dlmdb_copy: mdb_copy.o $(LINKLIBS)
dlmdb_dump: mdb_dump.o $(LINKLIBS)
dlmdb_load: mdb_load.o $(LINKLIBS)
dlmdb_drop: mdb_drop.o $(LINKLIBS)
$(IPROGS):
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@
mtest:  mtest.o $(LINKLIBS)
mtest2:	mtest2.o $(LINKLIBS)
mtest3:	mtest3.o $(LINKLIBS)
mtest4:	mtest4.o $(LINKLIBS)
mtest5:	mtest5.o $(LINKLIBS)
mtest_count:	mtest_count.o $(LINKLIBS)
mtest_key_batch: mtest_key_batch.o $(LINKLIBS)
mtest_prefix:	mtest_prefix.o $(LINKLIBS)
# Include the production prefix regressions with test-only rebalance counters.
mtest_prefix_rebalance: mtest_prefix_rebalance.c mtest_prefix.c mdb.c dlmdb.h midl.h midl.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) mtest_prefix_rebalance.c midl.o $(LDLIBS) -o $@
# This white-box regression includes mdb.c to exercise generation wraparound.
mtest_prefix_generation: mtest_prefix_generation.c mdb.c dlmdb.h midl.h midl.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) mtest_prefix_generation.c midl.o $(LDLIBS) -o $@
# Verify promotion fixups, prefix metadata and inline duplicate space.
mtest_write: mtest_write.c mdb.c dlmdb.h midl.h midl.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) mtest_write.c midl.o $(LDLIBS) -o $@
# Inspect reader boundaries and allocated page numbers during reclamation.
mtest_reader: mtest_reader.c mdb.c dlmdb.h midl.h midl.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) mtest_reader.c midl.o $(LDLIBS) -o $@
# Compare reused cursor paths against fresh root searches.
mtest_cursor_reuse: mtest_cursor_reuse.c mdb.c dlmdb.h midl.h midl.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) mtest_cursor_reuse.c midl.o $(LDLIBS) -o $@
# Verify the actual prepared reader, metadata and page bounds.
mtest_copy: mtest_copy.c mdb.c dlmdb.h midl.h midl.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) mtest_copy.c midl.o $(LDLIBS) -o $@
mtest_sem: mtest_sem.c mdb.c dlmdb.h midl.h midl.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) mtest_sem.c midl.o $(LDLIBS) -o $@
mtest_commit_gate: mtest_commit_gate.o $(LINKLIBS)
mtest_inmem:	mtest_inmem.o $(LINKLIBS)
mtest_leaf2:	mtest_leaf2.o $(LINKLIBS)
mtest_overflow:	mtest_overflow.o $(LINKLIBS)
# Include both engine sources so every heap allocation is tracked.
mtest_memory: mtest_memory.c mdb.c midl.c mdb_dump.c dlmdb.h midl.h
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) mtest_memory.c $(LDLIBS) -o $@
count_bench:	count_bench.o $(LINKLIBS)
compress_bench:	compress_bench.o $(LINKLIBS)
# Include both root-fallback and ancestor-reuse paths for paired timings.
cursor_reuse_bench: cursor_reuse_bench.c mdb.c dlmdb.h midl.h midl.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) cursor_reuse_bench.c midl.o $(LDLIBS) -o $@
sample_bench:	sample_bench.o $(LINKLIBS)
dup_iter_bench:	dup_iter_bench.o $(LINKLIBS)
leaf2_bench:	leaf2_bench.o $(LINKLIBS)
inmem_bench:	inmem_bench.o $(LINKLIBS)
startup_bench:	startup_bench.o $(LINKLIBS)
seek_bench:	seek_bench.o $(LINKLIBS)
# Includes mdb.c to count each commit's dirty (written) pages.
pagesize_bench: pagesize_bench.c mdb.c dlmdb.h midl.h midl.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) pagesize_bench.c midl.o $(LDLIBS) -o $@
mtest6:	mtest6.o $(LINKLIBS)
mplay:	mplay.o $(LINKLIBS)

mdb.o: mdb.c dlmdb.h midl.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -c mdb.c

midl.o: midl.c midl.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -c midl.c

mdb.lo: mdb.c dlmdb.h midl.h
	$(CC) $(CFLAGS) -fPIC $(CPPFLAGS) -c mdb.c -o $@

midl.lo: midl.c midl.h
	$(CC) $(CFLAGS) -fPIC $(CPPFLAGS) -c midl.c -o $@

%:	%.o
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

%.o:	%.c dlmdb.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $<

COV_FLAGS=-fprofile-arcs -ftest-coverage
COV_OBJS=xmdb.o xmidl.o

coverage: xmtest
	for i in mtest*.c [0-9]*.c; do j=`basename \$$i .c`; $(MAKE) $$j.o; \
		gcc -o x$$j $$j.o $(COV_OBJS) -pthread $(COV_FLAGS); \
		rm -rf testdb; mkdir testdb; ./x$$j; done
	gcov xmdb.c
	gcov xmidl.c

xmtest:	mtest.o xmdb.o xmidl.o
	gcc -o xmtest mtest.o xmdb.o xmidl.o -pthread $(COV_FLAGS)

xmdb.o: mdb.c dlmdb.h midl.h
	$(CC) $(CFLAGS) -fPIC $(CPPFLAGS) -O0 $(COV_FLAGS) -c mdb.c -o $@

xmidl.o: midl.c midl.h
	$(CC) $(CFLAGS) -fPIC $(CPPFLAGS) -O0 $(COV_FLAGS) -c midl.c -o $@

# Verify selective prefix reconstruction and ordinary-cursor equivalence.
mtest_dup_projection: mtest_dup_projection.c mdb.c dlmdb.h midl.h midl.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) mtest_dup_projection.c midl.o $(LDLIBS) -o $@

# Compare whole-duplicate materialization with selective prefix reconstruction.
dup_projection_bench: dup_projection_bench.o $(LINKLIBS)
