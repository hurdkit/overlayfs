/* txn_exec.c - Slots, the plan executor, recovery, the mount self-test.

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

/* Everything here reaches a layer only through layer.h, and nothing
   here knows about nodes, so tests/crash.c links this file against the
   in-memory layer.  */

#include "txn.h"
#include "quota.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifndef O_READ
# define O_READ O_RDONLY
# define O_WRITE O_WRONLY
#endif

#define GUARD_FILE_MAX (2 * (TXN_PATH_MAX + OVL_NAME_MAX + 4) + 16)

/* ---- slots ---- */

static enum upper_slot
upper_slot_of (enum probe_kind kind)
{
  switch (kind)
    {
    case PR_WHITEOUT: return US_WHITEOUT;
    case PR_NONDIR: return US_NONDIR;
    case PR_DIR: return US_DIR;
    case PR_DIR_OPAQUE: return US_DIR_OPAQUE;
    default: return US_ABSENT;
    }
}

void
slot_release (struct slot *s)
{
  for (unsigned i = 0; i < s->nobjs; i++)
    layer_put (&s->objs[i]);
  free (s->objs);
  s->objs = NULL;
  s->nobjs = 0;
}

/* The verdict of the layers below upper decides lower_positive.  The
   upper layer's own answer is then combined with it by the first-layer
   rules of merge.h; tests/crash.c checks the result against merge_feed
   over all layers for every combination.  */
error_t
slot_probe (const struct layer_obj *layers, unsigned n, bool have_upper,
	    const char *name, struct slot *s)
{
  struct probe up = { .kind = PR_ABSENT };
  struct merge *low = malloc (sizeof *low);
  unsigned keep = 0, nlow;
  error_t err = 0;

  memset (s, 0, sizeof *s);
  if (!low)
    return ENOMEM;

  /* Integrated top-down scan over NAME and its OCI marker
     ".wh.<name>", as in lookup.c: each layer answers for both
     names, and the first layer that answers for either decides.
     A marker in layer k whiteouts NAME only below k, so a marker
     in a lower layer never hides a name a higher layer holds.
     A NAME that is itself a marker needs no second name:
     layer_probe already classifies it as a whiteout.
     Upper is handled by the same scan (layer 0 when HAVE_UPPER),
     so UP below is just the layer-0 probe of the scan. */
  {
    char whname[OVL_NAME_MAX + 1];
    bool want_wh = false;
    size_t len = strlen (name), tlen;
    if (!merge_wh_target (name, len, &tlen) && len + 4 <= OVL_NAME_MAX)
      {
        memcpy (whname, ".wh.", 4);
        memcpy (whname + 4, name, len);
        whname[len + 4] = '\0';
        want_wh = true;
      }
    merge_init (low);
    /* When there is no upper, layers[0] is the top lower and the
       scan over lowers is the merge itself.  When there is an
       upper, probe it separately into UP (as before) and scan the
       lowers into LOW.  Within one layer a sibling marker wins
       over the name (as readdir hides it, and as lookup.c now
       does): probe the marker in every layer regardless of the
       name's presence there.  Across layers the first layer that
       answers for either name decides, so a name in upper still
       wins over a marker in a lower, and a name in a higher lower
       still merges past a marker in a still lower one. */
    if (have_upper)
      {
        layer_probe (&layers[0], name, n > 1, &up);
        if (want_wh && up.kind != PR_ERROR)
          {
            struct probe wp;
            layer_probe (&layers[0], whname, false, &wp);
            if (wp.kind == PR_ERROR)
              {
                if (up.kind == PR_NONDIR || up.kind == PR_DIR
                    || up.kind == PR_DIR_OPAQUE)
                  layer_put (&up.obj);
                free (low);
                return wp.err;
              }
            if (wp.kind == PR_WHITEOUT)
              {
                s->marker_hidden_file = up.kind == PR_NONDIR
                  || up.kind == PR_DIR || up.kind == PR_DIR_OPAQUE
                  || up.kind == PR_WHITEOUT;
                if (up.kind == PR_NONDIR || up.kind == PR_DIR
                    || up.kind == PR_DIR_OPAQUE)
                  layer_put (&up.obj);
                s->visible = V_NEGATIVE;
                s->upper = US_WHITEOUT;
                s->lower_positive = true;
                s->parent_merged = n > 1;
                s->st = up.st;
                s->marker_whiteout = true;
                /* No objects are kept: the slot is a whiteout. */
                free (low);
                return 0;
              }
            if (wp.kind != PR_ABSENT)
              layer_put (&wp.obj);
          }
      }
    for (unsigned i = have_upper ? 1 : 0; i < n; i++)
      {
        struct probe p;
        layer_probe (&layers[i], name, i + 1 < n, &p);
        if (want_wh && p.kind != PR_ERROR)
          {
            struct probe wp;
            layer_probe (&layers[i], whname, false, &wp);
            if (wp.kind == PR_WHITEOUT)
              {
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
                if (p.kind == PR_NONDIR || p.kind == PR_DIR
                    || p.kind == PR_DIR_OPAQUE)
                  layer_put (&p.obj);
                if (up.kind == PR_NONDIR || up.kind == PR_DIR
                    || up.kind == PR_DIR_OPAQUE)
                  layer_put (&up.obj);
                merge_release (low);
                free (low);
                return wp.err;
              }
            else if (wp.kind != PR_ABSENT)
              layer_put (&wp.obj);
          }
        if (p.kind == PR_WHITEOUT)
          s->lower_hidden = true;
        if (!merge_feed (low, &p))
          break;
      }
  }
  s->parent_merged = n > (have_upper ? 1u : 0u);
  s->upper = upper_slot_of (up.kind);
  s->lower_positive = low->kind != V_NEGATIVE;

  switch (up.kind)
    {
    case PR_ERROR:
      err = up.err;
      break;
    case PR_WHITEOUT:
      s->visible = V_NEGATIVE;
      break;
    case PR_NONDIR:
      s->visible = V_NONDIR;
      break;
    case PR_DIR_OPAQUE:
      s->visible = V_DIR;
      break;
    case PR_DIR:
      /* An upper directory merges with lower directories only; a lower
	 file under it is hidden, and a failed lower must not be shown
	 as a partial merge.  */
      s->visible = V_DIR;
      if (low->kind == V_ERROR)
	err = low->err;
      else if (low->kind == V_DIR)
	keep = low->ndirs;
      break;
    case PR_ABSENT:
      if (low->kind == V_ERROR)
	err = low->err;
      s->visible = low->kind;
      keep = low->kind == V_DIR ? low->ndirs : low->kind == V_NONDIR ? 1 : 0;
      break;
    }

  bool up_obj = up.kind == PR_NONDIR || up.kind == PR_DIR
    || up.kind == PR_DIR_OPAQUE;
  nlow = keep;
  if (!err && (s->objs = calloc (nlow + 1, sizeof *s->objs)) == NULL)
    err = ENOMEM;
  if (err)
    {
      if (up_obj)
	layer_put (&up.obj);
      merge_release (low);
      free (low);
      return err;
    }

  if (up_obj)
    {
      s->objs[s->nobjs++] = up.obj;
      s->top_is_upper = true;
      s->st = up.st;
    }
  else if (s->visible != V_NEGATIVE)
    s->st = low->top.st;
  if (low->kind == V_NONDIR && keep)
    {
      s->objs[s->nobjs++] = low->top.obj;
      low->kind = V_NEGATIVE;
    }
  else if (low->kind == V_DIR && keep)
    {
      memcpy (s->objs + s->nobjs, low->dirs, keep * sizeof *s->objs);
      s->nobjs += keep;
      low->ndirs = 0;
      low->kind = V_NEGATIVE;
    }
  merge_release (low);
  free (low);
  return 0;
}

