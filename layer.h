/* layer.h - The only door to the layers.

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

/* layer_hurd.c implements this with RPCs and is the single module that
   sends an RPC to a layer or holds a port on a layer object.

   BOUNDARY RULES (layer_hurd.c)
   - Every dir_lookup into a layer is one component, with O_NOTRANS, so
     active translators inside layers are not crossed.  A reply of
     FS_RETRY_NORMAL with an empty name is accepted.  FS_RETRY_REAUTH
     with an empty name is reauthenticated with the translator's auth
     port.  Any reply with a non-empty retry name, or FS_RETRY_MAGICAL,
     is a layer trying to redirect us: EIO.
   - A name sent to a layer is one component: not empty, not "." or
     "..", no '/'.  Anything else is refused here with EINVAL and no RPC
     is sent.  A layer would resolve a longer name itself, to a place
     the caller was never checked against.
   - Every object returned is io_stat'ed.  Its st_fsid must equal that
     of its layer root, else EIO.  S_ITRANS bits are stripped and the
     passive bit is reported separately.
   - Anything that is not a Hurd errno (a Mach or MIG transport error,
     such as a dead layer port) becomes EIO.  Nothing here asserts on
     layer data.
   - ENOENT and ENAMETOOLONG from a layer mean "absent".  Every other
     error is reported as an error and is never read as "absent".
   - No function here takes or needs a lock.  Callers hold the locks.
   - No Mach type appears in this header.  */

#ifndef OVL_LAYER_H
#define OVL_LAYER_H

#include "overlayfs.h"
#include <errno.h>
#include <stdint.h>
#include <sys/types.h>

/* A reference to one object in one layer.  Holds one send right.
   INVARIANT: immutable after creation.  The handle is a port opened
   with no access modes and O_NOTRANS: enough for stat and lookups
   below a directory.  Ports with read access are separate
   (struct layer_io).  */
struct layer_obj
{
  uintptr_t handle;
  uint8_t layer;              /* OVL_UPPER or 1..nlower */
};

/* The same thing, proven to be in the upper layer.  Every function that
   changes an object takes this type, so "write to a lower layer" does
   not compile.  Made only by node_upper ().  */
struct upper_obj { struct layer_obj o; };

/* A port with access modes, opened lazily from a layer_obj.  */
struct layer_io { uintptr_t handle; int modes; /* O_READ, O_WRITE */ };

/* What one layer says about one name.  */
enum probe_kind
{
  PR_ABSENT,                  /* ENOENT or ENAMETOOLONG */
  PR_WHITEOUT,                /* character device 0:0 */
  PR_NONDIR,                  /* file, symlink, device, fifo, socket */
  PR_DIR,
  PR_DIR_OPAQUE,              /* directory holding OVL_OPAQUE_NAME */
  PR_ERROR,                   /* any other failure; see .err */
};

struct probe
{
  enum probe_kind kind;
  error_t err;                /* PR_ERROR only */
  struct layer_obj obj;       /* PR_NONDIR, PR_DIR, PR_DIR_OPAQUE: owned
				 by the caller, release with layer_put */
  struct ovl_stat st;         /* same kinds, and PR_WHITEOUT */
};

/* Roots.  main.c resolves every layer path BEFORE netfs_startup, so a
   path that passes through the mount point reaches the directory under
   it and never this translator.  ENOTDIR if PATH is not a directory.
   Records the filesystem of LAYER for the st_fsid check.  */
error_t layer_open_root (const char *path, uint8_t layer,
			 struct layer_obj *root, struct ovl_stat *st);

/* Open the work directory.  EXDEV if it is not on the filesystem of
   UPPER_ROOT.  */
error_t layer_open_work (const char *path,
			 const struct layer_obj *upper_root,
			 struct layer_obj *work);

