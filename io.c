/* io.c - Stat, read, permissions, and the calls stage 1 refuses.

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

#include "copyup.h"
#include "quota.h"
#include "open.h"
#include "fs_S.h"
#include "ifsock_S.h"
#include "io_S.h"

#include <fcntl.h>
#include <hurd/fshelp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

/* ---- reading ---- */

error_t
netfs_attempt_read (struct iouser *cred, struct node *np, loff_t offset,
		    size_t *len, void *data)
{
  const struct layer_io *io;
  error_t err;

  (void) cred;
  if (node_is_dir (np))
    return EISDIR;
  err = node_io (np, O_READ, &io);
  if (!err)
    err = layer_read (io, offset, len, data);
  return err;
}

/* libnetfs sized BUF from nn_stat.st_size.  A target of another length
   than the layer's stat said would leave part of it unset.  */
error_t
netfs_attempt_readlink (struct iouser *user, struct node *np, char *buf)
{
  size_t want = np->nn_stat.st_size, got = want;
  const struct layer_io *io;
  error_t err;

  (void) user;
  err = node_io (np, O_READ, &io);
  if (!err)
    err = layer_read (io, 0, &got, buf);
  if (!err && got != want)
    err = EIO;
  return err;
}

error_t
netfs_get_translator (struct node *np, char **argz,
		      mach_msg_type_number_t *argz_len)
{
  size_t len;
  error_t err = layer_get_translator (node_real (np), argz, &len);
  if (!err)
    *argz_len = len;
  return err;
}

/* ---- permissions: the caller against the overlay's view ---- */

static bool
write_refused_by_type (struct node *np)
{
  /* A read-only filesystem still lets a fifo, a device or a socket be
     opened for writing; the data does not go to the filesystem.  */
  mode_t type = np->nn->ifmt;
  return type == S_IFREG || type == S_IFDIR || type == S_IFLNK;
}

static bool
is_root (struct iouser *user)
{
  return idvec_contains (user->uids, 0);
}

/* The open is where a file moves to upper: this is the only callback
   that sees the client's O_WRITE and O_TRUNC.  A special file is not
   copied; its data does not live in the filesystem.  */
error_t
netfs_check_open_permissions (struct iouser *user, struct node *np,
			      int flags, int newnode)
{
  bool regular = np->nn->ifmt == S_IFREG;
  bool writable = copyup_writable () == 0;
  error_t err = 0;

  open_grant_truncate (NULL);
  if ((flags & O_WRITE) && write_refused_by_type (np))
    {
      if (!writable)
	return EROFS;
      if (!regular)
	return np->nn->ifmt == S_IFDIR ? EISDIR : EINVAL;
    }
  /* A file the caller has just created is his to open in any mode,
     whatever its permission bits say.  */
  if (!newnode)
    {
      if (flags & O_READ)
	err = fshelp_access (&np->nn_stat, S_IREAD, user);
      if (!err && (flags & O_WRITE))
	err = fshelp_access (&np->nn_stat, S_IWRITE, user);
      if (!err && (flags & O_EXEC))
	err = fshelp_access (&np->nn_stat, S_IEXEC, user);
      /* Linux truncates on open (O_RDONLY | O_TRUNC) if the caller may
	 write the file.  */
      if (!err && (flags & O_TRUNC) && regular && writable)
	err = fshelp_access (&np->nn_stat, S_IWRITE, user);
    }
  if (err || !regular || !writable || !(flags & (O_WRITE | O_TRUNC)))
    return err;

  node_lock_adopt ();
  if (!node_upper (np))
    /* The truncation is the copy: no data moves.  */
    err = copyup_ensure (np, flags & O_TRUNC ? COPYUP_NO_DATA : COPYUP_DATA);
  else if ((flags & O_TRUNC) && !newnode)
    {
      const struct layer_io *io;
      err = node_io (np, O_WRITE, &io);
      if (!err)
	err = layer_set_size (io, 0);
      node_changed (np);
    }
  /* glibc sends file_set_size (0) after the open, on a port that may
     lack O_WRITE.  The open that libnetfs makes next on this thread is
     allowed that one call.  */
  if (!err && (flags & O_TRUNC))
    open_grant_truncate (np);
  if (!err)
    err = node_refresh_stat (np);
  node_lock_disown ();
  return err;
}

error_t
netfs_report_access (struct iouser *cred, struct node *np, int *types)
{
  *types = 0;
  if (fshelp_access (&np->nn_stat, S_IREAD, cred) == 0)
    *types |= O_READ;
  if (!(write_refused_by_type (np) && copyup_writable ())
      && fshelp_access (&np->nn_stat, S_IWRITE, cred) == 0)
    *types |= O_WRITE;
  if (fshelp_access (&np->nn_stat, S_IEXEC, cred) == 0)
    *types |= O_EXEC;
  return 0;
}