/* ---- the shared whiteout and marker inodes ---- */

static const char whiteout_record[] = OVL_REC_CHRDEV "\0" "0\0" "0";

static error_t
make_whiteout (struct txn_env *env, struct upper_obj *out)
{
  error_t err = layer_mkfile (&env->staging, 0, out);
  if (!err)
    {
      err = layer_set_translator (out, whiteout_record,
				  sizeof whiteout_record);
      if (err)
	layer_put (&out->o);
    }
  return err;
}

/* Link the shared inode *SHARED at DIR/NAME.  A filesystem limits the
   links to one inode; past the limit a fresh inode takes over.  */
static error_t
link_shared (struct mut *m, struct txn_env *env, struct upper_obj *shared,
	     bool is_whiteout, struct upper_obj *dir, const char *name,
	     enum link_mode mode)
{
  error_t err = layer_link (m, dir, name, shared, mode);
  if (err == EMLINK)
    {
      struct upper_obj fresh;
      err = is_whiteout ? make_whiteout (env, &fresh)
	: layer_mkfile (&env->staging, 0, &fresh);
      if (!err && (err = layer_sync (&fresh.o, true)))
	layer_put (&fresh.o);
      if (err)
	return err;
      layer_put (&shared->o);
      *shared = fresh;
      err = layer_link (m, dir, name, shared, mode);
    }
  return err;
}

static error_t
link_whiteout (struct mut *m, struct txn_env *env, struct upper_obj *dir,
	       const char *name, enum link_mode mode)
{
#ifdef OVL_RED_NO_WHITEOUT
  /* A broken build for proving the guest test: no whiteout is ever
     made, so a removed lower name comes back.  */
  return mode == LINK_REPLACE ? layer_unlink (m, dir, name) : 0;
#endif
  return link_shared (m, env, &env->whiteout, true, dir, name, mode);
}

error_t
txn_link_whiteout (struct mut *m, struct txn_env *env,
		   struct upper_obj *dir, const char *name,
		   enum link_mode mode)
{
  return link_whiteout (m, env, dir, name, mode);
}

/* ---- the staging directory ---- */

struct names
{
  char *buf;
  size_t len, cap;
};

static error_t
names_add (void *ctx, const struct layer_dirent *ent)
{
  struct names *n = ctx;
  size_t need = (size_t) ent->namlen + 1;
  if (n->cap - n->len < need)
    {
      size_t cap = n->cap ? n->cap * 2 : 1024;
      while (cap - n->len < need)
	cap *= 2;
      char *buf = realloc (n->buf, cap);
      if (!buf)
	return ENOMEM;
      n->buf = buf;
      n->cap = cap;
    }
  memcpy (n->buf + n->len, ent->name, ent->namlen);
  n->buf[n->len + ent->namlen] = '\0';
  n->len += need;
  return 0;
}

static error_t
list_names (const struct layer_obj *dir, struct names *n)
{
  struct layer_io io;
  error_t err = layer_io_open (dir, O_READ, &io);
  memset (n, 0, sizeof *n);
  if (err)
    return err;
  err = layer_readdir (&io, names_add, n);
  layer_io_close (&io);
  if (err)
    {
      free (n->buf);
      memset (n, 0, sizeof *n);
    }
  return err;
}

/* Remove NAME from the staging directory if it is ours: a whiteout, or
   a directory that holds only whiteouts and markers.  Anything else was
   not put there by a plan and may be someone's data, so it stays.  */
static error_t
purge_staged (struct mut *m, struct txn_env *env, const char *name,
	      void (*log) (const char *msg, const char *name))
{
  struct probe p, inner;
  struct names names;
  bool left = false;
  error_t err = 0;

  layer_probe (&env->staging.o, name, false, &p);
  switch (p.kind)
    {
    case PR_ABSENT:
      return 0;
    case PR_ERROR:
      return p.err;
    case PR_WHITEOUT:
      return layer_unlink (m, &env->staging, name);
    case PR_NONDIR:
      layer_put (&p.obj);
      if (log)
	log ("left in the work directory, not made by the overlay", name);
      return 0;
    default:
      break;
    }

  struct upper_obj dir = { p.obj };
  err = list_names (&dir.o, &names);
  for (size_t at = 0; !err && at < names.len; at += strlen (names.buf + at) + 1)
    {
      const char *ent = names.buf + at;
      layer_probe (&dir.o, ent, false, &inner);
      if (inner.kind == PR_WHITEOUT)
	err = layer_unlink (m, &dir, ent);
      else if (inner.kind == PR_NONDIR
	       && merge_name_reserved (ent, strlen (ent)))
	{
	  layer_put (&inner.obj);
	  err = layer_unlink (m, &dir, ent);
	}
      else if (inner.kind == PR_ERROR)
	err = inner.err;
      else if (inner.kind != PR_ABSENT)
	{
	  layer_put (&inner.obj);
	  left = true;
	}
    }
  free (names.buf);
  layer_put (&dir.o);
  if (!err && left)
    {
      if (log)
	log ("left in the work directory, it is not empty", name);
      return 0;
    }
  if (!err)
    err = layer_rmdir (m, &env->staging, name);
  return err;
}

