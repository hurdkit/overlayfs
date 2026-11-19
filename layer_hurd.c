/* layer_hurd.c - Every RPC the overlay sends to a layer.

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

#include "layer.h"
#include "stats.h"

#include <dirent.h>
#include <fcntl.h>
#include <hurd.h>
#include <hurd/auth.h>
#include <hurd/fs.h>
#include <hurd/ifsock.h>
#include <hurd/io.h>
#include <limits.h>
#include <mach.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>

/* st_fsid of each layer root.  Written by layer_open_root before the
   server loop starts.  */
static dev_t layer_fsid[OVL_MAX_LOWER + 1];

#define OBJ_FLAGS (O_NOTRANS | O_NOLINK)
#define READDIR_CHUNK (128u << 10)
#define TRANSLATOR_MAX (64u << 10)
#define WITHIN_MAX_STEPS 4096

/* A layer is another server and may be dead or lying.  Only a Hurd
   errno passes; a Mach or MIG code means the conversation failed.  */
static error_t
layer_err (kern_return_t err)
{
  if (err == 0 || ((unsigned int) err >> 26) == 0x10)
    return err;
  return EIO;
}

static void
port_drop (mach_port_t port)
{
  if (MACH_PORT_VALID (port))
    mach_port_deallocate (mach_task_self (), port);
}

static error_t
reauthenticate (mach_port_t *obj)
{
  mach_port_t ref = mach_reply_port ();
  mach_port_t fresh = MACH_PORT_NULL;
  error_t err;

  OVL_COUNT (rpc_reauth);
  err = io_reauthenticate (*obj, ref, MACH_MSG_TYPE_MAKE_SEND);
  if (!err)
    err = __USEPORT (AUTH, auth_user_authenticate (port, ref,
						   MACH_MSG_TYPE_MAKE_SEND,
						   &fresh));
  mach_port_destroy (mach_task_self (), ref);
  port_drop (*obj);
  *obj = fresh;
  if (!err && !MACH_PORT_VALID (fresh))
    err = EIO;
  return layer_err (err);
}

/* One dir_lookup of at most one component.  A reply that would send us
   anywhere else is refused.  */
static error_t
lookup_one (mach_port_t dir, const char *name, int flags, mach_port_t *out)
{
  retry_type do_retry = FS_RETRY_NORMAL;
  string_t retry_name = "";
  mach_port_t port = MACH_PORT_NULL;
  error_t err;

  OVL_COUNT (rpc_dir_lookup);
  err = dir_lookup (dir, (char *) name, flags, 0, &do_retry, retry_name,
		    &port);
  if (err)
    return layer_err (err);
  if (retry_name[0] != '\0' || !MACH_PORT_VALID (port)
      || (do_retry != FS_RETRY_NORMAL && do_retry != FS_RETRY_REAUTH))
    {
      port_drop (port);
      return EIO;
    }
  if (do_retry == FS_RETRY_REAUTH)
    {
      err = reauthenticate (&port);
      if (err)
	return err;
    }
  *out = port;
  return 0;
}

static error_t
convert_stat (const io_statbuf_t *st, struct ovl_stat *out)
{
  switch (st->st_mode & S_IFMT)
    {
    case S_IFREG: case S_IFDIR: case S_IFCHR: case S_IFBLK:
    case S_IFIFO: case S_IFSOCK:
      break;
    case S_IFLNK:
      if (st->st_size < 0 || st->st_size > OVL_SYMLINK_MAX)
	return EIO;
      break;
    default:
      return EIO;
    }
  if (st->st_ino == 0 || st->st_size < 0)
    return EIO;

  out->real_ino = st->st_ino;
  out->gen = st->st_gen;
  out->mode = st->st_mode & (S_IFMT | S_ISUID | S_ISGID | S_ISVTX
			     | S_IRWXU | S_IRWXG | S_IRWXO
			     | S_IUSEUNK | S_IUNKNOWN);
  out->passive_trans = (st->st_mode & S_IPTRANS) != 0;
  out->nlink = st->st_nlink;
  out->uid = st->st_uid;
  out->gid = st->st_gid;
  out->author = st->st_author;
  out->size = st->st_size;
  out->rdev = st->st_rdev;
  out->atime_s = st->st_atim.tv_sec;
  out->atime_ns = st->st_atim.tv_nsec;
  out->mtime_s = st->st_mtim.tv_sec;
  out->mtime_ns = st->st_mtim.tv_nsec;
  out->ctime_s = st->st_ctim.tv_sec;
  out->ctime_ns = st->st_ctim.tv_nsec;
  out->blocks = st->st_blocks;
  out->blksize = st->st_blksize;
  out->flags = st->st_flags & 0xffff;
  return 0;
}

static error_t
stat_port (mach_port_t port, io_statbuf_t *st)
{
  OVL_COUNT (rpc_io_stat);
  return layer_err (io_stat (port, st));
}