struct iouser *
netfs_make_user (uid_t *uids, int nuids, uid_t *gids, int ngids)
{
  (void) uids, (void) nuids, (void) gids, (void) ngids;
  return NULL;
}

/* ---- filesystem-wide ---- */

/* The numbers of the filesystem that takes the writes: the upper, or
   the top lower of a read-only overlay.  */
error_t
netfs_attempt_statfs (struct iouser *cred, struct node *np,
		      struct statfs *st)
{
  (void) cred, (void) np;
  error_t err = layer_statfs (node_real (netfs_root_node), st);
  if (err)
    return err;
  st->f_type = FSTYPE_MISC;
  st->f_fsid = getpid ();
  st->f_namelen = ovl_config.namelen;
  if (copyup_writable ())
    st->f_flag |= ST_RDONLY;
  return 0;
}

/* A file still in a lower layer has nothing to sync.  */
error_t
netfs_attempt_sync (struct iouser *cred, struct node *np, int wait)
{
  struct upper_obj *up = node_upper (np);
  (void) cred;
  return up && ovl_config.writable ? layer_sync (&up->o, wait) : 0;
}

error_t
netfs_attempt_syncfs (struct iouser *cred, int wait)
{
  error_t err = 0;

  if (ovl_config.writable)
    err = layer_syncfs (&ovl_env.upper_root.o, wait);
  /* libnetfs's shutdown passes no user and, if the sync fails, leaves
     every RPC inhibited for good.  The goaway must go on.  */
  return cred ? err : 0;
}

/* ---- server routines libnetfs gets wrong for a proxy ---- */

/* libnetfs has no io_map.  Without one ld.so cannot load a library
   from the overlay.  The layer's own memory object goes to the client,
   through a port opened with exactly the modes of the client's open, so
   the layer hands out no more than the client may have.  A mapping made
   before a copy-up stays on the lower file, as on Linux.  */
kern_return_t
netfs_S_io_map (struct protid *user, mach_port_t *rdobj,
		mach_msg_type_name_t *rdobjtype, mach_port_t *wrobj,
		mach_msg_type_name_t *wrobjtype)
{
  uintptr_t rd = MACH_PORT_NULL, wr = MACH_PORT_NULL;
  struct ovl_open *st;
  struct node *np;
  error_t err = 0;

  if (!user)
    return EOPNOTSUPP;
  *rdobj = *wrobj = MACH_PORT_NULL;
  *rdobjtype = *wrobjtype = MACH_MSG_TYPE_MOVE_SEND;

  int modes = user->po->openstat & (O_READ | O_WRITE);
  if (modes == 0)
    return 0;

  np = user->po->np;
  err = open_state (user->po, &st);
  if (err)
    return err;
  pthread_mutex_lock (&st->lock);
  node_lock (np);
  if (np->nn->ifmt != S_IFREG)
    err = EOPNOTSUPP;
  else if (modes & O_WRITE)
    /* The open copied the file up; this is for an open that began on a
       read-only overlay or was handed over by another path.  */
    err = copyup_ensure (np, COPYUP_DATA);
  if (!err && (!st->map_valid || st->map_gen != np->nn->gen))
    {
      layer_io_close (&st->map_io);
      st->map_valid = false;
      err = layer_io_open (node_real (np), modes, &st->map_io);
      if (!err)
	{
	  st->map_gen = np->nn->gen;
	  st->map_valid = true;
	}
    }
  if (!err)
    err = layer_map (&st->map_io, &rd, &wr);
  node_unlock (np);
  pthread_mutex_unlock (&st->lock);
  if (err)
    return err;

  /* Whatever the layer answered, an open without write access gets no
     write object.  */
  if (MACH_PORT_VALID (wr) && !(modes & O_WRITE))
    {
      mach_port_deallocate (mach_task_self (), wr);
      wr = MACH_PORT_NULL;
    }
  if (MACH_PORT_VALID (rd) && !(modes & O_READ))
    {
      mach_port_deallocate (mach_task_self (), rd);
      rd = MACH_PORT_NULL;
    }
  *rdobj = rd;
  *wrobj = wr;
  return 0;
}

/* Drop set-id bits after a content/owner change by a non-root
   caller (Linux semantics).  Returns the chmod error, if any:
   callers must fail the operation rather than report success
   with the bits still set, or a non-root write leaves a set-id
   file set-id.  A no-op (directory, no bits, root caller) is 0. */