/* ---- the guard ---- */

static error_t
guard_publish (struct mut *m, struct txn_env *env, const struct txn_args *a,
	       unsigned flags)
{
  struct guard_slot *slots = calloc (2, sizeof *slots);
  char *buf = malloc (GUARD_FILE_MAX);
  struct upper_obj file = { { 0, 0 } };
  struct layer_io io = { 0, 0 };
  size_t len = 0, done;
  error_t err = slots && buf ? 0 : ENOMEM;

  if (!err)
    {
      snprintf (slots[0].path, sizeof slots[0].path, "%s", a->src_path);
      snprintf (slots[0].name, sizeof slots[0].name, "%s", a->src_name);
      if (flags & GUARD_RENAME)
	{
	  snprintf (slots[1].path, sizeof slots[1].path, "%s", a->dst_path);
	  snprintf (slots[1].name, sizeof slots[1].name, "%s", a->dst_name);
	}
      len = guard_encode (flags, slots, buf, GUARD_FILE_MAX);
      if (len == 0)
	err = ENAMETOOLONG;
    }

  /* The guard record lands in work: charge its size against the
     work quota before it is written.  Replacing an existing record
     charges the new size on top (the old goes away in the same
     plan, and the next walk sees the true total). */
  if (!err)
    err = quota_check_growth (&env->work.o, len,
			      ovl_config.work_quota_kib);
  if (!err)
    err = layer_mkfile (&env->work, 0600, &file);
  if (!err)
    err = layer_io_open (&file.o, O_WRITE, &io);
  for (size_t at = 0; !err && at < len; at += done)
    {
      done = len - at;
      err = layer_write (&io, at, &done, buf + at);
      if (!err && done == 0)
	err = EIO;
    }
  layer_io_close (&io);
  if (!err)
    err = layer_sync (&file.o, true);
  /* A record left by a plan that could not remove it describes a state
     that plan has left behind, so replacing it loses nothing.  */
  if (!err)
    err = layer_link (m, &env->work, OVL_GUARD_NAME, &file, LINK_REPLACE);
  if (!err)
    err = layer_sync (&env->work.o, true);
  if (file.o.handle)
    layer_put (&file.o);
  free (slots);
  free (buf);
  return err;
}

/* The unlink is synced: a record that a machine crash brings back
   would be applied, at the next mount, to slots that later operations
   have changed.  */
static error_t
guard_remove (struct mut *m, struct txn_env *env)
{
  error_t err = layer_unlink (m, &env->work, OVL_GUARD_NAME);
  if (err == ENOENT)
    return 0;
  if (!err)
    err = layer_sync (&env->work.o, true);
  return err;
}

/* Open the directory PATH below the upper root.  *EXISTS is false if a
   component is missing or is not a directory.  */
static error_t
walk_upper (struct txn_env *env, const char *path, struct upper_obj *out,
	    bool *exists)
{
  struct layer_obj cur = env->upper_root.o;
  char comp[OVL_NAME_MAX + 1];

  layer_ref (&cur);
  *exists = true;
  while (*path)
    {
      size_t len = strcspn (path, "/");
      struct probe p;

      if (len == 0 || len > OVL_NAME_MAX)
	{
	  layer_put (&cur);
	  return EIO;
	}
      memcpy (comp, path, len);
      comp[len] = '\0';
      path += len + (path[len] == '/');

      layer_probe (&cur, comp, false, &p);
      layer_put (&cur);
      if (p.kind == PR_ERROR)
	return p.err;
      if (p.kind != PR_DIR)
	{
	  if (p.kind == PR_NONDIR)
	    layer_put (&p.obj);
	  *exists = false;
	  return 0;
	}
      cur = p.obj;
    }
  out->o = cur;
  return 0;
}

/* One slot of the record as it is on disk now.  */
struct guarded
{
  struct upper_obj dir;
  bool exists;                /* the directory is there */
  enum probe_kind kind;
  struct ovl_stat st;
  bool marker_hidden;         /* a ".wh.<name>" marker also stands here */
  bool marker_whiteout;       /* the marker itself is a whiteout form */
};

/* Is a ".wh.<name>" entry present in DIR?  The marker-aware probe
   classifies a non-directory marker file as PR_WHITEOUT, which is
   exactly the signal wanted; a directory marker counts as present
   but is not a marker whiteout.  *IS_WHITEOUT says the entry is the
   marker form (vs a directory marker). */
static error_t
marker_present (struct upper_obj *dir, const char *name, bool *present,
		bool *is_whiteout)
{
  struct probe mp;
  char whname[OVL_NAME_MAX + 1];
  size_t len = strlen (name);

  *present = false;
  *is_whiteout = false;
  if (len + 4 > OVL_NAME_MAX)
    return 0;
  memcpy (whname, ".wh.", 4);
  memcpy (whname + 4, name, len);
  whname[len + 4] = '\0';
  layer_probe (&dir->o, whname, false, &mp);
  if (mp.kind == PR_ERROR)
    return mp.err;
  *present = mp.kind == PR_WHITEOUT || mp.kind == PR_NONDIR
    || mp.kind == PR_DIR || mp.kind == PR_DIR_OPAQUE;
  *is_whiteout = mp.kind == PR_WHITEOUT;
  if (mp.kind == PR_NONDIR || mp.kind == PR_DIR
      || mp.kind == PR_DIR_OPAQUE)
    layer_put (&mp.obj);
  return 0;
}

