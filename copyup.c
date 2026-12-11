/* copyup.c - Bringing an object into upper.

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

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

struct txn_env ovl_env;

/* Leaf lock: the cu_busy flags.  */
static pthread_mutex_t cu_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cu_done = PTHREAD_COND_INITIALIZER;

error_t
copyup_writable (void)
{
  return ovl_config.writable && !ovl_env.failed ? 0 : EROFS;
}

error_t
quota_grow_upper (uint64_t add_bytes)
{
  if (!ovl_config.have_upper)
    return 0;
  return quota_check_growth (&ovl_env.upper_root.o, add_bytes,
			     ovl_config.upper_quota_kib);
}

error_t
quota_grow_work (uint64_t add_bytes)
{
  if (!ovl_config.have_upper)
    return 0;
  return quota_check_growth (&ovl_env.work.o, add_bytes,
			     ovl_config.work_quota_kib);
}

/* The record that makes an upper file what the lower object ST is: its
   type, or its passive translator.  *ARGZ is malloced, or NULL for a
   plain file or directory.  */
static error_t
type_record (const struct layer_obj *lower, const struct ovl_stat *st,
	     char **argz, size_t *len)
{
  char buf[64];
  int n;

  *argz = NULL;
  *len = 0;
  switch (st->mode & S_IFMT)
    {
    case S_IFLNK:
      {
	size_t head = sizeof OVL_REC_SYMLINK, got = st->size;
	struct layer_io io;
	char *rec = malloc (head + st->size + 1);
	error_t err = rec ? layer_io_open (lower, O_READ, &io) : ENOMEM;
	if (!err)
	  {
	    err = layer_read (&io, 0, &got, rec + head);
	    layer_io_close (&io);
	    if (!err && got != st->size)
	      err = EIO;
	  }
	if (err)
	  {
	    free (rec);
	    return err;
	  }
	memcpy (rec, OVL_REC_SYMLINK, head);
	rec[head + got] = '\0';
	*argz = rec;
	*len = head + got + 1;
	return 0;
      }
    case S_IFCHR:
    case S_IFBLK:
      /* A shortcut device (ext2fs chrdev/blkdev inode) stats rdev==0:
	 the device numbers live only in the synthesized translator
	 record.  Synthesizing from st_rdev here would mint a 0:0
	 device -- indistinguishable from a whiteout.  Fetch the
	 layer's real record instead; fall back to rdev synthesis only
	 for a genuine device node with no record. */
      err:;
      {
	error_t gerr = layer_get_translator (lower, argz, len);
	if (!gerr && *len > 0)
	  return 0;
	free (*argz);
	*argz = NULL;
	*len = 0;
      }
      n = snprintf (buf, sizeof buf, "%s%c%u%c%u",
		    S_ISCHR (st->mode) ? OVL_REC_CHRDEV : OVL_REC_BLKDEV, 0,
		    major (st->rdev), 0, minor (st->rdev)) + 1;
      break;
    case S_IFIFO:
      n = snprintf (buf, sizeof buf, "%s", OVL_REC_FIFO) + 1;
      break;
    case S_IFSOCK:
      n = snprintf (buf, sizeof buf, "%s", OVL_REC_IFSOCK) + 1;
      break;
    default:
      return st->passive_trans ? layer_get_translator (lower, argz, len) : 0;
    }
  if (!(*argz = malloc (n)))
    return ENOMEM;
  memcpy (*argz, buf, n);
  *len = n;
  return 0;
}

static void
attrs_of (const struct ovl_stat *st, const char *argz, size_t len,
	  struct new_attrs *at)
{
  *at = (struct new_attrs)
    {
      .mode = st->mode & 07777,
      .uid = st->uid, .gid = st->gid, .author = st->author,
      .set_times = true,
      .atime_s = st->atime_s, .atime_ns = st->atime_ns,
      .mtime_s = st->mtime_s, .mtime_ns = st->mtime_ns,
      .type_argz = argz, .type_argz_len = len,
    };
}