static error_t
drop_setid_after_change (struct iouser *cred, struct node *np,
			 struct upper_obj *up, bool even_root)
{
  mode_t mode = np->nn_stat.st_mode, kill = S_ISUID;
  error_t err;

  /* The setgid bit without group execute marks mandatory locking, not
     a privilege.  */
  if (mode & S_IXGRP)
    kill |= S_ISGID;
  if (S_ISDIR (mode) || !(mode & kill) || (!even_root && is_root (cred)))
    return 0;
  err = layer_chmod (up, (mode & ~kill) & 07777);
  if (!err)
    np->nn_stat.st_mode = mode & ~kill;
  return err;
}

/* NP locked by the overlay's own count.  */
static error_t
set_size (struct iouser *cred, struct node *np, loff_t size)
{
  const struct layer_io *io;
  error_t err = copyup_writable ();

  if (!err && np->nn->ifmt != S_IFREG)
    err = np->nn->ifmt == S_IFDIR ? EISDIR : EINVAL;
  if (!err)
    err = copyup_ensure (np, size == 0 ? COPYUP_NO_DATA : COPYUP_DATA);
  /* Growing by truncate allocates once the file is in upper.
     The charge is the allocated-block growth, not the apparent
     size growth: a copied-up file may already own blocks the
     quota walk counts, and a sparse truncate allocates none.
     Charge under mut_lock (copyup_ensure may have dropped it).
     Shrinking never charges. */
  if (!err && size > 0 && size > (loff_t) np->nn_stat.st_size
      && node_upper (np))
    {
      struct mut *m = mut_enter (np);
      struct ovl_stat ust;
      uint64_t add = 0;
      error_t qerr = layer_stat (&node_upper (np)->o, &ust);
      if (!qerr)
	{
	  uint64_t want_blocks = ((uint64_t) size + 511) / 512;
	  if (want_blocks > ust.blocks)
	    add = (want_blocks - ust.blocks) * 512u;
	  qerr = quota_grow_upper (add);
	}
      mut_exit (m, np);
      if (qerr)
	err = qerr;
    }
  if (!err)
    err = node_io (np, O_WRITE, &io);
  if (!err)
    {
      node_changed (np);
      err = layer_set_size (io, size);
    }
  if (!err)
    err = drop_setid_after_change (cred, np, node_upper (np), false);
  return err;
}

/* libnetfs checks nothing here; libdiskfs requires O_WRITE.  */
kern_return_t
netfs_S_file_set_size (struct protid *user, off_t size)
{
  struct node *np;
  error_t err;

  if (!user)
    return EOPNOTSUPP;
  if (size < 0)
    return EINVAL;
  /* open (O_RDONLY | O_TRUNC) arrives here on a port without O_WRITE.
     Linux answers EROFS for it on a read-only overlay, so the read-only
     answer comes before the open-mode check.  */
  if (copyup_writable ())
    return EROFS;
  if (!(user->po->openstat & O_WRITE)
      && !(size == 0 && open_take_truncate (user->po)))
    return EINVAL;

  np = user->po->np;
  node_lock (np);
  err = set_size (user->user, np, size);
  node_unlock (np);
  return err;
}

error_t
netfs_attempt_set_size (struct iouser *cred, struct node *np, loff_t size)
{
  error_t err;
  node_lock_adopt ();
  err = set_size (cred, np, size);
  node_lock_disown ();
  return err;
}

/* connect () looks a socket up by path and asks for its address.  The
   address belongs to the socket in the layer.  */
kern_return_t
netfs_S_ifsock_getsockaddr (struct protid *user, mach_port_t *address)
{
  uintptr_t addr;
  struct node *np;
  error_t err;

  if (!user)
    return EOPNOTSUPP;
  np = user->po->np;
  node_lock (np);
  if (np->nn->ifmt != S_IFSOCK)
    err = EOPNOTSUPP;
  else
    err = fshelp_access (&np->nn_stat, S_IWRITE, user->user);
  if (!err)
    err = layer_getsockaddr (node_real (np), &addr);
  if (!err)
    {
      /* The reply copies the right, so the node keeps the one the
	 layer gave and drops the one from the call before.  */
      mach_port_t old = np->sockaddr;
      np->sockaddr = addr;
      if (MACH_PORT_VALID (old))
	mach_port_deallocate (mach_task_self (), old);
      *address = addr;
    }
  node_unlock (np);
  return err;
}

/* ---- changing one object ----

   libnetfs enters each of these with NP locked and checks nothing about
   the caller.  Each checks the caller and the request, then copies the
   object up; copyup_ensure unlocks NP on the way, so the lock count is
   adopted.  */