static error_t
guarded_look (struct txn_env *env, const struct guard_slot *slot,
	      struct guarded *g)
{
  struct probe p;
  error_t err = walk_upper (env, slot->path, &g->dir, &g->exists);

  g->kind = PR_ABSENT;
  g->marker_hidden = false;
  g->marker_whiteout = false;
  if (err || !g->exists)
    return err;
  /* Raw probe: recovery must see the slot itself, not the merged
     view.  A same-layer file hidden by its marker probes
     PR_WHITEOUT through layer_probe and would look absent. */
  layer_probe_raw (&g->dir.o, slot->name, false, &p);
  if (p.kind == PR_ERROR)
    return p.err;
  if (p.kind == PR_NONDIR || p.kind == PR_DIR || p.kind == PR_WHITEOUT)
    layer_put (&p.obj);
  g->kind = p.kind;
  g->st = p.st;
  /* A sibling marker means a visible file here is the hidden
     same-layer file (see recover_decide): probe for it so recovery
     can tell the two apart. */
  {
    bool present = false, is_wh = false;
    error_t merr = marker_present (&g->dir, slot->name, &present, &is_wh);
    if (merr)
      return merr;
    /* Hidden occupant beside a marker: a non-directory at the
       name (its raw kind), or a chrdev whiteout at the name with
       any marker entry still beside it.  A marker alone at an
       absent name slot is the ordinary marker-whiteout form and
       needs no unlink. */
    g->marker_whiteout = is_wh;
    g->marker_hidden = p.kind == PR_NONDIR
      ? present
      : p.kind == PR_WHITEOUT && present;
  }
  return 0;
}

#define STAGED_TWICE_MSG \
  "is also a directory of --upperdir, which a crash left under two " \
  "names: mounting read-only; check the filesystem of --upperdir " \
  "(fsck) and mount again"

/* A machine crash can keep half of a rename between upper and the
   staging directory, and then one directory has a name in each.  No
   RPC takes one name off such a directory without emptying it, so the
   record and the directory stay as they are, for a filesystem check to
   settle, and nothing is written until the next mount.  The rules for
   the record still run: they fill a slot that is absent and move a
   directory into one, and such a directory fills its slot.  The name
   of the one found goes to LOG.  */
static error_t
staged_twice (struct txn_env *env, const struct guarded *g,
	      const struct names *staged, bool *twice,
	      void (*log) (const char *msg, const char *name))
{
  *twice = false;
  if (!g->exists || g->kind != PR_DIR)
    return 0;
  for (size_t at = 0; at < staged->len; at += strlen (staged->buf + at) + 1)
    {
      struct probe p;

      layer_probe (&env->staging.o, staged->buf + at, false, &p);
      if (p.kind == PR_ERROR)
	return p.err;
      if (p.kind != PR_DIR && p.kind != PR_NONDIR)
	continue;
      layer_put (&p.obj);
      if (p.kind == PR_DIR && p.st.real_ino == g->st.real_ino
	  && p.st.gen == g->st.gen)
	{
	  *twice = true;
	  if (log)
	    log (STAGED_TWICE_MSG, staged->buf + at);
	  return 0;
	}
    }
  return 0;
}

/* The same without a guard: a directory copy-up, a plain mkdir and the
   rmdir of a directory that is only in upper rename a directory out of
   the staging directory or into it with no record.  A directory found
   there whose ".." is another directory has a name in that one too.
   Emptying it would empty a directory of upper, and a dir_rmdir by
   this name is not a call to make on a filesystem in that state.  */
static error_t
staged_astray (struct txn_env *env, const char *name, bool *astray,
	       void (*log) (const char *msg, const char *name))
{
  struct ovl_stat staging, parent;
  struct probe p;
  error_t err;

  layer_probe (&env->staging.o, name, false, &p);
  if (p.kind == PR_ERROR)
    return p.err;
  if (p.kind != PR_DIR && p.kind != PR_NONDIR)
    return 0;
  err = p.kind == PR_DIR ? layer_parent_stat (&p.obj, &parent) : 0;
  layer_put (&p.obj);
  if (p.kind != PR_DIR)
    return 0;
  if (!err)
    err = layer_stat (&env->staging.o, &staging);
  if (err)
    return err;
  if (parent.real_ino != staging.real_ino || parent.gen != staging.gen)
    {
      *astray = true;
      if (log)
	log (STAGED_TWICE_MSG, name);
    }
  return 0;
}

/* The record is not one this code wrote.  Recovery does not guess what
   it meant, and a mount without recovery could show deleted names, so
   the mount is refused.  */
static void
guard_refused (void (*log) (const char *msg, const char *name))
{
  if (log)
    log ("is not a record this overlay wrote: not mounting.  If no "
	 "operation was interrupted, remove it", "../" OVL_GUARD_NAME);
}

/* *STUCK: the record stays and the staging directory must not be
   wiped.  */
/* Unlink ".wh.<name>" beside SLOT's directory in DIR, synced.
   Idempotent (ENOENT is success): every caller is a recovery rule
   that may run again after its own interruption. */
static error_t
clear_marker (struct mut *m, struct upper_obj *dir, const char *name)
{
  char whname[OVL_NAME_MAX + 1];
  size_t len = strlen (name);
  error_t err;

  if (len + 4 > OVL_NAME_MAX)
    return 0;
  memcpy (whname, ".wh.", 4);
  memcpy (whname + 4, name, len);
  whname[len + 4] = '\0';
  err = layer_unlink (m, dir, whname);
  if (err == ENOENT)
    return 0;
  if (err)
    return err;
  return layer_sync (&dir->o, true);
}