/* Stat an object of LAYER.  An object on another filesystem than its
   layer root got there through a translator or a lying layer.  */
static error_t
stat_in_layer (mach_port_t port, uint8_t layer, struct ovl_stat *out)
{
  io_statbuf_t st;
  error_t err = stat_port (port, &st);
  if (!err && st.st_fsid != layer_fsid[layer])
    err = EIO;
  if (!err)
    err = convert_stat (&st, out);
  return err;
}

static error_t
open_dir_path (const char *path, mach_port_t *port, io_statbuf_t *st)
{
  file_t f = file_name_lookup (path, 0, 0);
  if (!MACH_PORT_VALID (f))
    return errno;
  error_t err = stat_port (f, st);
  if (!err && !S_ISDIR (st->st_mode))
    err = ENOTDIR;
  if (err)
    port_drop (f);
  else
    *port = f;
  return err;
}

error_t
layer_open_root (const char *path, uint8_t layer, struct layer_obj *root,
		 struct ovl_stat *out)
{
  io_statbuf_t st;
  mach_port_t port;
  error_t err = open_dir_path (path, &port, &st);
  if (!err)
    err = convert_stat (&st, out);
  if (err)
    return err;
  layer_fsid[layer] = st.st_fsid;
  root->handle = port;
  root->layer = layer;
  return 0;
}

error_t
layer_open_work (const char *path, const struct layer_obj *upper_root,
		 struct layer_obj *work)
{
  io_statbuf_t st;
  mach_port_t port;
  error_t err = open_dir_path (path, &port, &st);
  if (err)
    return err;
  if (st.st_fsid != layer_fsid[upper_root->layer])
    {
      port_drop (port);
      return EXDEV;
    }
  work->handle = port;
  work->layer = upper_root->layer;
  return 0;
}

void
layer_from_port (uintptr_t port, struct layer_obj *obj)
{
  obj->handle = port;
  obj->layer = OVL_UPPER;
}

error_t
layer_ancestry (const struct layer_obj *obj, struct layer_id **out, size_t *n)
{
  struct layer_id *ids = NULL;
  size_t count = 0, cap = 0;
  mach_port_t cur = obj->handle;
  io_statbuf_t st;
  error_t err;

  mach_port_mod_refs (mach_task_self (), cur, MACH_PORT_RIGHT_SEND, 1);
  for (;;)
    {
      err = stat_port (cur, &st);
      if (err)
	break;
      /* The root is its own parent.  */
      if (count > 0 && ids[count - 1].fs == (uint64_t) st.st_fsid
	  && ids[count - 1].ino == st.st_ino)
	break;
      if (count == WITHIN_MAX_STEPS)
	{
	  err = ELOOP;
	  break;
	}
      if (count == cap)
	{
	  cap = cap ? cap * 2 : 16;
	  struct layer_id *grown = realloc (ids, cap * sizeof *ids);
	  if (!grown)
	    {
	      err = ENOMEM;
	      break;
	    }
	  ids = grown;
	}
      ids[count++] = (struct layer_id) { st.st_fsid, st.st_ino };

      mach_port_t parent = file_name_lookup_under (cur, "..", 0, 0);
      if (!MACH_PORT_VALID (parent))
	{
	  err = errno;
	  break;
	}
      port_drop (cur);
      cur = parent;
    }
  port_drop (cur);

  if (err)
    free (ids);
  else
    {
      *out = ids;
      *n = count;
    }
  return err;
}

void
layer_ref (struct layer_obj *obj)
{
  mach_port_mod_refs (mach_task_self (), obj->handle,
		      MACH_PORT_RIGHT_SEND, 1);
}

void
layer_put (struct layer_obj *obj)
{
  port_drop (obj->handle);
  obj->handle = MACH_PORT_NULL;
}

void
layer_probe (const struct layer_obj *dir, const char *name,
	     bool want_opaque, struct probe *out)
{
  mach_port_t port, marker;
  error_t err;

  memset (out, 0, sizeof *out);
  err = lookup_one (dir->handle, name, OBJ_FLAGS, &port);
  if (err == ENOENT || err == ENAMETOOLONG)
    {
      out->kind = PR_ABSENT;
      return;
    }
  if (!err)
    {
      err = stat_in_layer (port, dir->layer, &out->st);
      if (err)
	port_drop (port);
    }
  if (err)
    {
      out->kind = PR_ERROR;
      out->err = err;
      return;
    }

  if (S_ISCHR (out->st.mode) && out->st.rdev == 0)
    {
      port_drop (port);
      out->kind = PR_WHITEOUT;
      return;
    }

  out->kind = S_ISDIR (out->st.mode) ? PR_DIR : PR_NONDIR;
  if (out->kind == PR_DIR && want_opaque)
    {
      err = lookup_one (port, OVL_OPAQUE_NAME, OBJ_FLAGS, &marker);
      if (!err)
	{
	  port_drop (marker);
	  out->kind = PR_DIR_OPAQUE;
	}
      else if (err != ENOENT)
	{
	  /* Unknown opacity must not be read as "merge with what is
	     below".  */
	  port_drop (port);
	  out->kind = PR_ERROR;
	  out->err = err;
	  return;
	}
    }
  out->obj.handle = port;
  out->obj.layer = dir->layer;
}