/* By-port siblings of the two openers above, for layers the caller
   addressed by port (subhurd's sealed in-rootfs upper store, plan
   §6/§7).  PORT is a send right owned by the caller; these take
   ownership of one send right on it.  The by-port root opener records
   st_fsid from the port itself, exactly as layer_open_root does from
   its path stat, so stat_in_layer's fsid invariant holds per layer.
   ENOTDIR if PORT is not a directory.  */
error_t layer_open_root_port (uintptr_t port, uint8_t layer,
			      struct layer_obj *root, struct ovl_stat *out);
error_t layer_open_work_port (uintptr_t port,
			      const struct layer_obj *upper_root,
			      struct layer_obj *work);

/* Open NAME (one component) under DIRPORT and require a directory.
   Used to open upper/<NAME> and work/<NAME> under the sealed store
   root passed in INIT_PORT_CWDIR.  */
error_t layer_open_under (uintptr_t dirport, const char *name,
			  uintptr_t *out);

/* Wrap the port netfs_startup returned for the node under the mount
   point, so that layer_ancestry can walk from it.  */
void layer_from_port (uintptr_t port, struct layer_obj *obj);

/* What makes two ports the same directory.  */
struct layer_id { uint64_t fs, ino; };

/* The identities of OBJ and of every directory above it, OBJ first, up
   to the root of the name space, found by walking "..".  Malloced.
   ELOOP after 4096 steps.  A is B or lies inside B exactly when the
   first identity of B is among those of A.  */
error_t layer_ancestry (const struct layer_obj *obj, struct layer_id **ids,
			size_t *n);

void layer_ref (struct layer_obj *obj);      /* add a send right */
void layer_put (struct layer_obj *obj);      /* drop one; zeroes *obj */

/* ---- Reading (stage 1) ---- */

/* Look up NAME in directory DIR of one layer and classify it.  Never
   fails: an error is PR_ERROR, and a NAME that is not one component is
   PR_ERROR with EINVAL.  If WANT_OPAQUE and the result is a
   directory, also look for the marker inside it (one more RPC).
   Callers pass false for the lowest layer, where opacity changes
   nothing.  */
void layer_probe (const struct layer_obj *dir, const char *name,
		  bool want_opaque, struct probe *out);

/* layer_probe without the OCI ".wh.<name>" classification: a
   non-directory entry under a marker name classifies by its type
   alone.  Recovery uses it to see the raw slot (a same-layer file
   hidden by its marker is otherwise invisible as PR_WHITEOUT). */
void layer_probe_raw (const struct layer_obj *dir, const char *name,
		      bool want_opaque, struct probe *out);

error_t layer_stat (const struct layer_obj *obj, struct ovl_stat *st);

/* The directory that ".." names in directory DIR.  */
error_t layer_parent_stat (const struct layer_obj *dir, struct ovl_stat *st);

/* Open a port with MODES on OBJ.  The port does not update access
   times, and on a symlink it reads the target.  */
error_t layer_io_open (const struct layer_obj *obj, int modes,
		       struct layer_io *io);
void layer_io_close (struct layer_io *io);

/* Read up to *LEN bytes at OFF into BUF; *LEN becomes the count read.  */
error_t layer_read (const struct layer_io *io, off_t off, size_t *len,
		    void *buf);

/* Passive translator record of OBJ, malloced.  */
error_t layer_get_translator (const struct layer_obj *obj, char **argz,
			      size_t *argz_len);

/* One validated directory entry.  */
struct layer_dirent
{
  const char *name;           /* NUL-terminated inside the record; no '/' */
  uint8_t namlen;             /* 1..255 */
  uint64_t real_ino;          /* 0 marks an entry a client would skip */
  uint8_t d_type;             /* DT_UNKNOWN allowed */
};

/* Call FN for every entry of DIR in the layer's order, except ".",
   ".." and entries with inode 0, which glibc's readdir drops too.  FN
   returning nonzero stops the walk with that error.  A malformed
   record stops the walk with EIO, and so does a directory of more than
   OVL_DIR_MAX_RECORDS records, so a layer that repeats itself forever
   ends.  Memory use is one reply buffer at a time.  */