static error_t
guard_resolve (struct mut *m, struct txn_env *env, const struct names *staged,
	       bool *stuck, void (*log) (const char *msg, const char *name))
{
  struct guard_slot *slots = NULL;
  struct guarded g[2] = { { .exists = false }, { .exists = false } };
  struct layer_io io = { 0, 0 };
  unsigned flags = 0, n = 0;
  char *buf = NULL;
  struct probe p;
  size_t len;
  error_t err;

  layer_probe (&env->work.o, OVL_GUARD_NAME, false, &p);
  if (p.kind == PR_ABSENT)
    return 0;
  if (p.kind == PR_ERROR)
    return p.err;
  if (p.kind != PR_NONDIR)
    {
      if (p.kind != PR_WHITEOUT)
	layer_put (&p.obj);
      guard_refused (log);
      return EIO;
    }

  len = p.st.size;
  slots = calloc (2, sizeof *slots);
  buf = malloc (GUARD_FILE_MAX);
  err = !slots || !buf ? ENOMEM : 0;
  if (!err && len > GUARD_FILE_MAX)
    {
      guard_refused (log);
      err = EIO;
    }
  if (!err)
    err = layer_io_open (&p.obj, O_READ, &io);
  for (size_t at = 0, got; !err && at < len; at += got)
    {
      got = len - at;
      err = layer_read (&io, at, &got, buf + at);
      if (!err && got == 0)
	err = EIO;
    }
  layer_io_close (&io);
  layer_put (&p.obj);
  if (!err && guard_decode (buf, len, &flags, slots, &n))
    {
      guard_refused (log);
      err = EIO;
    }
  for (unsigned i = 0; !err && i < n; i++)
    err = guarded_look (env, &slots[i], &g[i]);
  for (unsigned i = 0; !err && i < n && !*stuck; i++)
    err = staged_twice (env, &g[i], staged, stuck, log);

  /* Each change is synced before the record that asked for it goes.  */
  if (!err && (flags & GUARD_RENAME) && g[0].exists && g[1].exists)
    {
      if ((g[0].kind == PR_NONDIR && g[1].kind == PR_NONDIR
	   && g[0].st.real_ino == g[1].st.real_ino
	   && g[0].st.gen == g[1].st.gen)
	  || (g[0].kind == PR_WHITEOUT && g[1].kind == PR_NONDIR))
	{
	  /* A file under both names: the whiteout was the step left.
	     A whiteout already at the source with the file at the
	     target: a recovery interrupted after linking it (or the
	     plan crashed after its commit) left only the target
	     marker to clear.  Either way the rename is finished. */
	  if (g[0].kind == PR_NONDIR)
	    {
	      err = link_whiteout (m, env, &g[0].dir, slots[0].name,
				   LINK_REPLACE);
	      if (!err)
		err = layer_sync (&g[0].dir.o, true);
	      g[0].kind = PR_WHITEOUT;
	    }
	  /* A marker at the target would go on hiding the name the
	     rename just gave the file: clear it in the same recovery,
	     or the finished rename shows the lower file, not the data.
	     Runs after the source whiteout above, synced before the
	     record goes, and only while the marker is still a marker
	     whiteout. */
	  if (!err && g[1].marker_whiteout)
	    err = clear_marker (m, &g[1].dir, slots[1].name);
	  /* The marker is gone: refresh the flags captured before it,
	     or the recover_decide loop below would unlink the live
	     target file as the "hidden" occupant. */
	  g[1].marker_whiteout = false;
	  g[1].marker_hidden = false;
	}
      else if (g[0].kind == PR_DIR && g[1].kind == PR_ABSENT
	       && (g[1].marker_hidden
		   ? (layer_unlink (m, &g[1].dir, slots[1].name) == 0
		      && layer_rename (m, &g[0].dir, slots[0].name, &g[1].dir,
				       slots[1].name, true) == 0)
		   : (layer_rename (m, &g[0].dir, slots[0].name, &g[1].dir,
				    slots[1].name, true) == 0)))
	{
	  /* The directory had not moved yet.  If the filesystem refuses
	     the move now, the rules below still leave no slot bare.  */
	  err = layer_sync (&g[0].dir.o, true);
	  if (!err)
	    err = layer_sync (&g[1].dir.o, true);
	  g[0].kind = PR_ABSENT;
	  g[1].kind = PR_DIR;
	  /* A marker cleared by the plan before the rename would go
	     on hiding the moved directory: clear it here as well. */
	  if (!err && g[1].marker_whiteout)
	    err = clear_marker (m, &g[1].dir, slots[1].name);
	  g[1].marker_whiteout = false;
	  g[1].marker_hidden = false;
	}
    }

  /* A marker still standing at a guarded rename target whose
     source file already moved (or never needed a whiteout) hides
     the finished name: clear it here too, not only in the
     both-names rule above.  Only a target still holding its
     marker qualifies; the unlink itself is idempotent.  The
     both-names FILE case is deliberately excluded: there the
     file is still reachable under the source name as well, and
     clearing the marker before the source whiteout below would
     leave recovery interrupted between the two links with either
     name showing the file.  Link the source whiteout first (the
     both-names rule), then clear. */
  if (!err && (flags & GUARD_RENAME) && n == 2 && g[1].exists
      && g[1].marker_whiteout
      && ((g[1].kind == PR_DIR && g[0].kind == PR_ABSENT)
	  || (g[0].kind == PR_WHITEOUT && g[1].kind != PR_NONDIR)))
    err = clear_marker (m, &g[1].dir, slots[1].name);
  g[1].marker_whiteout = false;
  g[1].marker_hidden = false;
  for (unsigned i = 0; !err && i < n; i++)
    {
      enum guard_action act = GA_NOTHING;
      if ((flags & (i == 0 ? GUARD_SRC : GUARD_DST)))
	act = recover_decide (g[i].exists, upper_slot_of (g[i].kind),
			      g[i].marker_hidden);
      if (act == GA_LINK_WHITEOUT || act == GA_UNLINK_HIDDEN)
	{
	  /* GA_UNLINK_HIDDEN: a marker-clearing plan left the
	     same-layer file it hid still at the name.  Remove it
	     before the exclusive whiteout link, then fall through
	     to that link. */
	  if (act == GA_UNLINK_HIDDEN)
	    err = layer_unlink (m, &g[i].dir, slots[i].name);
	  if (!err)
	    err = link_whiteout (m, env, &g[i].dir, slots[i].name, LINK_EXCL);
	  if (!err)
	    err = layer_sync (&g[i].dir.o, true);
	}
    }

  for (unsigned i = 0; i < 2; i++)
    if (g[i].exists && g[i].dir.o.handle)
      layer_put (&g[i].dir.o);
  free (slots);
  free (buf);
  if (!err && !*stuck)
    err = guard_remove (m, env);
  return err;
}

