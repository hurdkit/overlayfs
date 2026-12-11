/* overlayfs.h - Shared types, module map and lock order.

   Copyright (C) 2026 Free Software Foundation, Inc.

   This file is part of the GNU Hurd.

   The GNU Hurd is free software; you can redistribute it and/or modify it
   under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2, or (at your option)
   any later version.

   The GNU Hurd is distributed in the hope that it will be useful, but
   WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111, USA. */

/* MODULE MAP
   ==========

   Pure modules (build for the host, no Hurd headers, no locks, no RPC):

     merge.c     merge.h    The merge rules: per-layer probe results in,
			    verdict out.  Directory name-set builder.
			    Reserved-name predicate.
     wire.c      layer.h    Parser for dir_readdir buffers (bytes in,
			    validated entries out).
     ino.c       ino.h      Inode number packing and the intern table.

   The waist:

     layer_hurd.c   layer.h   THE ONLY MODULE THAT SENDS AN RPC TO A LAYER.
			      Owns every Mach port on a layer object.
			      Checks every reply: retry type, st_dev,
			      file type, dirent bounds, Mach errors.

   Hurd shell (libnetfs-facing, thin):

     node.c      node.h     struct netnode, the node cache, inode numbers,
			    the retain ring, the lock-rank check.
			    The only writer of netnode layer state.
     lookup.c    (none)     netfs_attempt_lookup: one component, "..".
			    libnetfs's own netfs_S_dir_lookup does the walk,
			    symlinks, translators and retries.
     readdir.c   open.h     netfs_S_dir_readdir and the per-open snapshot.
     io.c        open.h     stat, read, write, attributes, copy-up on
			    open, netfs_S_io_map, netfs_S_file_set_size,
			    netfs_S_ifsock_getsockaddr, statfs, sync.
     copyup.c    copyup.h   copyup_ensure, copyup_ensure_dir, cu_lock.
     mutate.c    (none)     create, link, unlink, mkdir, rmdir, rename:
			    probe, check, plan, run, node transitions.
     main.c      (none)     argp, layer resolution before netfs_startup,
			    mount checks, recovery, self-test, server loop.

   Mutations as data (no libnetfs; built for the host by tests/crash.c
   against tests/layer_model.c):

     txn_plan.c  txn.h      Pure planners: slots in, step lists out.
			    The guard record's encoding.
     txn_exec.c  txn.h      slot_probe, the plan executor with its undo,
			    recovery, the mount self-test.

   A read is shell (lookup.c / io.c / readdir.c) -> node.c ->
   layer_hurd.c.  A write is shell (mutate.c / io.c / copyup.c) ->
   txn_plan.c -> txn_exec.c -> layer_hurd.c.

   LOCK ORDER
   ==========

   Acquire top to bottom.  A lock may be taken only while holding locks
   that appear above it.

   1. mut_lock        One global mutex.  Serialises every
		      change to the upper and work namespaces, every node
		      layer-state transition, every change of a node's
		      parent or name, and the guard record.
		      RULE M: it is acquired only through mut_enter (),
		      which first drops the one node lock the caller may
		      hold.  It is never acquired with a node lock held.

   2. node locks      np->lock from libnetfs.  Protects nn_stat, the lazy
		      io ports, and the layer state of that node as seen
		      by I/O.  For a directory it also covers "what a name
		      in this directory resolves to": a lookup holds it
		      from the first probe to the cache insert.
		      RULE N1: a thread without mut_lock holds at most
		      one node lock.  It may wait for an RPC or for a leaf
		      lock while holding it.  It never waits for another
		      node lock or for mut_lock.
		      RULE N2: a thread with mut_lock may hold several.
		      It takes them in the order of the tree: a node
		      before its ancestors, found by walking parent
		      pointers, which mut_lock keeps still; unrelated
		      nodes by address.  libnetfs itself takes a node and
		      then its shadow root, an ancestor
		      (libnetfs/release-peropen.c).  And it never waits
		      for one node lock while it holds another
		      (mut_lock_nodes), so even a shadow root that a
		      rename moved out from above its node cannot
		      deadlock with it.
		      "..": read np->nn->parent under np's lock, take a
		      reference, unlock np, lock the parent.  Never both.
		      REFERENCES.  The overlay's own code never drops a
		      node reference with a node lock held (node_rele
		      asserts it).  libnetfs does: dir-lookup.c puts the
		      old directory while it holds the new one, and
		      release-peropen.c puts the shadow root under the
		      node's lock.  That is safe because a last drop waits
		      only for the lock of the node being dropped, and
		      anyone who holds that lock holds a reference to that
		      node, so the drop was not the last one: the dropper
		      never waits.

   3. cu_lock         Leaf.  Copy-up busy flags.  A waiter holds nothing
		      else.

   4. cache_lock      Leaf.  The node index, the intern table, the
		      retain ring.  No RPC and no other lock inside.

   5. open_lock       Leaf.  The per-open side table.

   Beside the table: each open has a mutex (open.h) that serialises
   dir_readdir and io_map on that open.  It is taken with no node lock
   held and a node lock may be taken inside it; nothing takes it while
   holding a node lock or mut_lock.

   No RPC is sent while holding a leaf lock.  RPCs are sent while holding
   node locks.

   Why this cannot deadlock: without mut_lock nobody waits for a node
   lock while holding one, except libnetfs's release_peropen, which
   takes a node and then an ancestor.  The one thread with mut_lock
   takes node locks in that same direction, so no cycle can close.

   WHAT EACH libnetfs CALLBACK HOLDS (read from libnetfs; "np" is the
   node the call is made on, "adopt" means node_lock_adopt, after which
   the overlay may unlock that node)

   callback                 on entry      on return     the overlay takes
   attempt_lookup           dir           child         dir, then child; never both
   validate_stat, read,     np            np            nothing more
     readlink, report_access
   check_open_permissions   np            np            adopt; copy-up drops np,
						        takes mut_lock, relocks np
   write, set_size, chmod,  np            np            the same
     chown, chauthor,
     chflags, utimes,
     mksymlink, mkdev,
     set_translator
   sync, statfs             np            np            nothing more
   syncfs                   np or nothing same          nothing
   create_file, mkfile      dir           dir unlocked, adopt, unlock dir, then
					  new node      mut_lock (create) and the
					  locked        node locks under it
   unlink, rmdir, mkdir     dir           dir           adopt, unlock dir,
						        mut_lock, node locks
						        under it, relock dir
   rename, link             nothing       nothing       a lookup and a copy-up of
						        the source, each with one
						        node lock; then mut_lock
						        and node locks under it
   get_translator           np or nothing same          nothing (reads the atomic
						        state; lowers[] stay)
   node_norefs              np            np freed      nothing
   S_dir_readdir, S_io_map  nothing       nothing       the open's mutex, then np
   S_file_set_size          nothing       nothing       np; copy-up as above
   S_ifsock_getsockaddr     nothing       nothing       np

   A callback that arrives with a node lock and needs mut_lock never
   waits for mut_lock with the node locked: mut_enter and copyup_ensure
   unlock the node first.  What the callback knew is then stale, and it
   reads again under mut_lock: the slot is probed in the layers, the
   child node is found by key, `detached' is read under the node's lock
   (it changes only under mut_lock), and copyup_ensure loops until the
   node has an upper object.  Nothing is carried across the gap except
   the node pointer, which the caller's reference keeps alive.

   LOCK-RANK CHECK (every build): a thread-local count of the node locks
   the overlay's own code holds.  node_lock asserts it is zero; only
   mut_lock_nodes takes more than one.  A
   callback that libnetfs enters with a node locked calls
   node_lock_adopt before it unlocks that node or locks another, and
   node_lock_disown before it returns a node locked.  See node.h.  */

