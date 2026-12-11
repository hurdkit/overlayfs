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
      pthread_mutex_init (&st->lock, NULL);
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
      pthread_mutex_destroy (&st->lock);
      free (st);
    }
}

static __thread struct node *truncate_for;

void
open_grant_truncate (struct node *np)
{
  truncate_for = np;
}

static error_t
open_create (struct peropen *po)
{
  struct node *np = truncate_for;
  struct ovl_open *st;

  truncate_for = NULL;
  if (np != po->np)
    return 0;
  error_t err = open_state (po, &st);
  if (!err)
    st->truncate_granted = true;
  return err;
}

bool
open_take_truncate (struct peropen *po)
{
  struct ovl_open *st;
  bool granted = false;

  pthread_mutex_lock (&open_lock);
  for (st = *open_bucket (po); st && st->po != po; st = st->next)
    ;
  if (st)
    {
      granted = st->truncate_granted;
      st->truncate_granted = false;
    }
  pthread_mutex_unlock (&open_lock);
  return granted;
}

void
open_init (void)
{
  netfs_peropen_create_hook = open_create;
  netfs_peropen_destroy_hook = open_destroy;
}

/* ---- building a snapshot ---- */

struct build
{
  struct dirsnap *snap;
  const struct layer_obj *dir;
  /* The emptiness test: stop at the first entry that is visible.  */
  bool until_visible, visible;
  /* Targets whited out by markers in the layer being walked, so a
     same-layer target is hidden whatever order the layer lists its
     entries in.  Collected by a pre-pass over this layer (see
     build_layers); NULL/empty outside a layer walk. */
  struct dirsnap *markers;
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

/* Is NAME a target of a marker already collected for this layer? */
static bool
layer_marker_hides (struct build *b, const struct layer_dirent *ent)
{
  if (!b->markers)
    return false;
  return dirsnap_has (b->markers, ent);
}

/* Pre-pass over one layer: collect every non-directory ".wh.<target>"
   marker's target, classifying unknown-type entries by probe.  This
   makes the same-layer rule order-independent: without it, a target
   listed before its marker would be added visible and the later
   marker would find the name already owned. */
static error_t
collect_entry (void *ctx, const struct layer_dirent *ent)
{
  struct build *b = ctx;
  size_t tlen;
  const char *target = merge_wh_target (ent->name, ent->namlen, &tlen);
  if (!target)
    return 0;
  if (ent->d_type != DT_UNKNOWN && type_is_known (ent->d_type))
    {
      if (ent->d_type == DT_DIR)
	return 0;		/* a directory marker is ordinary */
    }
  else
    {
      struct probe p;
      layer_probe (b->dir, ent->name, false, &p);
      switch (p.kind)
	{
	case PR_ABSENT:
	  return 0;
	case PR_ERROR:
	  return p.err;
	case PR_WHITEOUT:
	  break;
	default:
	  layer_put (&p.obj);
	  return 0;		/* ordinary entry (incl. directory) */
	}
    }
  {
    struct layer_dirent gone = {
      .name = target, .namlen = tlen, .real_ino = ent->real_ino,
    };
    return dirsnap_add (b->markers, b->dir->layer, &gone, true, DT_CHR);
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

  /* Same-layer marker: the target is hidden in this layer whatever
     the listing order (see collect_entry).  Record the whiteout in
     the snapshot too, so deeper layers stay hidden. */
  if (layer_marker_hides (b, ent))
    {
      struct layer_dirent gone = *ent;
      return dirsnap_add (b->snap, b->dir->layer, &gone, true, DT_CHR);
    }

  /* An OCI ".wh.<target>" entry whiteouts <target>, not itself: hide
     the target name (owned here, dropped at seal) and never show the
     marker.  Recognised by name alone, in every layer, for a
     non-directory entry (a directory of that name is ordinary, as
     in layer_probe).  Entries are fed top layer first, so a marker
     hides only names not already owned by a higher layer: the
     precedence the lookup scan enforces, for free.  The directory
     test cannot rely on the layer's d_type alone (ext2fs reports
     DT_UNKNOWN): an unknown-type marker is classified by probe
     below, and only then taken as a whiteout. */
  {
    size_t tlen;
    const char *target = merge_wh_target (e.name, e.namlen, &tlen);
    if (target && (d_type != DT_DIR && type_is_known (d_type)))
      {
        struct layer_dirent gone = {
          .name = target, .namlen = tlen, .real_ino = e.real_ino,
        };
        if (dirsnap_has (b->snap, &gone))
          return 0;             /* a higher layer owns the target */
        /* Record the whiteout even on the emptiness walk: it must
           hide the target in the layers below, or rmdir would see
           the hidden lower entry as visible.  It is not itself a
           visible entry, so the walk continues past it. */
        return dirsnap_add (b->snap, b->dir->layer, &gone, true, DT_CHR);
      }
  }

  /* A whiteout is a character device, and ext2fs and tmpfs report no
     type at all, so those entries cost a lookup and a stat each.  An
     unknown-type OCI marker reaches here too (the block above only
     takes known non-directories): the probe classifies it, and a
     PR_WHITEOUT answer for a ".wh.<target>" name whiteouts the
     target, not the marker. */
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
	  {
	    size_t tlen;
	    const char *target = merge_wh_target (e.name, e.namlen, &tlen);
	    if (target)
	      {
		struct layer_dirent gone = {
		  .name = target, .namlen = tlen, .real_ino = e.real_ino,
		};
		if (dirsnap_has (b->snap, &gone))
		  return 0;
		return dirsnap_add (b->snap, b->dir->layer, &gone,
				    true, DT_CHR);
	      }
	    whiteout = true;
	    break;
	  }
	default:
	  d_type = IFTODT (p.st.mode);
	  e.real_ino = p.st.real_ino;
	  if (b->dir->layer == OVL_UPPER)
	    node_origin_check (p.st.real_ino, p.st.gen);
	  layer_put (&p.obj);
	}
    }
  if (b->until_visible && !whiteout)
    {
      b->visible = true;
      return ECANCELED;
    }
  return dirsnap_add (b->snap, b->dir->layer, &e, whiteout, d_type);
}