error_t
txn_recover (struct mut *m, struct txn_env *env,
	     void (*log) (const char *msg, const char *name))
{
  struct names names;
  bool stuck = false;
  error_t err = list_names (&env->staging.o, &names);

  if (err)
    return err;
  err = guard_resolve (m, env, &names, &stuck, log);
  for (size_t at = 0; !err && !stuck && at < names.len;
       at += strlen (names.buf + at) + 1)
    err = staged_astray (env, names.buf + at, &stuck, log);
  if (stuck)
    env->failed = true;
  for (size_t at = 0; !err && !stuck && at < names.len;
       at += strlen (names.buf + at) + 1)
    err = purge_staged (m, env, names.buf + at, log);
  free (names.buf);
  return err;
}

/* ---- running a plan ---- */

static struct upper_obj *
ref_obj (struct txn_env *env, struct txn_args *a, enum step_ref ref)
{
  switch (ref)
    {
    case R_SRC_DIR: return a->src_dir;
    case R_DST_DIR: return a->dst_dir;
    case R_STAGING: return &env->staging;
    case R_TMP0: return &a->tmp0;
    case R_WHITEOUT: return &env->whiteout;
    case R_SRC_OBJ: return a->src_obj;
    default: return NULL;
    }
}

static const char *
ref_name (struct txn_args *a, enum step_name name)
{
  switch (name)
    {
    case N_SRC: return a->src_name;
    case N_DST: return a->dst_name;
    case N_TMP0: return a->tmp_name[0];
    case N_TMP1: return a->tmp_name[1];
    default: return NULL;
    }
}

static error_t
set_attrs (struct upper_obj *obj, const struct new_attrs *at)
{
  error_t err = 0;

  if (at->type_argz)
    err = layer_set_translator (obj, at->type_argz, at->type_argz_len);
  if (!err)
    err = layer_chown (obj, at->uid, at->gid);
  /* After the owner: a filesystem may clear the setuid and setgid bits
     when the owner changes.  */
  if (!err)
    err = layer_chmod (obj, at->mode);
  if (!err)
    err = layer_chauthor (obj, at->author);
  if (!err && at->set_times)
    {
      struct timespec atime = { at->atime_s, at->atime_ns };
      struct timespec mtime = { at->mtime_s, at->mtime_ns };
      err = layer_utimens (obj, &atime, &mtime);
    }
  return err;
}

static error_t
run_step (struct mut *m, struct txn_env *env, const struct step *s,
	  struct txn_args *a)
{
  struct upper_obj *dir = ref_obj (env, a, s->dir);
  struct upper_obj *obj = ref_obj (env, a, s->obj);
  const char *name = ref_name (a, s->name);

  switch (s->op)
    {
    case ST_MKFILE:
      return layer_mkfile (&env->staging, 0, &a->tmp0);
    case ST_MKDIR_WORK:
      return layer_mkdir (m, &env->staging, a->tmp_name[0], 0, &a->tmp0);
    case ST_COPY_DATA:
      return layer_copy_data (a->copy_from, obj, a->copy_size);
    case ST_SET_ATTRS:
      return set_attrs (obj, a->attrs);
    case ST_SET_OPAQUE:
      {
	error_t err = link_shared (m, env, &env->marker, false, obj,
				   OVL_OPAQUE_NAME, LINK_EXCL);
	return err == EEXIST ? 0 : err;
      }
    case ST_SYNC:
      return layer_sync (&(obj ? obj : dir)->o, true);
    case ST_LINK:
      if (s->obj == R_WHITEOUT)
	return link_whiteout (m, env, dir, name, s->link_mode);
      return layer_link (m, dir, name, obj, s->link_mode);
    case ST_RENAME:
      return layer_rename (m, dir, name, ref_obj (env, a, s->dir2),
			   ref_name (a, s->name2), s->excl);
    case ST_UNLINK:
      return layer_unlink (m, dir, name);
    case ST_UNLINK_MARKER:
      {
	char whname[OVL_NAME_MAX + 1];
	size_t len = strlen (name);
	if (len + 4 > OVL_NAME_MAX)
	  return ENAMETOOLONG;
	memcpy (whname, ".wh.", 4);
	memcpy (whname + 4, name, len);
	whname[len + 4] = '\0';
	return layer_unlink (m, dir, whname);
      }
    case ST_RMDIR:
      return layer_rmdir (m, dir, name);
    case ST_GUARD_SET:
      {
	error_t err = guard_publish (m, env, a, s->guard);
	a->guard_set = !err;
	return err;
      }
    case ST_GUARD_CLEAR:
      {
	error_t err = guard_remove (m, env);
	if (!err)
	  a->guard_set = false;
	return err;
      }
    case ST_RESTORE_TIMES:
      if (a->restore)
	{
	  struct timespec atime = { a->restore->atime_s, a->restore->atime_ns };
	  struct timespec mtime = { a->restore->mtime_s, a->restore->mtime_ns };
	  (void) layer_utimens (dir, &atime, &mtime);
	}
      return 0;
    case ST_SET_TIMES:
      if (a->attrs->set_times)
	{
	  struct timespec atime = { a->attrs->atime_s, a->attrs->atime_ns };
	  struct timespec mtime = { a->attrs->mtime_s, a->attrs->mtime_ns };
	  (void) layer_utimens (obj, &atime, &mtime);
	}
      return 0;
    case ST_PURGE_WORK:
      (void) purge_staged (m, env, name, NULL);
      return 0;
    }
  return EINVAL;
}

static bool
changes_names (enum step_op op)
{
  return op == ST_LINK || op == ST_RENAME || op == ST_UNLINK
    || op == ST_UNLINK_MARKER || op == ST_RMDIR;
}

/* Put back what the steps before the commit changed in upper, newest
   first.  A rename, the unlink of a whiteout, and a link into a free
   slot come before a commit, and each has an exact inverse.  A link
   that replaced a file has none; txn_run does not come here after
   one.  */
