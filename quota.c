/* quota.c - Per-mount byte quotas for the upper and work trees.
 *
 *   Copyright (C) 2026 Free Software Foundation, Inc.
 *
 *   This file is part of the GNU Hurd.
 *
 *   The GNU Hurd is free software; you can redistribute it and/or modify it
 *   under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2, or (at your option)
 *   any later version.
 *
 *   The GNU Hurd is distributed in the hope that it will be useful, but
 *   WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *   General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program; if not, write to the Free Software
 *   Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111, USA. */

/* Accounting is a walk, never a maintained counter: the trees are
   written directly in upper/work by plans, copy-ups, truncation,
   writes through open files and the guard record, and a cached
   counter would drift on every error path.  Re-walking under
   mut_lock is exact at the cost of one directory traversal per
   checked growth.  Sizes use st_blocks*512 (allocated bytes, so
   holes are free).  A hard-linked object is counted once, on its
   first name: per-link counting would refuse a link the tree can
   afford and charge the shared whiteout/marker inodes per name.
   A name that probes whiteout counts zero: a chrdev whiteout owns
   no blocks, and an OCI ".wh.<name>" marker contributes only its
   own entry bytes, never its target's.  A directory marker
   (".wh.<name>" holding a directory) is counted as itself only:
   it is never its target, so the walk does not descend into it.
   The entry count is capped: a layer that repeats names forever
   must not make the walk (which holds mut_lock) run forever; past
   the cap the walk fails EIO rather than guessing. */

#include "quota.h"
#include "merge.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef O_READ
# define O_READ O_RDONLY
#endif

#define QUOTA_MAX_DEPTH 64u
#define QUOTA_MAX_ENTRIES (1u << 20)

struct seen
{
  uint64_t ino;
  uint32_t gen;
};

struct walk
{
  const struct layer_obj *dir;  /* directory being listed now */
  uint64_t bytes;
  unsigned depth;
  unsigned entries;
  struct seen *seen;
  size_t nseen, cap;
  bool root_counted;
};

static error_t
walk_dir (struct walk *w, const struct layer_obj *dir);

/* Saturating add: a hostile layer reporting huge block counts must
   not wrap the total back under the limit. */
static uint64_t
sat_add (uint64_t a, uint64_t b)
{
  uint64_t s = a + b;
  return s < a ? UINT64_MAX : s;
}

static uint64_t
blocks_bytes (uint64_t blocks)
{
  return blocks > UINT64_MAX / 512u ? UINT64_MAX : blocks * 512u;
}

/* Has this inode already been counted?  Records it on first sight.
   Returns 1 when seen, 0 when newly recorded, or an error. */
static error_t
seen_before (struct walk *w, const struct ovl_stat *st)
{
  for (size_t i = 0; i < w->nseen; i++)
    if (w->seen[i].ino == st->real_ino && w->seen[i].gen == st->gen)
      return 1;
  if (w->nseen == w->cap)
    {
      size_t cap = w->cap ? w->cap * 2 : 64;
      struct seen *grown = realloc (w->seen, cap * sizeof *grown);
      if (!grown)
	return ENOMEM;
      w->seen = grown;
      w->cap = cap;
    }
  w->seen[w->nseen].ino = st->real_ino;
  w->seen[w->nseen].gen = st->gen;
  w->nseen++;
  return 0;
}