/* Copy up D, whose parent has an upper directory.  mut_lock held.  */
static error_t
copyup_one_dir (struct mut *m, struct node *d)
{
  struct node *held[] = { d, d->nn->parent };
  struct txn_args args = { 0 };
  struct new_attrs attrs;
  struct ovl_stat lst, ust, restore;
  struct plan plan;
  bool committed = false;
  char *argz = NULL;
  size_t argz_len = 0;
  error_t err;

  mut_lock_nodes (m, held, 2);
  if (d->nn->detached || held[1]->nn->detached)
    err = ENOENT;
  else
    err = layer_stat (&d->nn->lowers[0], &lst);
  /* Directory copy-up carries no data, but the same mutable-lower
     guard applies cheaply: re-stat before the plan runs and refuse
     a lower directory that changed type or generation under us
     (plan §5).  Attributes are re-read by the plan itself.  */
  if (!err)
    {
      struct ovl_stat now;
      error_t rerr = layer_stat (&d->nn->lowers[0], &now);
      if (rerr)
	err = rerr;
      else if (now.gen != lst.gen
	       || (now.mode & S_IFMT) != (lst.mode & S_IFMT)
	       || !S_ISDIR (now.mode))
	err = ESTALE;
    }
  if (!err)
    err = type_record (&d->nn->lowers[0], &lst, &argz, &argz_len);
  if (!err)
    err = layer_stat (&node_upper (held[1])->o, &restore);
  /* A copied-up directory allocates its own blocks in upper
     (mut_lock held here): charge them before the plan runs. */
  if (!err)
    err = quota_grow_upper ((uint64_t) lst.blocks * 512u);
  if (!err)
    {
      attrs_of (&lst, argz, argz_len, &attrs);
      err = plan_copyup (true, false, false, &plan);
      args.src_dir = node_upper (held[1]);
      args.src_name = d->nn->name;
      args.attrs = &attrs;
      args.restore = &restore;
      if (!err)
	err = txn_run (m, &ovl_env, &plan, 0, plan.nsteps, &args,
		       &committed);
    }
  if (committed)
    {
      error_t serr = layer_stat (&args.tmp0.o, &ust);
      if (!serr)
	node_adopt_upper (m, d, &args.tmp0, &ust, true);
      else if (!err)
	err = serr;
    }
  if (args.tmp0.o.handle)
    layer_put (&args.tmp0.o);
  mut_unlock_nodes (m, held, 2);
  free (argz);
  return err;
}

error_t
copyup_ensure_dir (struct mut *m, struct node *dir)
{
  while (!node_upper (dir))
    {
      struct node *d = dir;
      error_t err;

      /* The topmost ancestor that is not in upper yet.  The root is.  */
      while (d->nn->parent && !node_upper (d->nn->parent))
	d = d->nn->parent;
      if (!d->nn->parent)
	return EIO;
      err = copyup_one_dir (m, d);
      if (err)
	return err;
    }
  return 0;
}

/* Phase 3 of a file's copy-up.  ARGS->tmp0 is the finished copy.  */
static error_t
publish (struct node *np, const struct plan *plan, struct txn_args *args,
	 bool keep_ino)
{
  struct mut *m = mut_enter (NULL);
  struct node *held[2] = { np, NULL };
  struct ovl_stat ust, restore;
  bool committed = false, detached;
  error_t err;

  /* `detached' changes only under mut_lock, so one look decides whether
     the parent chain is needed.  */
  mut_lock_nodes (m, held, 1);
  detached = np->nn->detached;
  mut_unlock_nodes (m, held, 1);

  err = copyup_writable ();
  /* Publishing a copied-up file allocates its blocks in upper:
     account the copy's size (the lower's allocated size) against
     the upper quota before it gets a name.  A detached copy gets
     no name and vanishes with its port; skip the charge.  The
     check runs under mut_lock (held here), so the walk it does
     cannot race a concurrent publish.  On refusal the caller
     (copyup_file) drops the staging copy, so nothing leaks. */
  if (!err && !detached)
    {
      struct ovl_stat cst;
      error_t qerr = layer_stat (&args->tmp0.o, &cst);
      if (!qerr)
	qerr = quota_grow_upper ((uint64_t) cst.blocks * 512u);
      if (qerr)
	err = qerr;
    }
  if (!err && !detached)
    err = copyup_ensure_dir (m, np->nn->parent);
  if (!err)
    {
      held[1] = detached ? NULL : np->nn->parent;
      mut_lock_nodes (m, held, 2);
      if (!detached)
	{
	  args->src_dir = node_upper (held[1]);
	  args->src_name = np->nn->name;
	  args->restore = &restore;
	  err = layer_stat (&args->src_dir->o, &restore);
	  if (!err)
	    err = txn_run (m, &ovl_env, plan, plan->commit, plan->nsteps,
			   args, &committed);
	}
      if (detached || committed)
	{
	  error_t serr = layer_stat (&args->tmp0.o, &ust);
	  if (!serr)
	    node_adopt_upper (m, np, &args->tmp0, &ust, keep_ino);
	  else if (!err)
	    err = serr;
	}
      mut_unlock_nodes (m, held, 2);
    }
  mut_exit (m, NULL);
  return err;
}