static error_t
undo (struct mut *m, struct txn_env *env, const struct plan *p,
      unsigned first, unsigned failed, struct txn_args *a)
{
  error_t err = 0;

  for (unsigned i = failed; !err && i-- > first;)
    {
      const struct step *s = &p->steps[i];
      if (s->op == ST_RENAME)
	err = layer_rename (m, ref_obj (env, a, s->dir2),
			    ref_name (a, s->name2), ref_obj (env, a, s->dir),
			    ref_name (a, s->name), true);
      else if (s->op == ST_UNLINK)
	err = link_whiteout (m, env, ref_obj (env, a, s->dir),
			     ref_name (a, s->name), LINK_EXCL);
      else if (s->op == ST_UNLINK_MARKER)
	{
	  /* The marker file is gone and cannot be remade (its data was
	     the layer's).  A chrdev whiteout at the name puts the slot
	     back to the same view until the operation is retried. */
	  err = link_whiteout (m, env, ref_obj (env, a, s->dir),
			       ref_name (a, s->name), LINK_EXCL);
	}
      else if (s->op == ST_LINK)
	err = layer_unlink (m, ref_obj (env, a, s->dir),
			    ref_name (a, s->name));
    }
  if (!err && a->guard_set)
    {
      err = guard_remove (m, env);
      a->guard_set = false;
    }
  return err;
}

error_t
txn_run (struct mut *m, struct txn_env *env, const struct plan *p,
	 unsigned first, unsigned end, struct txn_args *a, bool *committed)
{
  error_t err = 0;
  unsigned i;

  if (env->failed)
    return EROFS;
  if (first == 0)
    {
      a->done = 0;
      a->guard_set = false;
      for (unsigned t = 0; t < 2; t++)
	snprintf (a->tmp_name[t], sizeof a->tmp_name[t], "#%016llx-%u",
		  (unsigned long long) env->nonce,
		  atomic_fetch_add (&env->counter, 1));
    }

  for (i = first; i < end; i++)
    {
      err = run_step (m, env, &p->steps[i], a);
      /* Past the step that cannot be undone the only way is forward:
	 one more try, as recovery would make.  */
      if (err && i <= p->commit && p->irreversible < i)
	{
	  error_t again = run_step (m, env, &p->steps[i], a);
	  if (again)
	    {
	      env->failed = true;
	      return err;
	    }
	  err = 0;
	}
      if (err)
	break;
      a->done = i + 1;
      if (i == p->commit)
	*committed = true;
    }
  if (!err)
    return 0;

  if (changes_names (p->steps[i].op)
      && (err == EEXIST || err == ENOENT || err == ENOTDIR || err == EISDIR
	  || err == ENOTEMPTY))
    /* The slot is not what the planner saw: a layer was changed
       underneath.  */
    err = ESTALE;

  if (i > p->commit)
    {
      /* Past the commit nothing is undone.  The marker unlink is
	 the one post-commit step whose failure leaves the view
	 half-renamed (the marker still hides the target name):
	 retry it once, as recovery would, and continue forward.
	 Other post-commit failures keep the established contract:
	 the record stands and writes stop. */
      error_t again = p->steps[i].op == ST_UNLINK_MARKER
	? run_step (m, env, &p->steps[i], a) : err;
      if (!again)
	{
	  a->done = i + 1;
	  for (i++; i < end; i++)
	    {
	      err = run_step (m, env, &p->steps[i], a);
	      if (err)
		break;
	      a->done = i + 1;
	    }
	  if (!err)
	    return 0;
	}
      /* The record stands for changes that may not be on disk, or it
	 could not be removed for good.  The next plan with a guard would
	 replace it, and later operations would make it stale.  */
      if (a->guard_set)
	env->failed = true;
      return err;
    }

  if (undo (m, env, p, first, i, a))
    env->failed = true;
  else if (p->steps[0].op == ST_MKDIR_WORK && a->done > 0)
    {
      layer_put (&a->tmp0.o);
      (void) purge_staged (m, env, a->tmp_name[0], NULL);
    }
  return err;
}

/* ---- mount ---- */

#define SELFTEST_DIR "#selftest"