#ifndef OVERLAYFS_H
#define OVERLAYFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Layer 0 is the upper directory (may be absent).  Layers 1..nlower are
   the lower directories, leftmost on the command line first.  */
#define OVL_UPPER 0
#define OVL_MAX_LOWER 250

/* The opaque-directory marker.  Hidden in every layer, never creatable
   through the overlay.  */
#define OVL_OPAQUE_NAME ".wh..wh..opq"

#define OVL_NAME_MAX 255

/* libnetfs copies a symlink target of st_size bytes onto its stack,
   and copies an absolute target plus the rest of the path (under 1024
   bytes) into its reply with no bound.  The reply buffer is two pages
   or more, so a target of at most this size stays inside it.  */
#define OVL_SYMLINK_MAX 4096

/* An inode number of the overlay.  Branded so that a layer's own inode
   number cannot be passed where an overlay number is expected.  Only
   ino_of makes one.  Never zero.  */
typedef struct { uint64_t v; } ovl_ino_t;

/* The parts of a layer's io_stat reply the overlay uses, after the
   boundary checked them.  No Mach or glibc stat type crosses layer.h.  */
struct ovl_stat
{
  uint64_t real_ino;          /* the layer's st_ino; never 0 */
  uint32_t gen;
  uint32_t mode;              /* type and permission bits; no S_ITRANS */
  bool passive_trans;         /* the layer node has a passive record */
  uint32_t nlink;
  uint32_t uid, gid, author;
  uint64_t size;
  uint64_t rdev;
  int64_t atime_s, mtime_s, ctime_s;
  uint32_t atime_ns, mtime_ns, ctime_ns;
  uint64_t blocks;
  uint32_t blksize;
  uint32_t flags;             /* st_flags, low 16 bits only */
};

/* Written once in main.c before the server loop.  */
struct ovl_config
{
  unsigned nlower;            /* >= 1 */
  bool have_upper;            /* layer 0 exists */
  bool writable;              /* an upper that passed the self-test */
  unsigned ino_shift;         /* bits used for the layer tag, see ino.h */
  unsigned namelen;           /* statfs f_namelen: the largest of the
				 layers', as Linux reports it */
  /* Per-mount byte quotas (--upperdir-quota / --workdir-quota in
     KiB; 0 = unlimited).  Accounting counts allocated blocks
     (st_blocks*512), re-walked under mut_lock; growth past the
     limit fails EDQUOT.  See quota.c. */
  uint64_t upper_quota_kib;
  uint64_t work_quota_kib;
  /* Per-RPC layer timeout in seconds (--layer-timeout; 0 = none,
     the default).  A hung layer RPC is interrupted server-side
     and reported ETIMEDOUT, best-effort; see layer_hurd.c. */
  uint64_t layer_timeout_sec;
};
extern struct ovl_config ovl_config;

#endif /* OVERLAYFS_H */
