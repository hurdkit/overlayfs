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

/* The node whose nn_stat this thread filled from a probe a moment ago,
   and the node's stat_seq then.  libnetfs calls netfs_validate_stat
   right after netfs_attempt_lookup; answering that call from the probe
   saves one RPC per component.  libnetfs skips that call for
   O_CREAT|O_EXCL on an existing name, so the pair may be met by a later
   call on this thread: the sequence number refuses it if the node has
   changed in between.  */
static __thread struct node *stat_from_probe;
static __thread uint64_t stat_from_probe_seq;

/* This request's dir_lookup carried O_NOTRANS (raw intent: a layer
   client nested under us, whose upper/work ports terminate here).
   libnetfs publishes the serving request's flags in a thread-local
   (netfs_lookup_flags, set around netfs_attempt_lookup) because
   this hook's signature has no flags parameter.  Raw lookups must
   see whiteout entries themselves: merged semantics answer ENOENT
   for a whiteout, but a nested overlay's layer_probe classifies
   entries by their raw stat, and its txn machinery creates
   whiteouts by linking them -- answering ENOENT wedges it
   read-only at mount (selftest "stat as one") and breaks every
   runtime whiteout.  Non-raw requests are unaffected.  */
static int
ovl_lookup_raw (void)
{
  return (netfs_lookup_flags () & O_NOTRANS) != 0;
}

error_t
netfs_validate_stat (struct node *np, struct iouser *cred)
{
  (void) cred;
  bool fresh = stat_from_probe == np
    && stat_from_probe_seq == np->nn->stat_seq;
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
  uint64_t seq = node_change_seq ();
  struct ovl_stat st;
  struct merge m;
  /* Raw-mode retained whiteout (see ovl_lookup_raw above):
     function scope so synthesis after the scan can use it. */
  struct probe raw_wh;
  bool have_raw_wh = false;
  error_t err;

  memset (&raw_wh, 0, sizeof raw_wh);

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
  else if (merge_name_reserved (name, len) || dir->nn->detached)
    err = ENOENT;
  if (err)
    goto fail;

  /* Integrated top-down scan over NAME and its OCI marker
     ".wh.<name>": each layer answers for both names, and the first
     layer that answers for either decides.  A marker in layer k
     whiteouts the name in every layer below k, and only there: a
     marker in a lower layer must not hide a name that a higher
     layer holds (upper wins).  Within one layer the marker wins
     over a sibling target (as readdir hides it): a directory that
     holds both the marker and its target is ill-formed, but the
     two views must still agree.  A NAME that is itself a marker
     needs no second name: layer_probe already classifies it as a
     whiteout, and the merge below answers ENOENT. */
  merge_init (&m);
  {
    unsigned n = node_nlayers (dir);
    char whname[OVL_NAME_MAX + 1];
    bool want_wh = false;
    size_t tlen;
    /* Raw mode: first whiteout probe, retained for synthesis
       below when the merge answers negative.  layer_probe
       classifies the exact chrdev 0:0 record in any layer, so a
       lower that is itself an overlay (its upper whiteouts
       surfacing raw) synthesizes the same way; a lower chrdev
       0:0 with any other record is a real device and merges
       normally. */
    if (!merge_wh_target (name, len, &tlen) && len + 4 <= OVL_NAME_MAX)
      {
        memcpy (whname, ".wh.", 4);
        memcpy (whname + 4, name, len);
        whname[len + 4] = '\0';
        want_wh = true;
      }
    for (unsigned i = 0; i < n; i++)
      {
        struct probe p;
        layer_probe (node_layer_dir (dir, i), name, i + 1 < n, &p);
        /* Raw mode: remember the first whiteout at NAME
           (chrdev entry itself, not a sibling OCI marker) with its
           object retained, for synthesis below.  The ordinary
           probe drops whiteout objects; re-probe raw to keep one. */
        if (ovl_lookup_raw () && !have_raw_wh && p.kind == PR_WHITEOUT)
          {
            layer_probe_raw (node_layer_dir (dir, i), name, false, &raw_wh);
            if (raw_wh.kind == PR_WHITEOUT && raw_wh.obj.handle)
              have_raw_wh = true;
            else
              {
                if (raw_wh.kind == PR_NONDIR || raw_wh.kind == PR_DIR
                    || raw_wh.kind == PR_WHITEOUT)
                  layer_put (&raw_wh.obj);
                memset (&raw_wh, 0, sizeof raw_wh);
              }
          }
        if (want_wh && p.kind != PR_ERROR)
          {
            /* Probe the marker in this layer even when the name is
               present here: a sibling marker hides the same-layer
               target (see the scan comment above), and probing only
               on PR_ABSENT would resurrect it.  The cost is one
               extra lookup per layer per name; correctness of the
               merged view comes first. */
            struct probe wp;
            layer_probe (node_layer_dir (dir, i), whname, false, &wp);
            if (wp.kind == PR_WHITEOUT)
              {
                /* Feed the merge a whiteout for NAME and stop:
                   everything below is hidden.  Drop any object the
                   name probe kept in this layer. */
                if (p.kind == PR_NONDIR || p.kind == PR_DIR
                    || p.kind == PR_DIR_OPAQUE)
                  layer_put (&p.obj);
                p.kind = PR_WHITEOUT;
                p.err = 0;
                p.obj = (struct layer_obj) { 0 };
                memset (&p.st, 0, sizeof p.st);
              }
            else if (wp.kind == PR_ERROR)
              {
                /* Never show a partial merge past a layer that
                   failed to answer for the marker.  Drop the name
                   probe's object (if any) before feeding the error:
                   merge_feed of the error releases the merge, not p. */
                if (p.kind == PR_NONDIR || p.kind == PR_DIR
                    || p.kind == PR_DIR_OPAQUE)
                  layer_put (&p.obj);
                merge_feed (&m, &wp);
                break;
              }
            else if (wp.kind != PR_ABSENT)
              layer_put (&wp.obj);   /* a non-marker entry: ignore */
          }
        if (!merge_feed (&m, &p))
          break;
      }
  }

  if (m.kind == V_NEGATIVE && have_raw_wh)
    {
      /* Raw lookup over a whiteout: hand back a node for
         the whiteout object itself (stat chrdev 0:0) instead of
         ENOENT.  The merge answered negative, which is correct
         for merged clients; the raw client (a nested overlay's
         layer machinery) classifies by stat and must see the
         entry.  node_get consumes m.top on success and
         merge_release puts it on failure, so ownership moves. */
      m.kind = V_NONDIR;
      m.top = raw_wh;
      m.top.kind = PR_NONDIR;
      raw_wh.obj.handle = 0;
      have_raw_wh = false;
    }
  if (have_raw_wh)
    {
      /* The merge found a real object at this name; the retained
         whiteout is not what gets returned.  Drop it. */
      layer_put (&raw_wh.obj);
      have_raw_wh = false;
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
  node_drop_stale (stale);
  node_retain (np);
  node_lock (np);
  err = node_apply_probe_stat (np, &st, seq);
  if (err)
    {
      node_unlock (np);
      node_rele (np);
      return err;
    }
  stat_from_probe = np;
  stat_from_probe_seq = np->nn->stat_seq;
  node_lock_disown ();
  *out = np;
  return 0;

 fail:
  node_unlock (dir);
  node_drop_stale (stale);
  return err;
}