/* Is CRED the owner, by a fresh stat?  */
static error_t
owner_ok (struct iouser *cred, struct node *np)
{
  error_t err = copyup_writable ();

  if (!err)
    err = node_refresh_stat (np);
  if (!err)
    err = fshelp_isowner (&np->nn_stat, cred);
  return err;
}

/* Make sure NP is in upper.  *UP is its upper object.  */
static error_t
copy_up_for (struct node *np, struct upper_obj **up)
{
  error_t err = copyup_ensure (np, COPYUP_DATA);
  if (!err)
    *up = node_upper (np);
  return err;
}

/* The owner check, then the copy-up.  A caller with a check of its own
   makes it in between.  */
static error_t
own_and_copy_up (struct iouser *cred, struct node *np, struct upper_obj **up)
{
  error_t err = owner_ok (cred, np);
  if (!err)
    err = copy_up_for (np, up);
  return err;
}

error_t
netfs_attempt_write (struct iouser *cred, struct node *np, loff_t offset,
		     size_t *len, const void *data)
{
  const struct layer_io *io;
  error_t err;

  node_lock_adopt ();
  err = copyup_writable ();
  if (!err && np->nn->ifmt != S_IFREG)
    err = np->nn->ifmt == S_IFDIR ? EISDIR : EINVAL;
  if (!err)
    err = copyup_ensure (np, COPYUP_DATA);
  /* A write past the current size allocates: charge the
     allocated-block growth before it lands, under mut_lock
     (copyup_ensure may have dropped it).  The walk already counts
     blocks this file owns (a just-copied-up file's data is in
     upper), so charging the apparent-size delta would double-
     count; net new blocks only.  Writes inside the current size
     are free. */
  if (!err && offset + (loff_t) *len > np->nn_stat.st_size
      && node_upper (np))
    {
      struct mut *m = mut_enter (np);
      struct ovl_stat ust;
      uint64_t add = 0;
      error_t qerr = layer_stat (&node_upper (np)->o, &ust);
      if (!qerr)
	{
	  uint64_t want_blocks =
	    ((uint64_t) (offset + (loff_t) *len) + 511) / 512;
	  if (want_blocks > ust.blocks)
	    add = (want_blocks - ust.blocks) * 512u;
	  qerr = quota_grow_upper (add);
	}
      mut_exit (m, np);
      if (qerr)
	err = qerr;
    }
  if (!err)
    err = node_io (np, O_WRITE, &io);
  if (!err)
    {
      node_changed (np);
      err = layer_write (io, offset, len, data);
    }
  if (!err)
    err = drop_setid_after_change (cred, np, node_upper (np), false);
  node_lock_disown ();
  return err;
}

error_t
netfs_attempt_chown (struct iouser *cred, struct node *np, uid_t uid,
		     uid_t gid)
{
  struct upper_obj *up;
  error_t err;

  node_lock_adopt ();
  err = owner_ok (cred, np);
  if (!err)
    {
      if (uid == (uid_t) -1)
	uid = np->nn_stat.st_uid;
      if (gid == (uid_t) -1)
	gid = np->nn_stat.st_gid;
      /* Only root gives a file away or into a group he is not in.  */
      if (!is_root (cred)
	  && ((uid != np->nn_stat.st_uid && !idvec_contains (cred->uids, uid))
	      || (gid != np->nn_stat.st_gid
		  && !idvec_contains (cred->gids, gid))))
	err = EPERM;
    }
  if (!err)
    err = copy_up_for (np, &up);
  if (!err)
    {
      node_changed (np);
      err = layer_chown (up, uid, gid);
    }
  /* Linux drops the bits on every chown of a non-directory, root's
     too.  */
  if (!err)
    err = drop_setid_after_change (cred, np, up, true);
  if (!err)
    err = node_refresh_stat (np);
  node_lock_disown ();
  return err;
}

error_t
netfs_attempt_chauthor (struct iouser *cred, struct node *np, uid_t author)
{
  struct upper_obj *up;
  error_t err;

  node_lock_adopt ();
  err = own_and_copy_up (cred, np, &up);
  if (!err)
    {
      node_changed (np);
      err = layer_chauthor (up, author);
    }
  node_lock_disown ();
  return err;
}

/* Turn the plain file behind locked NP into what RECORD says and take
   the new type into the node.  */
static error_t
set_record (struct node *np, struct upper_obj *up, const char *argz,
	    size_t len)
{
  struct ovl_stat st;
  error_t err;

  node_changed (np);
  err = layer_set_translator (up, argz, len);
  if (!err)
    err = layer_stat (&up->o, &st);
  if (!err)
    node_retype (np, &st);
  return err;
}

