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

#include "open.h"
#include "fs_S.h"
#include "ifsock_S.h"
#include "io_S.h"

#include <fcntl.h>
#include <hurd/fshelp.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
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

error_t
netfs_check_open_permissions (struct iouser *user, struct node *np,
			      int flags, int newnode)
{
  error_t err = 0;

  (void) newnode;
  if ((flags & O_WRITE) && write_refused_by_type (np))
    return EROFS;
  if (flags & O_READ)
    err = fshelp_access (&np->nn_stat, S_IREAD, user);
  if (!err && (flags & O_WRITE))
    err = fshelp_access (&np->nn_stat, S_IWRITE, user);
  if (!err && (flags & O_EXEC))
    err = fshelp_access (&np->nn_stat, S_IEXEC, user);
  return err;
}

error_t
netfs_report_access (struct iouser *cred, struct node *np, int *types)
{
  *types = 0;
  if (fshelp_access (&np->nn_stat, S_IREAD, cred) == 0)
    *types |= O_READ;
  if (!write_refused_by_type (np)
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

/* The numbers of the filesystem that would take writes: the upper, or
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
  st->f_namelen = OVL_NAME_MAX;
  if (!ovl_config.writable)
    st->f_flag |= ST_RDONLY;
  return 0;
}

/* Stage 1 writes nothing, so there is nothing to sync, and a goaway
   can never be refused by a failing sync.  */
error_t
netfs_attempt_sync (struct iouser *cred, struct node *np, int wait)
{
  (void) cred, (void) np, (void) wait;
  return 0;
}

error_t
netfs_attempt_syncfs (struct iouser *cred, int wait)
{
  (void) cred, (void) wait;
  return 0;
}

/* ---- server routines libnetfs gets wrong for a proxy ---- */

/* libnetfs has no io_map.  Without one ld.so cannot load a library
   from the overlay.  The layer's own memory object goes to the client,
   through a port opened with exactly the modes of the client's open.  */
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
    err = EROFS;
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
  if (MACH_PORT_VALID (wr))
    mach_port_deallocate (mach_task_self (), wr);
  if (MACH_PORT_VALID (rd))
    *rdobj = rd;
  return 0;
}

/* libnetfs checks nothing here; libdiskfs requires O_WRITE.  */
kern_return_t
netfs_S_file_set_size (struct protid *user, off_t size)
{
  if (!user)
    return EOPNOTSUPP;
  if (size < 0)
    return EINVAL;
  /* open (O_RDONLY | O_TRUNC) arrives here on a port without O_WRITE.
     Linux answers EROFS for it on a read-only overlay, so the read-only
     answer comes before the open-mode check.  */
  return EROFS;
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

/* ---- stage 1 is read-only ---- */

error_t
netfs_attempt_write (struct iouser *cred, struct node *np, loff_t offset,
		     size_t *len, const void *data)
{
  (void) cred, (void) np, (void) offset, (void) len, (void) data;
  return EROFS;
}

error_t
netfs_attempt_set_size (struct iouser *cred, struct node *np, loff_t size)
{
  (void) cred, (void) np, (void) size;
  return EROFS;
}

error_t
netfs_attempt_chown (struct iouser *cred, struct node *np, uid_t uid,
		     uid_t gid)
{
  (void) cred, (void) np, (void) uid, (void) gid;
  return EROFS;
}

error_t
netfs_attempt_chauthor (struct iouser *cred, struct node *np, uid_t author)
{
  (void) cred, (void) np, (void) author;
  return EROFS;
}

error_t
netfs_attempt_chmod (struct iouser *cred, struct node *np, mode_t mode)
{
  (void) cred, (void) np, (void) mode;
  return EROFS;
}

error_t
netfs_attempt_chflags (struct iouser *cred, struct node *np, int flags)
{
  (void) cred, (void) np, (void) flags;
  return EROFS;
}

error_t
netfs_attempt_utimes (struct iouser *cred, struct node *np,
		      struct timespec *atime, struct timespec *mtime)
{
  (void) cred, (void) np, (void) atime, (void) mtime;
  return EROFS;
}

error_t
netfs_attempt_mksymlink (struct iouser *cred, struct node *np,
			 const char *name)
{
  (void) cred, (void) np, (void) name;
  return EROFS;
}

error_t
netfs_attempt_mkdev (struct iouser *cred, struct node *np, mode_t type,
		     dev_t indexes)
{
  (void) cred, (void) np, (void) type, (void) indexes;
  return EROFS;
}

error_t
netfs_set_translator (struct iouser *cred, struct node *np,
		      const char *argz, mach_msg_type_number_t argzlen)
{
  (void) cred, (void) np, (void) argz, (void) argzlen;
  return EROFS;
}

/* The callbacks below are entered with DIR locked and must unlock it.  */

error_t
netfs_attempt_create_file (struct iouser *user, struct node *dir,
			   const char *name, mode_t mode, struct node **np)
{
  (void) user, (void) name, (void) mode;
  *np = NULL;
  pthread_mutex_unlock (&dir->lock);
  return EROFS;
}

error_t
netfs_attempt_mkfile (struct iouser *user, struct node *dir, mode_t mode,
		      struct node **np)
{
  (void) user, (void) mode;
  *np = NULL;
  pthread_mutex_unlock (&dir->lock);
  return EROFS;
}

error_t
netfs_attempt_unlink (struct iouser *user, struct node *dir, const char *name)
{
  (void) user, (void) dir, (void) name;
  return EROFS;
}

error_t
netfs_attempt_rmdir (struct iouser *user, struct node *dir, const char *name)
{
  (void) user, (void) dir, (void) name;
  return EROFS;
}

error_t
netfs_attempt_mkdir (struct iouser *user, struct node *dir, const char *name,
		     mode_t mode)
{
  (void) user, (void) dir, (void) name, (void) mode;
  return EROFS;
}

error_t
netfs_attempt_rename (struct iouser *user, struct node *fromdir,
		      const char *fromname, struct node *todir,
		      const char *toname, int excl)
{
  (void) user, (void) fromdir, (void) fromname, (void) todir, (void) toname;
  (void) excl;
  return EROFS;
}

error_t
netfs_attempt_link (struct iouser *user, struct node *dir, struct node *file,
		    const char *name, int excl)
{
  (void) user, (void) dir, (void) file, (void) name, (void) excl;
  return EROFS;
}