#define OVL_DIR_MAX_RECORDS (1u << 24)
error_t layer_readdir (const struct layer_io *dir,
		       error_t (*fn) (void *ctx,
				      const struct layer_dirent *ent),
		       void *ctx);

/* Pure parser used by layer_readdir (wire.c).  Returns 0 and advances
   *POS, ENOENT at the end, EIO on a malformed record: d_reclen smaller
   than the header plus the name, not a multiple of 4, or past the
   buffer; a name with a '/', an early NUL, no NUL after d_namlen
   bytes, or no bytes at all.  */
error_t wire_dirent_next (const void *buf, size_t len, size_t *pos,
			  struct layer_dirent *ent);

/* NAME is one path component that may be sent to a layer (wire.c).  */
bool wire_component_ok (const char *name);

/* Memory objects for io_map.  IO must have been opened with exactly the
   modes of the client's open, so that the layer hands out no more than
   the client may have.  The two results are send rights that io.c moves
   to the client; either may be null.  */
error_t layer_map (const struct layer_io *io, uintptr_t *rdobj,
		   uintptr_t *wrobj);

error_t layer_getsockaddr (const struct layer_obj *obj, uintptr_t *addr);

/* STATFS_BUF is a struct statfs.  */
error_t layer_statfs (const struct layer_obj *obj, void *statfs_buf);

/* ---- Changing one upper object (stage 2) ---- */

/* The first string of the passive translator record that makes a node
   of each special type (hurd/paths.h; layer_hurd.c checks them).  The
   whiteout is OVL_REC_CHRDEV with the arguments "0" and "0".  */
#define OVL_REC_SYMLINK "/hurd/symlink"
#define OVL_REC_CHRDEV "/hurd/chrdev"
#define OVL_REC_BLKDEV "/hurd/blkdev"
#define OVL_REC_FIFO "/hurd/fifo"
#define OVL_REC_IFSOCK "/hurd/ifsock"

/* Each is one RPC and is atomic on its own.  None changes a name, so
   none needs mut_lock.  The caller holds the node lock if the object
   has a node.  Each starts with layer_fault_gate.  */
struct timespec;

/* Write *LEN bytes at OFF; *LEN becomes the count written.  */
error_t layer_write (const struct layer_io *io, off_t off, size_t *len,
		     const void *buf);
/* IO must have O_WRITE: libdiskfs refuses file_set_size otherwise.  */
error_t layer_set_size (const struct layer_io *io, off_t size);
error_t layer_chmod (struct upper_obj *obj, uint32_t mode);
error_t layer_chown (struct upper_obj *obj, uint32_t uid, uint32_t gid);
error_t layer_chauthor (struct upper_obj *obj, uint32_t author);
/* NULL leaves that time alone.  */
error_t layer_utimens (struct upper_obj *obj, const struct timespec *atime,
		       const struct timespec *mtime);
/* Low 16 flag bits only.  High bits are refused by the caller and never
   sent: libdiskfs leaks the node lock on them.  */
error_t layer_chflags (struct upper_obj *obj, uint16_t flags);
/* Set the passive translator record ARGZ.  The layer turns the records
   of a symlink, a device, a fifo and a socket into a node of that type,
   which is how every such node is made on the Hurd.  An empty record
   removes the passive translator.  */
error_t layer_set_translator (struct upper_obj *obj, const char *argz,
			      size_t argz_len);
/* Not behind the fault gate: a sync changes what survives a machine
   crash, not what the layer holds.  */
error_t layer_sync (const struct layer_obj *obj, bool wait);
error_t layer_syncfs (const struct layer_obj *root, bool wait);

/* Create a file with no name in the filesystem of DIR, with permission
   bits MODE, owned by the translator.  It vanishes when its last port
   goes, also after a crash.  It changes no name, so it takes no
   struct mut.  */
error_t layer_mkfile (struct upper_obj *dir, uint32_t mode,
		      struct upper_obj *out);