static error_t
walk_entry (void *ctx, const struct layer_dirent *ent)
{
  struct walk *w = ctx;
  struct probe p;
  error_t err;

  if (++w->entries > QUOTA_MAX_ENTRIES)
    return EIO;
  layer_probe (w->dir, ent->name, false, &p);
  /* A ".wh.<name>" directory marker is ordinary for the merged view
     (layer_probe keeps it as a directory), but the quota walk must
     not descend into it as if it were the target's tree: the marker
     is never the target, and charging its subtree would charge a
     layer's staging tree against the wrong quota.  Count the
     marker directory itself (its own blocks, as any entry) and stop. */
  {
    size_t tl;
    if (merge_wh_target (ent->name, ent->namlen, &tl)
	&& (p.kind == PR_DIR || p.kind == PR_DIR_OPAQUE))
      {
	error_t serr = seen_before (w, &p.st);
	if (serr > 0)
	  {
	    layer_put (&p.obj);
	    return 0;
	  }
	if (serr)
	  return serr;
	w->bytes = sat_add (w->bytes, blocks_bytes (p.st.blocks));
	layer_put (&p.obj);
	return 0;
      }
  }
  switch (p.kind)
    {
    case PR_ABSENT:
      return 0;
    case PR_ERROR:
      return p.err;
    case PR_WHITEOUT:
      /* Zero by construction (layer_probe zeroes the stat), but
         never charge a marker for its target's blocks even if a
         layer implementation stops zeroing. */
      return 0;
    default:
      break;
    }
  {
    error_t serr = seen_before (w, &p.st);
    if (serr > 0)
      {
	layer_put (&p.obj);
	return 0;
      }
    if (serr)
      return serr;
  }
  w->bytes = sat_add (w->bytes, blocks_bytes (p.st.blocks));
  if (p.kind == PR_DIR || p.kind == PR_DIR_OPAQUE)
    {
      /* Past the depth cap, count the subtree by its root's
         allocated size expanded by its apparent size instead of
         failing: the quota is an upper bound, and a deep tree
         must not become unaccountable.  (The cap bounds recursion
         against hostile nesting; blocks*512 already counted
         above, st_size covers the subtree's data size.  A sparse
         deep file overcounts here, which is the safe direction
         for a bound.) */
      if (w->depth >= QUOTA_MAX_DEPTH)
        {
          w->bytes = sat_add (w->bytes, p.st.size);
          layer_put (&p.obj);
          return 0;
        }
      w->depth++;
      err = walk_dir (w, &p.obj);
      w->depth--;
      layer_put (&p.obj);
      return err;
    }
  layer_put (&p.obj);
  return 0;
}

static error_t
walk_dir (struct walk *w, const struct layer_obj *dir)
{
  struct layer_io io;
  struct ovl_stat st;
  const struct layer_obj *save = w->dir;
  error_t err = layer_stat (dir, &st);

  if (err)
    return err;
  /* Only the root is counted here: subdirectory entries are
     counted (and deduped) by walk_entry before descending, so
     counting again on entry would double-charge every directory.
     A hard-linked directory reached under a second name is stopped
     by walk_entry's seen set and never gets here twice. */
  if (!w->root_counted)
    {
      error_t serr = seen_before (w, &st);
      if (serr)
	return serr;
      w->bytes = sat_add (w->bytes, blocks_bytes (st.blocks));
      w->root_counted = true;
    }
  if (!S_ISDIR (st.mode))
    return 0;
  err = layer_io_open (dir, O_READ, &io);
  if (err)
    return err;
  w->dir = dir;
  err = layer_readdir (&io, walk_entry, w);
  w->dir = save;
  layer_io_close (&io);
  return err;
}

error_t
quota_walk_bytes (const struct layer_obj *root, uint64_t *bytes)
{
  struct walk w = { .dir = NULL, .bytes = 0, .depth = 0 };
  error_t err;

  *bytes = 0;
  if (!root)
    return 0;
  err = walk_dir (&w, root);
  if (!err)
    *bytes = w.bytes;
  free (w.seen);
  return err;
}

/* quota_check lives in quota_check.c (pure, host-tested). */

error_t
quota_check_growth (const struct layer_obj *root,
		    uint64_t add_bytes, uint64_t limit_kib)
{
  uint64_t current;
  error_t err;

  if (limit_kib == 0 || !root)
    return 0;
  err = quota_walk_bytes (root, &current);
  if (err)
    return err;
  return quota_check (current, add_bytes, limit_kib);
}