static error_t
copyup_file (struct node *np, enum copyup_data data)
{
  struct layer_obj lower = np->nn->lowers[0];
  struct txn_args args = { 0 };
  struct new_attrs attrs;
  struct ovl_stat lst;
  struct plan plan;
  bool committed = false;
  char *argz = NULL;
  size_t argz_len = 0;
  error_t err;

  /* NP is locked here and its lower port stays until the node goes.  */
  err = layer_stat (&lower, &lst);
  if (!err)
    err = type_record (&lower, &lst, &argz, &argz_len);
  node_unlock (np);

  if (!err)
    {
      attrs_of (&lst, argz, argz_len, &attrs);
      /* A file copied up to be truncated is a changed file from the
	 moment it has its name: it keeps the time of the copy, not the
	 lower file's.  The client's own time update may never come.  */
      if (data == COPYUP_NO_DATA && S_ISREG (lst.mode))
	attrs.set_times = false;
      err = plan_copyup (false, data == COPYUP_DATA && S_ISREG (lst.mode),
			 false, &plan);
      args.copy_from = &lower;
      args.copy_size = lst.size;
      args.attrs = &attrs;
      if (!err)
	err = txn_run (NULL, &ovl_env, &plan, 0, plan.commit, &args,
		       &committed);
    }
  if (!err)
    {
      /* Mutable-lower guard (subhurd plan §5): the lower port is the
	 same object throughout, but its contents may have been rewritten
	 in place mid-copy.  Re-stat and compare against the pre-copy
	 stat before publishing: gen catches replace/realloc where
	 coarse timestamps would not, mtime/ctime catch in-place
	 rewrites.  A change discards the staging copy with ESTALE —
	 no retry, matching txn_exec's slot_probe contract.  */
      struct ovl_stat now;
      error_t rerr = layer_stat (&lower, &now);
      if (rerr)
	err = rerr;
      else if (now.gen != lst.gen || now.size != lst.size
	       || now.mtime_s != lst.mtime_s || now.mtime_ns != lst.mtime_ns
	       || now.ctime_s != lst.ctime_s || now.ctime_ns != lst.ctime_ns
	       || (now.mode & S_IFMT) != (lst.mode & S_IFMT))
	err = ESTALE;
    }
  if (!err)
    err = publish (np, &plan, &args, lst.nlink <= 1);
  if (args.tmp0.o.handle)
    layer_put (&args.tmp0.o);
  free (argz);
  node_lock (np);
  return err;
}

error_t
copyup_ensure (struct node *np, enum copyup_data data)
{
  struct netnode *nn = np->nn;
  error_t err;

  for (;;)
    {
      if (node_upper (np))
	return 0;
#ifdef OVL_RED_NO_COPYUP
      /* A broken build for proving the guest test: nothing moves to
	 upper, so a write to a lower object fails.  */
      return EROFS;
#endif
      err = copyup_writable ();
      if (err)
	return err;
      pthread_mutex_lock (&cu_lock);
      if (!nn->cu_busy)
	break;
      /* The waiter holds nothing else.  */
      node_unlock (np);
      pthread_cond_wait (&cu_done, &cu_lock);
      pthread_mutex_unlock (&cu_lock);
      node_lock (np);
    }
  nn->cu_busy = true;
  pthread_mutex_unlock (&cu_lock);

  if (node_is_dir (np))
    {
      struct mut *m = mut_enter (np);
      err = copyup_ensure_dir (m, np);
      mut_exit (m, np);
    }
  else
    err = copyup_file (np, data);

  pthread_mutex_lock (&cu_lock);
  nn->cu_busy = false;
  pthread_cond_broadcast (&cu_done);
  pthread_mutex_unlock (&cu_lock);

  if (!err && !node_upper (np))
    err = EIO;
  return err;
}