/* Copy SIZE bytes of SRC to DST from offset 0, then set DST's size to
   SIZE.  A block of zero bytes is not written, because SEEK_HOLE fails
   on every filesystem here.  Returns EINTR when the calling RPC was
   cancelled.  DST has no name yet, so this takes no struct mut.  */
error_t layer_copy_data (const struct layer_obj *src, struct upper_obj *dst,
			 uint64_t size);

/* An exclusive, non-blocking advisory lock on OBJ, held until the port
   OBJ dies.  EWOULDBLOCK if another holder exists.  */
error_t layer_lock_exclusive (const struct layer_obj *obj);

/* ---- Changing names in upper and work (stage 2) ---- */

/* Proof that the caller holds mut_lock.  Made by mut_enter () in
   mutate.c (and by the host tests).  Every function below takes it, so
   a namespace change outside the mutation lock does not compile.  */
struct mut;

enum link_mode { LINK_EXCL, LINK_REPLACE };

/* Give OBJ the name NAME in DIR.  One atomic RPC.  LINK_EXCL fails with
   EEXIST if the name exists.  LINK_REPLACE swaps out an existing
   non-directory in the same step and fails with EISDIR on a directory
   (measured on ext2fs and tmpfs).  */
error_t layer_link (struct mut *m, struct upper_obj *dir, const char *name,
		    struct upper_obj *obj, enum link_mode mode);

/* dir_rename.  EXCL fails with EEXIST if TO exists.  Atomic.  Measured:
   a non-directory replaces a non-directory or a whiteout; a directory
   replaces only an empty directory, and gives ENOTDIR over a whiteout;
   a non-directory over a directory gives EISDIR.  */
error_t layer_rename (struct mut *m, struct upper_obj *fromdir,
		      const char *from, struct upper_obj *todir,
		      const char *to, bool excl);

error_t layer_unlink (struct mut *m, struct upper_obj *dir,
		      const char *name);
error_t layer_rmdir (struct mut *m, struct upper_obj *dir,
		     const char *name);
/* mkdir with permission bits MODE, then return the new directory.  Used
   only inside the work directory; a directory reaches upper by
   layer_rename.  */
error_t layer_mkdir (struct mut *m, struct upper_obj *dir, const char *name,
		     uint32_t mode, struct upper_obj *out);

/* ---- Layer-RPC timeouts ---- */

/* Bound every RPC into a layer to SECONDS (0 = no bound, the
   default).  layer_hurd.c brackets each MIG call with a per-thread
   deadline and a watchdog thread interrupts handlers that overrun
   server-side with interrupt_operation; the interrupted call
   reports ETIMEDOUT.  Best-effort: a server that cannot dispatch
   the interrupt while wedged stays wedged (measured).  Set once
   from main.c before the layers are opened.  layer_timeout_failed
   reports a watchdog that could not be started (the mount still
   proceeds unbounded, with a warning).  */
void layer_set_timeout (unsigned long long seconds);
bool layer_timeout_failed (void);

/* ---- Fault hook ---- */

/* Every function that changes a layer starts with this gate.  In
   overlayfs.static it is an empty inline.  In overlayfs-fault.static
   (-DOVL_FAULT) it counts calls and, at the count given by
   OVERLAYFS_FAULT=fail:N or exit:N in the environment, prints
   "OVERLAYFS_FAULT fired" and returns EIO or calls _exit (77).  The
   code after the gate is the same in both binaries.  */
#ifdef OVL_FAULT
error_t layer_fault_gate (const char *step_name);
/* Start counting.  main.c calls it when the mount is complete, so that
   N counts the mutations of client operations only.  */
void layer_fault_arm (void);
#else
static inline void
layer_fault_arm (void)
{
}

static inline error_t
layer_fault_gate (const char *step_name)
{
  (void) step_name;
  return 0;
}
#endif

#endif /* OVL_LAYER_H */
