/* readdir.c - Per-open state and the merged directory listing.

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

#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>

/* ---- the per-open side table ---- */

#define OPEN_BUCKETS 1024

/* Leaf lock.  */
static pthread_mutex_t open_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ovl_open *open_table[OPEN_BUCKETS];

static struct ovl_open **
open_bucket (struct peropen *po)
{
  return &open_table[((uintptr_t) po * 0x9e3779b97f4a7c15ull) >> 54];
}

error_t
open_state (struct peropen *po, struct ovl_open **out)
{
  struct ovl_open *st;

  pthread_mutex_lock (&open_lock);
  for (st = *open_bucket (po); st && st->po != po; st = st->next)
    ;
  if (!st && (st = calloc (1, sizeof *st)))
    {
      st->po = po;
      st->next = *open_bucket (po);
      *open_bucket (po) = st;
    }
  pthread_mutex_unlock (&open_lock);

  *out = st;
  return st ? 0 : ENOMEM;
}

static void
open_destroy (struct peropen *po)
{
  struct ovl_open **link, *st;

  pthread_mutex_lock (&open_lock);
  for (link = open_bucket (po); (st = *link) && st->po != po;
       link = &st->next)
    ;
  if (st)
    *link = st->next;
  pthread_mutex_unlock (&open_lock);

  if (st)
    {
      layer_io_close (&st->map_io);
      dirsnap_free (st->snap);
      free (st);
    }
}

void
open_init (void)
{
  netfs_peropen_destroy_hook = open_destroy;
}

/* ---- building a snapshot ---- */

struct build
{
  struct dirsnap *snap;
  const struct layer_obj *dir;
};

static bool
type_is_known (uint8_t d_type)
{
  switch (d_type)
    {
    case DT_FIFO: case DT_DIR: case DT_BLK: case DT_REG: case DT_LNK:
    case DT_SOCK:
      return true;
    default:
      return false;
    }
}

static error_t
build_entry (void *ctx, const struct layer_dirent *ent)
{
  struct build *b = ctx;
  struct layer_dirent e = *ent;
  uint8_t d_type = ent->d_type;
  bool whiteout = false;

  if (dirsnap_has (b->snap, ent) || merge_name_reserved (e.name, e.namlen))
    return 0;

  /* A whiteout is a character device, and ext2fs and tmpfs report no
     type at all, so those entries cost a lookup and a stat each.  */
  if (!type_is_known (d_type))
    {
      struct probe p;
      layer_probe (b->dir, e.name, false, &p);
      switch (p.kind)
	{
	case PR_ABSENT:
	  return 0;
	case PR_ERROR:
	  return p.err;
	case PR_WHITEOUT:
	  whiteout = true;
	  break;
	default:
	  d_type = IFTODT (p.st.mode);
	  e.real_ino = p.st.real_ino;
	  layer_put (&p.obj);
	}
    }
  return dirsnap_add (b->snap, b->dir->layer, &e, whiteout, d_type);
}

/* Every directory goes through this, merged or not, so a whiteout is
   hidden from listings wherever lookup hides it.  NP locked.  */
static error_t
build_snapshot (struct node *np, struct dirsnap **out)
{
  struct build b;
  error_t err = dirsnap_new (&b.snap);

  for (unsigned i = 0; !err && i < node_nlayers (np); i++)
    {
      struct layer_io io;
      b.dir = node_layer_dir (np, i);
      err = layer_io_open (b.dir, O_READ, &io);
      if (!err)
	{
	  err = layer_readdir (&io, build_entry, &b);
	  layer_io_close (&io);
	}
    }
  if (err)
    {
      dirsnap_free (b.snap);
      return err;
    }
  dirsnap_seal (b.snap);
  *out = b.snap;
  return 0;
}

/* ---- emitting records ---- */

/* The name starts at offset 12 of a struct dirent, and records are
   aligned for its 8-byte d_ino.  */
#define RECORD_SIZE(namlen) \
  ((offsetof (struct dirent, d_name) + (namlen) + 1 + 7) & ~(size_t) 7)

