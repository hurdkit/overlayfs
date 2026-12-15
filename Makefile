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

# Debian packaging for `make deb`: the variables below are only the
# interface; the staging, control file and dpkg-deb call live in
# scripts/make-deb.sh, which can also be run directly.
PKG_NAME       ?= overlayfs
PKG_VERSION    ?= 0.1
PKG_RELEASE    ?= 1
PKG_ARCH       ?= hurd-amd64
PKG_SECTION    ?= utils
DEB_STAGE      ?= .deb-stage
# PKG_MAINTAINER is deliberately not captured here: with no git
# identity `$(shell git config ...)` expands to empty strings and
# `?= ` would freeze that as `<>`, which the script's empty check
# cannot see.  Leave it unset (or set it) and let the script fall
# back to git config itself, where the empty case is an error.
# The others are exported so scripts/make-deb.sh sees the same
# values make does, without shell quoting (a maintainer name may
# contain a quote).
export PKG_NAME PKG_VERSION PKG_RELEASE PKG_ARCH PKG_SECTION
export DEB_STAGE DEB_FILE DPKG_DEB STRIP CROSS_READELF HURD_PREFIX
ifdef PKG_MAINTAINER
export PKG_MAINTAINER
endif
# Set on the make command line (or in the environment) to suppress
# the script's dirty-tree version suffix for a release-style build
# from a tree with unrelated local changes.
ifdef PKG_VERSION_OVERRIDE
export PKG_VERSION_OVERRIDE
endif
# No default here: the script names the file from the effective
# version (dirty-tree suffix included), so the filename always
# matches the Version: inside.  Set DEB_FILE= to pin a name.
DPKG_DEB       ?= dpkg-deb
# Stripping must use the cross strip: this host's strip does not
# understand a GNU/Hurd ELF.
STRIP          ?= $(HURD_PREFIX)/bin/x86_64-gnu-strip
CROSS_READELF  ?= $(HURD_PREFIX)/bin/x86_64-gnu-readelf

# The modules with no Hurd header in them.  `make check` builds them
# with the host compiler too.
PURE = merge.c wire.c ino.c quota.c quota_check.c
TXN = txn_plan.c txn_exec.c
SRCS = main.c node.c lookup.c readdir.c io.c copyup.c mutate.c reauth.c \
       autostart.c layer_hurd.c exec.c $(TXN) $(PURE)
HDRS = overlayfs.h layer.h merge.h ino.h node.h open.h stats.h protid.h \
       txn.h copyup.h reauth.h quota.h
STUBS = fs_S.h io_S.h ifsock_S.h fsys_reply_U.h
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
# The explicit prerequisites matter: GNU make drops a pattern rule whose
# non-existent prerequisites cannot be made, and with no fs_S.h on disk
# the %.o rule below would be skipped for the builtin one, which knows
# neither OVERLAYFS_CFLAGS nor the cross include path.  mig-mutate.h
# must stay listed so a change to it regenerates the stubs.
fs_S.h: mig-mutate.h
	echo '#include <hurd/fs.defs>' | $(MIG) -n -cc '$(CC) -E -x c' \
	    -I$(HURD_PREFIX)/include -DSERVERPREFIX=S_ -DHURD_SERVER=1 \
	    -imacros mig-mutate.h -prefix netfs_ -sheader $@ /dev/stdin

io_S.h: mig-mutate.h
	echo '#include <hurd/io.defs>' | $(MIG) -n -cc '$(CC) -E -x c' \
	    -I$(HURD_PREFIX)/include -DSERVERPREFIX=S_ -DHURD_SERVER=1 \
	    -imacros mig-mutate.h -prefix netfs_ -sheader $@ /dev/stdin

ifsock_S.h: mig-mutate.h
	echo '#include <hurd/ifsock.defs>' | $(MIG) -n -cc '$(CC) -E -x c' \
	    -I$(HURD_PREFIX)/include -DSERVERPREFIX=S_ -DHURD_SERVER=1 \
	    -imacros mig-mutate.h -prefix netfs_ -sheader $@ /dev/stdin

# Reply stubs for fsys_init (reauth.c's fsys_init override replies
# MIG_NO_REPLY-style, like libdiskfs's handler).  The symbols live in
# libnetfs (fsys_replyUser.o); only the header is generated here.
fsys_reply_U.h: mig-mutate.h
	echo '#include <hurd/fsys_reply.defs>' | $(MIG) -n -cc '$(CC) -E -x c' \
	    -I$(HURD_PREFIX)/include -DSERVERPREFIX=S_ -DHURD_SERVER=1 \
	    -imacros mig-mutate.h -user /dev/null -header $@ /dev/stdin

%.o: %.c $(HDRS) $(STUBS)
	$(CC) $(CFLAGS) $(OVERLAYFS_CFLAGS) -c $< -o $@

check: tests/check tests/crash
	tests/check
	timeout $${CRASH_TIMEOUT:-1800} tests/crash $(CRASH_OPTS)
	@grep -q 'if (err == MIG_BAD_ID)' layer_hurd.c && grep -A1 'if (err == MIG_BAD_ID)' layer_hurd.c | grep -q 'return err;' && echo "rpc_end MIG_BAD_ID passthrough: ok" || { echo "rpc_end MIG_BAD_ID passthrough MISSING (layer_utimens fallback dead)"; exit 1; }
ifdef HURD
	./check-upstream.sh "$(HURD)"
endif

tests/check: tests/check.c merge.c wire.c ino.c overlayfs.h layer.h merge.h ino.h quota.h
	$(HOSTCC) -std=gnu11 -Wall -Wextra -g -O1 -D_GNU_SOURCE \
	    -fsanitize=address,undefined -I. tests/check.c merge.c wire.c ino.c quota_check.c -o $@

# The planners and the executor against the in-memory layer.
tests/crash: tests/crash.c tests/layer_model.c tests/layer_model.h $(TXN) \
	     merge.c quota.c quota_check.c txn.h overlayfs.h layer.h merge.h quota.h
	$(HOSTCC) -std=gnu11 -Wall -Wextra -g -O2 -D_GNU_SOURCE \
	    -fsanitize=undefined -fno-sanitize-recover=undefined -I. \
	    tests/crash.c tests/layer_model.c $(TXN) merge.c quota.c quota_check.c -o $@

clean:
	rm -f $(OBJS) $(STUBS) overlayfs overlayfs.static overlayfs.stats \
	    overlayfs-fault.static overlayfs-red-nocopyup.static \
	    overlayfs-red-nowhiteout.static \
	    tests/check tests/crash $(PKG_NAME)_*.deb
	# Also sweep .deb-stage.* left by a killed mktemp staging run.
	rm -rf $(DEB_STAGE) .deb-stage.*

# Build a Debian binary package (hurd-amd64) carrying the dynamic
# translator at /hurd/overlayfs.  All packaging logic is in
# scripts/make-deb.sh; the PKG_* overrides above are exported to it.
deb: overlayfs
	./scripts/make-deb.sh

.PHONY: all check clean deb
