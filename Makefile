# overlayfs: union translator for GNU/Hurd with Linux overlayfs behaviour.
#
# Cross-builds against an x86_64-gnu prefix such as the one hurdkit's
# toolchain installs.  The prefix must hold the Hurd libraries in LIBS,
# libnetfs included, with their headers.

HURD_PREFIX ?= $(HOME)/opt/x86_64-gnu
CC = $(HURD_PREFIX)/bin/x86_64-gnu-gcc
MIG = $(HURD_PREFIX)/bin/mig
HOSTCC ?= cc
CFLAGS ?= -g -O2

LIBS = netfs fshelp iohelp ports ihash shouldbeinlibc
LDLIBS = -lpthread

OVERLAYFS_CFLAGS = -std=gnu11 -Wall -Wextra -fno-strict-aliasing \
		   -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -I. \
		   -I$(HURD_PREFIX)/include
# --help names the Hurd's bug address, from libhurdbugaddr, as the
# in-tree translators do.
BUGADDR = -Wl,-u,argp_program_bug_address -l:libhurdbugaddr.a

# The modules with no Hurd header in them.  `make check` builds them
# with the host compiler too.
PURE = merge.c wire.c ino.c
TXN = txn_plan.c txn_exec.c
SRCS = main.c node.c lookup.c readdir.c io.c copyup.c mutate.c \
       layer_hurd.c $(TXN) $(PURE)
HDRS = overlayfs.h layer.h merge.h ino.h node.h open.h stats.h protid.h \
       txn.h copyup.h
STUBS = fs_S.h io_S.h ifsock_S.h
OBJS = $(SRCS:.c=.o)

all: overlayfs overlayfs.static overlayfs-fault.static

# The dynamic link names libhurduser and libmachuser because the
# overlay calls RPC stubs from them directly, and GNU ld does not
# resolve a regular object's references from a DSO that only libc
# depends on.
overlayfs: $(OBJS)
	$(CC) $(CFLAGS) -L$(HURD_PREFIX)/lib $(BUGADDR) $^ -o $@ \
	    -Wl,--start-group $(LIBS:%=-l%) -lhurduser -lmachuser \
	    $(LDLIBS) -Wl,--end-group

overlayfs.static: $(OBJS)
	$(CC) $(CFLAGS) -static -L$(HURD_PREFIX)/lib $(BUGADDR) $^ -o $@ \
	    -Wl,--start-group $(LIBS:%=-l%) $(LDLIBS) -Wl,--end-group

# The same sources with RPC counters, for measuring what a lookup costs.
overlayfs.stats: $(SRCS) $(HDRS) $(STUBS)
	$(CC) $(CFLAGS) $(OVERLAYFS_CFLAGS) -DOVL_STATS -static \
	    -L$(HURD_PREFIX)/lib $(BUGADDR) $(SRCS) -o $@ \
	    -Wl,--start-group $(LIBS:%=-l%) $(LDLIBS) -Wl,--end-group

# The same sources with the fault hook, for the fault sweep of the
# guest test.  OVERLAYFS_FAULT=fail:N makes the Nth layer mutation after
# the mount fail; exit:N exits there.  overlayfs.static has no hook.
overlayfs-fault.static: $(SRCS) $(HDRS) $(STUBS)
	$(CC) $(CFLAGS) $(OVERLAYFS_CFLAGS) -DOVL_FAULT -static \
	    -L$(HURD_PREFIX)/lib $(BUGADDR) $(SRCS) -o $@ \
	    -Wl,--start-group $(LIBS:%=-l%) $(LDLIBS) -Wl,--end-group

# Two builds that are wrong on purpose, to see the guest test fail:
# one never copies up, one never makes a whiteout.  Not products.
overlayfs-red-nocopyup.static overlayfs-red-nowhiteout.static: \
overlayfs-red-%.static: $(SRCS) $(HDRS) $(STUBS)
	$(CC) $(CFLAGS) $(OVERLAYFS_CFLAGS) \
	    -D$(if $(filter nocopyup,$*),OVL_RED_NO_COPYUP,OVL_RED_NO_WHITEOUT) \
	    -static -L$(HURD_PREFIX)/lib $(BUGADDR) $(SRCS) -o $@ \
	    -Wl,--start-group $(LIBS:%=-l%) $(LDLIBS) -Wl,--end-group

# Prototypes of the libnetfs RPC routines the overlay replaces.
%_S.h: mig-mutate.h
	echo '#include <hurd/$*.defs>' | $(MIG) -n -cc '$(CC) -E -x c' \
	    -I$(HURD_PREFIX)/include -DSERVERPREFIX=S_ -DHURD_SERVER=1 \
	    -imacros mig-mutate.h -prefix netfs_ -sheader $@ /dev/stdin

%.o: %.c $(HDRS) $(STUBS)
	$(CC) $(CFLAGS) $(OVERLAYFS_CFLAGS) -c $< -o $@

check: tests/check tests/crash
	tests/check
	tests/crash

tests/check: tests/check.c $(PURE) overlayfs.h layer.h merge.h ino.h
	$(HOSTCC) -std=gnu11 -Wall -Wextra -g -O1 -D_GNU_SOURCE \
	    -fsanitize=address,undefined -I. tests/check.c $(PURE) -o $@

# The planners and the executor against the in-memory layer.
tests/crash: tests/crash.c tests/layer_model.c tests/layer_model.h $(TXN) \
	     merge.c txn.h overlayfs.h layer.h merge.h
	$(HOSTCC) -std=gnu11 -Wall -Wextra -g -O2 -D_GNU_SOURCE \
	    -fsanitize=undefined -fno-sanitize-recover=undefined -I. \
	    tests/crash.c tests/layer_model.c $(TXN) merge.c -o $@

clean:
	rm -f $(OBJS) $(STUBS) overlayfs overlayfs.static overlayfs.stats \
	    overlayfs-fault.static overlayfs-red-nocopyup.static \
	    overlayfs-red-nowhiteout.static \
	    tests/check tests/crash

.PHONY: all check clean