/* glibc asks for a whole directory at once.  A reply is cut here and
   the client continues from the entry number it reached.  */
#define REPLY_MAX (1u << 20)

struct record
{
  const char *name;
  size_t namlen;
  uint64_t ino;
  uint8_t d_type;
};

static error_t
record_at (struct node *np, const struct dirsnap *snap, size_t index,
	   struct record *r)
{
  ovl_ino_t ino;

  if (index < 2)
    {
      struct node *of = index == 1 && np->nn->parent ? np->nn->parent : np;
      *r = (struct record) { "..", index + 1, of->nn->ino.v, DT_DIR };
      return 0;
    }
  const struct dirsnap_ent *e = dirsnap_at (snap, index - 2);
  error_t err = ino_of (e->layer, e->real_ino, &ino);
  if (!err)
    *r = (struct record) { e->name, e->namlen, ino.v, e->d_type };
  return err;
}

kern_return_t
netfs_S_dir_readdir (struct protid *user, data_t *data,
		     mach_msg_type_number_t *datacnt,
		     boolean_t *data_dealloc, int entry, int nentries,
		     vm_size_t bufsiz, int *amt)
{
  struct ovl_open *st;
  struct node *np;
  error_t err = 0;

  if (!user)
    return EOPNOTSUPP;
  np = user->po->np;
  node_lock (np);

  if (!(user->po->openstat & O_READ))
    err = EBADF;
  else if (!node_is_dir (np))
    err = ENOTDIR;
  else if (entry < 0)
    err = EINVAL;
  if (!err)
    err = open_state (user->po, &st);
  if (!err && (!st->snap || entry == 0))
    {
      struct dirsnap *fresh;
      err = build_snapshot (np, &fresh);
      if (!err)
	{
	  dirsnap_free (st->snap);
	  st->snap = fresh;
	}
    }
  if (err)
    goto out;

  size_t total = dirsnap_count (st->snap) + 2;
  size_t limit = bufsiz != 0 && bufsiz < REPLY_MAX ? bufsiz : REPLY_MAX;
  size_t first = entry, end = first, size = 0;
  struct record r;

  while (end < total && (nentries < 0 || end - first < (size_t) nentries))
    {
      err = record_at (np, st->snap, end, &r);
      if (err)
	goto out;
      size_t rec = RECORD_SIZE (r.namlen);
      if (end > first && size + rec > limit)
	break;
      size += rec;
      end++;
    }

  /* Past the last entry the reply is empty; a zero-length mmap would
     fail.  */
  *amt = end - first;
  *data_dealloc = 1;
  if (size == 0)
    {
      *datacnt = 0;
      goto out;
    }
  if (size > *datacnt)
    {
      void *buf = mmap (0, size, PROT_READ | PROT_WRITE, MAP_ANON, 0, 0);
      if (buf == MAP_FAILED)
	{
	  err = ENOMEM;
	  goto out;
	}
      *data = buf;
    }
  *datacnt = size;

  char *p = *data;
  for (size_t i = first; i < end; i++)
    {
      record_at (np, st->snap, i, &r);
      size_t rec = RECORD_SIZE (r.namlen);
      struct dirent *d = (struct dirent *) p;
      memset (p, 0, rec);
      d->d_ino = r.ino;
      d->d_reclen = rec;
      d->d_type = r.d_type;
      d->d_namlen = r.namlen;
      memcpy (d->d_name, r.name, r.namlen);
      p += rec;
    }

 out:
  node_unlock (np);
  return err;
}

error_t
netfs_get_dirents (struct iouser *cred, struct node *dir, int entry,
		   int nentries, char **data, mach_msg_type_number_t *datacnt,
		   vm_size_t bufsiz, int *amt)
{
  /* Only libnetfs's own netfs_S_dir_readdir calls this, and the one
     above replaces it.  */
  (void) cred, (void) dir, (void) entry, (void) nentries, (void) data;
  (void) datacnt, (void) bufsiz, (void) amt;
  return EOPNOTSUPP;
}
