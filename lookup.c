/* lookup.c - One lookup step: netfs_attempt_lookup.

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

#include "merge.h"
#include "node.h"
#include "stats.h"

#include <hurd/fshelp.h>
#include <string.h>

/* The node whose nn_stat this thread filled from a probe a moment ago.
   libnetfs calls netfs_validate_stat right after netfs_attempt_lookup;
   answering that call from the probe saves one RPC per component.  */
static __thread struct node *stat_from_probe;

error_t
netfs_validate_stat (struct node *np, struct iouser *cred)
{
  (void) cred;
  bool fresh = stat_from_probe == np;
  stat_from_probe = NULL;
  return fresh ? 0 : node_refresh_stat (np);
}

/* Return OTHER, which the caller has referenced, locked in place of DIR.  */
static void
switch_lock (struct node *dir, struct node *other)
{
  if (other == dir)
    return;
  node_unlock (dir);
  node_lock (other);
}

error_t
netfs_attempt_lookup (struct iouser *user, struct node *dir,
		      const char *name, struct node **out)
{
  size_t len = strlen (name);
  struct node *np = NULL, *stale = NULL;
  struct ovl_stat st;
  struct merge m;
  error_t err;

  OVL_COUNT (lookup_components);
  *out = NULL;
  stat_from_probe = NULL;
  node_lock_adopt ();

  if (!node_is_dir (dir))
    err = ENOTDIR;
  else
    err = fshelp_access (&dir->nn_stat, S_IEXEC, user);
  if (err)
    goto fail;

  if (strcmp (name, ".") == 0 || strcmp (name, "..") == 0)
    {
      /* libnetfs answers ".." at the root itself.  The parent is read
	 under DIR's lock and locked only after DIR is released, so no
	 thread ever waits for one node lock while holding another.  */
      np = name[1] == '.' && dir->nn->parent ? dir->nn->parent : dir;
      netfs_nref (np);
      switch_lock (dir, np);
      node_lock_disown ();
      *out = np;
      return 0;
    }

  if (len > OVL_NAME_MAX)
    err = ENAMETOOLONG;
  else if (merge_name_reserved (name, len))
    err = ENOENT;
  if (err)
    goto fail;

  merge_init (&m);
  unsigned n = node_nlayers (dir);
  for (unsigned i = 0; i < n; i++)
    {
      struct probe p;
      layer_probe (node_layer_dir (dir, i), name, i + 1 < n, &p);
      if (!merge_feed (&m, &p))
	break;
    }

  if (m.kind == V_NEGATIVE)
    err = ENOENT;
  else if (m.kind == V_ERROR)
    err = m.err;
  else
    {
      st = m.top.st;
      err = node_get (dir, name, &m, &np, &stale);
    }
  if (err)
    goto fail;

  node_unlock (dir);
  if (stale)
    netfs_nrele_light (stale);
  node_retain (np);
  node_lock (np);
  node_set_stat (np, &st);
  stat_from_probe = np;
  node_lock_disown ();
  *out = np;
  return 0;

 fail:
  node_unlock (dir);
  if (stale)
    netfs_nrele_light (stale);
  return err;
}