static error_t
selftest_steps (struct mut *m, struct txn_env *env, struct upper_obj *dir,
		const char **what)
{
  struct upper_obj file = { { 0, 0 } }, wh = { { 0, 0 } }, sub = { { 0, 0 } };
  struct upper_obj sub2 = { { 0, 0 } }, other = { { 0, 0 } };
  struct probe p;
  error_t err;

#define STEP(text, call) \
  do { *what = (text); err = (call); if (err) goto out; } while (0)
#define EXPECT(text, cond) \
  do { *what = (text); if (!(cond)) { err = EIO; goto out; } } while (0)
#define KIND(name) (layer_probe (&dir->o, (name), false, &p), \
		    p.kind == PR_NONDIR || p.kind == PR_DIR \
		    ? (layer_put (&p.obj), p.kind) : p.kind)

  STEP ("making a file with no name (dir_mkfile)",
	layer_mkfile (dir, 0640, &file));
  STEP ("stat of a file with no name", layer_stat (&file.o, &p.st));
  EXPECT ("a file with no name keeps the mode it was made with",
	  (p.st.mode & 07777) == 0640 && S_ISREG (p.st.mode));
  STEP ("linking a file with no name (dir_link)",
	layer_link (m, dir, "f", &file, LINK_EXCL));
  *what = "an exclusive link over an existing name must fail";
  err = layer_link (m, dir, "f", &file, LINK_EXCL);
  EXPECT (*what, err == EEXIST);

  STEP ("making a 0:0 character device", make_whiteout (env, &wh));
  STEP ("replacing a file by a whiteout in one link",
	layer_link (m, dir, "f", &wh, LINK_REPLACE));
  EXPECT ("a 0:0 character device must stat as one",
	  KIND ("f") == PR_WHITEOUT);
  STEP ("replacing a whiteout by a file in one link",
	layer_link (m, dir, "f", &file, LINK_REPLACE));
  EXPECT ("a link over a whiteout must leave the file",
	  KIND ("f") == PR_NONDIR);
  STEP ("linking a second whiteout", layer_link (m, dir, "w", &wh, LINK_EXCL));

  STEP ("making a directory", layer_mkdir (m, dir, "d", 0700, &sub));
  *what = "a link over a directory must fail";
  err = layer_link (m, dir, "d", &file, LINK_REPLACE);
  EXPECT (*what, err != 0);
  *what = "renaming a directory over a whiteout must fail";
  err = layer_rename (m, dir, "d", dir, "w", false);
  /* An overlayfs parent answers merged semantics here: the
     whiteout name is negative, so the rename lands the directory
     (and the whiteout is gone).  Raw filesystems refuse.  Either
     steady state is one the txn plans handle (rename over a
     whiteout removes it first, under guard); what must not
     happen is a successful rename that loses one of the two. */
  EXPECT (*what, (err != 0 && KIND ("w") == PR_WHITEOUT && KIND ("d") == PR_DIR)
	  || (err == 0 && KIND ("w") == PR_DIR && KIND ("d") == PR_ABSENT));
  if (!err)
    {
      /* Overlay-parent semantics landed the directory at "w";
	 move it back so the steps below see the same shape.  The
	 whiteout is gone either way; "w" is recreated below. */
      err = layer_rename (m, dir, "w", dir, "d", true);
      if (err)
	goto out;
      err = layer_link (m, dir, "w", &wh, LINK_EXCL);
      if (err)
	goto out;
    }
  /* Upper and work are one filesystem, so a move between two
     directories here stands for the move between them; the upper
     directory itself is not touched.  */
  STEP ("making a second parent", layer_mkdir (m, dir, "o", 0700, &other));
  STEP ("moving a directory to another parent",
	layer_rename (m, dir, "d", &other, "d", true));
  STEP ("making a second directory", layer_mkdir (m, dir, "d", 0700, &sub2));
  *what = "an exclusive rename over an existing name must fail";
  err = layer_rename (m, dir, "d", &other, "d", true);
  EXPECT (*what, err == EEXIST);
  STEP ("moving a directory back", layer_rename (m, &other, "d", dir, "e",
						 true));
  STEP ("renaming a directory over an empty directory",
	layer_rename (m, dir, "e", dir, "d", false));
  STEP ("renaming a file over a whiteout",
	layer_rename (m, dir, "f", dir, "w", false));
  EXPECT ("a rename over a whiteout must leave the file",
	  KIND ("w") == PR_NONDIR && KIND ("f") == PR_ABSENT);
  STEP ("removing a whiteout that was unlinked and linked again",
	layer_link (m, dir, "x", &wh, LINK_EXCL));
  STEP ("unlinking a whiteout", layer_unlink (m, dir, "x"));
  STEP ("linking a whiteout whose link count went back to zero",
	layer_link (m, dir, "x", &wh, LINK_EXCL));
  err = 0;

 out:
#undef STEP
#undef EXPECT
#undef KIND
  if (file.o.handle)
    layer_put (&file.o);
  if (wh.o.handle)
    layer_put (&wh.o);
  if (sub.o.handle)
    layer_put (&sub.o);
  if (sub2.o.handle)
    layer_put (&sub2.o);
  if (other.o.handle)
    layer_put (&other.o);
  return err;
}

error_t
txn_selftest (struct mut *m, struct txn_env *env, const char **what)
{
  static const char *const leftovers[] = { "f", "w", "x" };
  struct upper_obj dir;
  struct probe inner;
  error_t err, cleanup = 0;

  *what = "making a directory in the work directory";
  err = layer_mkdir (m, &env->staging, SELFTEST_DIR, 0700, &dir);
  if (err)
    return err;
  err = selftest_steps (m, env, &dir, what);

  /* The directory is made of plain files and whiteouts only where the
     test got far enough; remove what it may have left, then let the
     staging wipe judge the rest.  */
  for (unsigned i = 0; i < 3; i++)
    {
      error_t e = layer_unlink (m, &dir, leftovers[i]);
      if (e && e != ENOENT && !cleanup)
	cleanup = e;
    }
  (void) layer_rmdir (m, &dir, "d");
  (void) layer_rmdir (m, &dir, "e");
  layer_probe (&dir.o, "o", false, &inner);
  if (inner.kind == PR_DIR)
    {
      struct upper_obj other = { inner.obj };
      (void) layer_rmdir (m, &other, "d");
      layer_put (&other.o);
    }
  else if (inner.kind == PR_NONDIR)
    layer_put (&inner.obj);
  (void) layer_rmdir (m, &dir, "o");
  layer_put (&dir.o);
  if (!cleanup)
    cleanup = layer_rmdir (m, &env->staging, SELFTEST_DIR);
  if (!err && cleanup)
    {
      *what = "removing the self-test's files";
      err = cleanup;
    }
  return err;
}

error_t
txn_mount (struct mut *m, struct txn_env *env,
	   const struct layer_obj *upper_root, const struct layer_obj *work,
	   uint64_t nonce, void (*log) (const char *msg, const char *name))
{
  struct probe p;
  error_t err;

  memset (env, 0, sizeof *env);
  env->upper_root.o = *upper_root;
  env->work.o = *work;
  env->nonce = nonce;

  err = layer_lock_exclusive (upper_root);
  if (!err)
    err = layer_lock_exclusive (work);
  if (err)
    return err;

  layer_probe (work, OVL_STAGING_NAME, false, &p);
  switch (p.kind)
    {
    case PR_ABSENT:
      err = layer_mkdir (m, &env->work, OVL_STAGING_NAME, 0700,
			 &env->staging);
      break;
    case PR_DIR:
      env->staging.o = p.obj;
      break;
    case PR_ERROR:
      err = p.err;
      break;
    case PR_WHITEOUT:
      err = ENOTDIR;
      break;
    default:
      layer_put (&p.obj);
      err = ENOTDIR;
    }
  /* Both shared inodes are synced once: every whiteout and marker made
     later is a link to an inode that is on disk already.  */
  if (!err)
    err = make_whiteout (env, &env->whiteout);
  if (!err)
    err = layer_sync (&env->whiteout.o, true);
  if (!err)
    err = txn_recover (m, env, log);
  if (!err)
    err = layer_mkfile (&env->staging, 0, &env->marker);
  if (!err)
    err = layer_sync (&env->marker.o, true);
  return err;
}