error_t
netfs_attempt_chmod (struct iouser *cred, struct node *np, mode_t mode)
{
  mode_t type = mode & S_IFMT;
  const char *record = NULL;
  struct upper_obj *up;
  error_t err = 0;

  /* file_set_translator asks for a fifo or a socket as a chmod that
     changes the type.  */
  if (type != 0 && type != np->nn->ifmt)
    {
      if (type == S_IFIFO)
	record = OVL_REC_FIFO;
      else if (type == S_IFSOCK)
	record = OVL_REC_IFSOCK;
      else
	return EOPNOTSUPP;
    }
  mode &= 07777;

  node_lock_adopt ();
  err = own_and_copy_up (cred, np, &up);
  if (!err && !is_root (cred))
    {
      /* As libdiskfs: only the owner's own identities carry the
	 privileged bits.  */
      if (!S_ISDIR (np->nn_stat.st_mode))
	mode &= ~S_ISVTX;
      if (!idvec_contains (cred->gids, np->nn_stat.st_gid))
	mode &= ~S_ISGID;
      if (!idvec_contains (cred->uids, np->nn_stat.st_uid))
	mode &= ~S_ISUID;
    }
  if (!err && record)
    err = set_record (np, up, record, strlen (record) + 1);
  if (!err)
    {
      node_changed (np);
      err = layer_chmod (up, mode);
    }
  if (!err)
    err = node_refresh_stat (np);
  node_lock_disown ();
  return err;
}

error_t
netfs_attempt_chflags (struct iouser *cred, struct node *np, int flags)
{
  struct upper_obj *up;
  error_t err;

  /* The high 16 bits are never sent to a layer: libdiskfs keeps the
     node locked for good when it refuses them.  */
  if (flags & ~0xffff)
    return is_root (cred) ? EOPNOTSUPP : EPERM;
  node_lock_adopt ();
  err = own_and_copy_up (cred, np, &up);
  if (!err)
    {
      node_changed (np);
      err = layer_chflags (up, flags);
    }
  node_lock_disown ();
  return err;
}

error_t
netfs_attempt_utimes (struct iouser *cred, struct node *np,
		      struct timespec *atime, struct timespec *mtime)
{
  struct upper_obj *up;
  error_t err;

  node_lock_adopt ();
  err = own_and_copy_up (cred, np, &up);
  if (!err)
    {
      node_changed (np);
      err = layer_utimens (up, atime, mtime);
    }
  node_lock_disown ();
  return err;
}

error_t
netfs_attempt_mksymlink (struct iouser *cred, struct node *np,
			 const char *name)
{
  size_t head = sizeof OVL_REC_SYMLINK, len = strlen (name);
  struct upper_obj *up;
  char *record;
  error_t err;

  if (len == 0)
    return ENOENT;
  if (len > OVL_SYMLINK_MAX)
    return ENAMETOOLONG;
  if (!(record = malloc (head + len + 1)))
    return ENOMEM;
  memcpy (record, OVL_REC_SYMLINK, head);
  memcpy (record + head, name, len + 1);

  node_lock_adopt ();
  err = own_and_copy_up (cred, np, &up);
  if (!err)
    err = set_record (np, up, record, head + len + 1);
  node_lock_disown ();
  free (record);
  return err;
}

error_t
netfs_attempt_mkdev (struct iouser *cred, struct node *np, mode_t type,
		     dev_t indexes)
{
  struct upper_obj *up;
  char record[64];
  error_t err;
  int len;

  /* That device number is a whiteout.  Linux refuses it too.  */
  if (type == S_IFCHR && indexes == 0)
    return EPERM;
  len = snprintf (record, sizeof record, "%s%c%u%c%u",
		  type == S_IFCHR ? OVL_REC_CHRDEV : OVL_REC_BLKDEV, 0,
		  major (indexes), 0, minor (indexes)) + 1;

  node_lock_adopt ();
  err = own_and_copy_up (cred, np, &up);
  if (!err)
    err = set_record (np, up, record, len);
  node_lock_disown ();
  return err;
}

/* A passive translator record that is not one of the node types.  */
error_t
netfs_set_translator (struct iouser *cred, struct node *np,
		      const char *argz, mach_msg_type_number_t argzlen)
{
  struct upper_obj *up;
  error_t err;

  node_lock_adopt ();
  err = own_and_copy_up (cred, np, &up);
  if (!err)
    err = set_record (np, up, argz, argzlen);
  node_lock_disown ();
  return err;
}