static error_t
build_layers (struct build *b, const struct layer_obj *layers, unsigned n)
{
  error_t err = 0;

  for (unsigned i = 0; !err && i < n; i++)
    {
      struct layer_io io;
      b->dir = &layers[i];
      /* Collect this layer's marker targets first (see
	 collect_entry), then walk entries with them in hand.  The
	 marker set is per-layer: freed before the next layer. */
      err = dirsnap_new (&b->markers);
      if (!err)
	{
	  err = layer_io_open (b->dir, O_READ, &io);
	  if (!err)
	    {
	      err = layer_readdir (&io, collect_entry, b);
	      layer_io_close (&io);
	    }
	}
      if (!err)
	{
	  err = layer_io_open (b->dir, O_READ, &io);
	  if (!err)
	    {
	      err = layer_readdir (&io, build_entry, b);
	      layer_io_close (&io);
	    }
	}
      dirsnap_free (b->markers);
      b->markers = NULL;
    }
  return err;
}

/* Every directory goes through this, merged or not, so a whiteout is
   hidden from listings wherever lookup hides it.  */
error_t
open_build_snapshot (const struct layer_obj *layers, unsigned n,
		     struct dirsnap **out)
{
  struct build b = { .until_visible = false };
  error_t err = dirsnap_new (&b.snap);

  if (!err)
    err = build_layers (&b, layers, n);
  if (err)
    {
      dirsnap_free (b.snap);
      return err;
    }
  dirsnap_seal (b.snap);
  *out = b.snap;
  return 0;
}

/* The same walk and the same rules as the listing, so rmdir and ls
   agree, but it ends at the first visible entry.  Only the whiteouts
   passed on the way are kept, to hide their names in the layers
   below.  */
error_t
open_dir_empty (const struct layer_obj *layers, unsigned n, bool *empty)
{
  struct build b = { .until_visible = true };
  error_t err = dirsnap_new (&b.snap);

  if (!err)
    err = build_layers (&b, layers, n);
  dirsnap_free (b.snap);
  if (b.visible)
    err = 0;
  *empty = !b.visible;
  return err;
}

error_t
open_get_layers (struct node *np, struct layer_obj **out, unsigned *n)
{
  unsigned count = node_nlayers (np);
  struct layer_obj *layers = calloc (count, sizeof *layers);
  if (!layers)
    return ENOMEM;
  for (unsigned i = 0; i < count; i++)
    {
      layers[i] = *node_layer_dir (np, i);
      layer_ref (&layers[i]);
    }
  *out = layers;
  *n = count;
  return 0;
}

void
open_put_layers (struct layer_obj *layers, unsigned n)
{
  for (unsigned i = 0; i < n; i++)
    layer_put (&layers[i]);
  free (layers);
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
record_at (const uint64_t dot_ino[2], const struct dirsnap *snap,
	   size_t index, struct record *r)
{
  ovl_ino_t ino;

  if (index < 2)
    {
      *r = (struct record) { "..", index + 1, dot_ino[index], DT_DIR };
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
  struct layer_obj *layers = NULL;
  unsigned nlayers = 0;
  uint64_t dot_ino[2];
  struct ovl_open *st;
  struct node *np;
  error_t err;

  if (!user)
    return EOPNOTSUPP;
  np = user->po->np;
  err = open_state (user->po, &st);
  if (err)
    return err;
  pthread_mutex_lock (&st->lock);

  /* The node lock covers the checks and the copy of the layer handles
     only.  The listing is built from the copies with no lock, so a slow
     layer does not hold up lookups in this directory.  */
  node_lock (np);
  if (!(user->po->openstat & O_READ))
    err = EBADF;
  else if (!node_is_dir (np))
    err = ENOTDIR;
  else if (entry < 0)
    err = EINVAL;
  else if (np->nn->detached)
    err = ENOENT;
  if (!err)
    {
      struct node *parent = np->nn->parent ? np->nn->parent : np;
      dot_ino[0] = np->nn->ino.v;
      dot_ino[1] = parent->nn->ino.v;
      if (!st->snap || entry == 0)
	err = open_get_layers (np, &layers, &nlayers);
    }
  node_unlock (np);

  if (!err && layers)
    {
      struct dirsnap *fresh;
      err = open_build_snapshot (layers, nlayers, &fresh);
      open_put_layers (layers, nlayers);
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
      err = record_at (dot_ino, st->snap, end, &r);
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
      record_at (dot_ino, st->snap, i, &r);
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
  pthread_mutex_unlock (&st->lock);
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