error_t
layer_stat (const struct layer_obj *obj, struct ovl_stat *st)
{
  return stat_in_layer (obj->handle, obj->layer, st);
}

error_t
layer_io_open (const struct layer_obj *obj, int modes, struct layer_io *io)
{
  mach_port_t port;
  error_t err = lookup_one (obj->handle, "", modes | OBJ_FLAGS | O_NOATIME,
			    &port);
  if (err)
    return err;
  io->handle = port;
  io->modes = modes;
  return 0;
}

void
layer_io_close (struct layer_io *io)
{
  port_drop (io->handle);
  io->handle = MACH_PORT_NULL;
  io->modes = 0;
}

error_t
layer_read (const struct layer_io *io, off_t off, size_t *len, void *buf)
{
  mach_msg_type_number_t want = *len > INT_MAX ? INT_MAX : *len;
  mach_msg_type_number_t got = want;
  data_t data = buf;
  error_t err;

  OVL_COUNT (rpc_io_read);
  err = io_read (io->handle, &data, &got, off, want);
  if (err)
    return layer_err (err);
  if (got > want)
    err = EIO;
  else if (data != buf)
    memcpy (buf, data, got);
  if (data != buf && got != 0)
    vm_deallocate (mach_task_self (), (vm_address_t) data, got);
  if (!err)
    *len = got;
  return err;
}

error_t
layer_get_translator (const struct layer_obj *obj, char **argz,
		      size_t *argz_len)
{
  data_t data = NULL;
  mach_msg_type_number_t len = 0;
  error_t err;

  OVL_COUNT (rpc_other);
  err = layer_err (file_get_translator (obj->handle, &data, &len));
  if (err)
    return err;
  if (len == 0 || len > TRANSLATOR_MAX || data[len - 1] != '\0')
    err = EIO;
  else if (!(*argz = malloc (len)))
    err = ENOMEM;
  else
    {
      memcpy (*argz, data, len);
      *argz_len = len;
    }
  if (len != 0)
    vm_deallocate (mach_task_self (), (vm_address_t) data, len);
  return err;
}

error_t
layer_readdir (const struct layer_io *dir,
	       error_t (*fn) (void *ctx, const struct layer_dirent *ent),
	       void *ctx)
{
  unsigned total = 0;

  for (;;)
    {
      data_t data = NULL;
      mach_msg_type_number_t len = 0;
      int amount = 0;
      struct layer_dirent ent;
      size_t pos = 0;
      unsigned parsed = 0;
      error_t err, end = 0;

      OVL_COUNT (rpc_dir_readdir);
      err = layer_err (dir_readdir (dir->handle, &data, &len, total, -1,
				    READDIR_CHUNK, &amount));
      if (err)
	return err;

      while (!err && !(end = wire_dirent_next (data, len, &pos, &ent)))
	{
	  parsed++;
	  if (++total > OVL_DIR_MAX_RECORDS)
	    err = EIO;
	  else if (ent.real_ino != 0
		   && !(ent.name[0] == '.'
			&& (ent.namlen == 1
			    || (ent.namlen == 2 && ent.name[1] == '.'))))
	    err = fn (ctx, &ent);
	}
      if (!err && end != ENOENT)
	err = end;
      if (len != 0)
	vm_deallocate (mach_task_self (), (vm_address_t) data, len);
      if (err || parsed == 0)
	return err;
    }
}

error_t
layer_map (const struct layer_io *io, uintptr_t *rdobj, uintptr_t *wrobj)
{
  mach_port_t rd = MACH_PORT_NULL, wr = MACH_PORT_NULL;
  error_t err;

  OVL_COUNT (rpc_other);
  err = layer_err (io_map (io->handle, &rd, &wr));
  if (!err)
    {
      *rdobj = rd;
      *wrobj = wr;
    }
  return err;
}

error_t
layer_getsockaddr (const struct layer_obj *obj, uintptr_t *addr)
{
  mach_port_t port = MACH_PORT_NULL;
  error_t err;

  OVL_COUNT (rpc_other);
  err = layer_err (ifsock_getsockaddr (obj->handle, &port));
  if (!err)
    *addr = port;
  return err;
}

error_t
layer_statfs (const struct layer_obj *obj, void *statfs_buf)
{
  OVL_COUNT (rpc_other);
  return layer_err (file_statfs (obj->handle, statfs_buf));
}
