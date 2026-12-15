/* crash.c - The crash matrix: every plan, every slot state, every point
   at which the translator or the machine can die.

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

/* The planners and the executor of the translator run here against
   layer_model.c.  For every operation and every state of the slots it
   touches (what upper holds at the name, and what the two lower layers
   hold), the test

     - takes the merged view before, with merge.c, and works out the
       view after from the view alone, without the plan;
     - runs the plan and compares;
     - M1: stops the plan before each layer mutation, lets the
       translator die, mounts again, and requires the view the label of
       the last finished step names (old, new, or either inside a
       window); then crashes the recovery itself
       at each of its mutations and requires the same view;
     - M2: at each of those points, and at the end, drops every subset
       of the name changes that were not synced, mounts, and requires
       the old view or the new view.  This runs twice: with a rename
       between two directories whole or missing, and with it as two
       changes, one per directory.  In the second run, where the
       operation is itself one such rename in upper, the states the
       upper filesystem's own rename can leave are accepted too, once
       the rename was sent: the object under both names, or under
       neither; and with the target gone as well only where the plan
       had moved the target away.  After a finished
       plan no directory may be left with a name in the staging
       directory and one in upper, in any subset: the next mount
       empties what it finds in the staging directory;
     - lets a plan with a guard end, or die and be recovered, has the
       user link the renamed file under its old name again or rename it
       back, syncs everything but the work directory, and lets the
       machine die: the record must not come back and be applied to
       slots that have moved on;
     - fails each layer mutation and each sync in turn, and separately
       that one and all after it, and requires a legal view at once
       (first case) and after the next mount (both).  A single failure
       must stop all writes exactly when it leaves the guard standing;
       then one more plan with a guard is tried and the machine dies
       with every subset lost.

   A view lists every visible path with its type, data and attributes,
   so "old or new" also means that no deleted lower name is back and no
   file's data is gone or unsynced under its name.  */

#include "../quota.h"
#include "../txn.h"
#include "layer_model.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

struct mut { int unused; };
static struct mut the_mut;

/* txn_exec's guard quota check reads the mount config; the host
   matrix runs with quotas unlimited (0) unless a test sets them. */
struct ovl_config ovl_config;

static int failures;
static unsigned long n_runs, n_m1, n_m1_recovery, n_m2, n_m2_recovery,
  n_fail, n_after_fail;
static const char *context = "";

/* ---- run selection and progress ----
   The full matrix is tens of thousands of setup/perform cycles
   times an exponential M2 subset enumeration, so a single process
   needs many minutes and shows nothing meanwhile (the failure mode
   that made "make check" look hung).  Selection restricts the
   matrix without touching the loops:

     crash [--op NAME] [--U N] [--L N] [--U2 N] [--L2 N]
           [--same-dir 0|1] [--skip-m2] [--skip-stale]
           [--verbose|--quiet] [--list] [--timing]

   Filters match against the enum values in op_names order and the
   U/L slot enums below; unset filters match everything.  --list
   prints each selected run as "op U L same U2 L2" and exits.
   --timing prints wall time per op after its loop.  --verbose
   prints one line per selected run before it runs.  The default
   summary line is unchanged when nothing is filtered. */
static const char *sel_op;
static int sel_U = -1, sel_L = -1, sel_U2 = -1, sel_L2 = -1, sel_same = -1;
static bool sel_skip_m2, sel_skip_stale, sel_verbose, sel_list, sel_timing;

static double
now_s (void)
{
  struct timespec ts;
  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

static bool
sel_match_int (const char *arg, int *out)
{
  char *end;
  long v = strtol (arg, &end, 10);
  if (end == arg || *end)
    return false;
  *out = (int) v;
  return true;
}

static void
fail (const char *fmt, ...)
{
  va_list ap;
  va_start (ap, fmt);
  fprintf (stderr, "FAIL %s: ", context);
  vfprintf (stderr, fmt, ap);
  fputc ('\n', stderr);
  va_end (ap);
  if (++failures > 40)
    {
      fprintf (stderr, "too many failures\n");
      exit (1);
    }
}

/* ---- the merged view ---- */

struct vent
{
  char path[64];
  char kind;                  /* 'f' or 'd' */
  int data, mode, uid;
};

struct view
{
  int n;
  struct vent e[48];
};

static void
view_put (struct view *v, const char *path, char kind, int data, int mode,
	  int uid)
{
  struct vent *e = &v->e[v->n++];
  if (v->n > 48)
    abort ();
  snprintf (e->path, sizeof e->path, "%s", path);
  e->kind = kind;
  e->data = data;
  e->mode = mode;
  e->uid = uid;
}

static void
view_walk (struct view *v, const char *prefix, const struct layer_obj *dirs,
	   unsigned ndirs)
{
  char names[MENT_MAX * 4][MNAME_MAX];
  int nnames = 0;

  for (unsigned d = 0; d < ndirs; d++)
    {
      const struct mobj *o = &model.obj[dirs[d].handle - 1];
      for (int i = 0; i < o->nent; i++)
	{
	  int k;
	  for (k = 0; k < nnames && strcmp (names[k], o->ent[i].name); k++)
	    ;
	  if (k == nnames
	      && !merge_name_reserved (o->ent[i].name,
				       strlen (o->ent[i].name)))
	    strcpy (names[nnames++], o->ent[i].name);
	}
    }

  /* Stack, not heap: this oracle runs ~1e6 times per slice and the
     merge is a few hundred bytes; malloc/free here was pure churn. */
  struct merge mobj;
  struct merge *m = &mobj;
  for (int k = 0; k < nnames; k++)
    {
      char path[64];
      snprintf (path, sizeof path, "%s%s%s", prefix, *prefix ? "/" : "",
		names[k]);
      /* The oracle is the production lookup rule, marker and all:
         each layer answers for the name and its ".wh.<name>"
         marker, first hit decides (see lookup.c).  Probing the
         name alone would let a marker resurrect its target.  A
         marker NAME is never a view entry of its own: the readdir
         snapshot consumes every ".wh.<target>" entry (directory
         markers included) as a whiteout of its target, so the
         oracle skips the name outright.  The directory-marker
         entry still counts through its target's scan, where it
         probes ordinary and hides nothing. */
      {
	size_t tl;
	if (merge_wh_target (names[k], strlen (names[k]), &tl))
	  continue;
      }
      merge_init (m);
      {
	char whname[OVL_NAME_MAX + 1];
	bool want_wh = false;
	size_t nlen = strlen (names[k]), tl;
	if (!merge_wh_target (names[k], nlen, &tl)
	    && nlen + 4 <= OVL_NAME_MAX)
	  {
	    memcpy (whname, ".wh.", 4);
	    memcpy (whname + 4, names[k], nlen);
	    whname[nlen + 4] = '\0';
	    want_wh = true;
	  }
	for (unsigned d = 0; d < ndirs; d++)
	  {
	    struct probe p;
	    layer_probe (&dirs[d], names[k], d + 1 < ndirs, &p);
	    if (want_wh && p.kind != PR_ERROR)
	      {
		struct probe wp;
		layer_probe (&dirs[d], whname, false, &wp);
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
		    merge_feed (m, &wp);
		    break;
		  }
		else if (wp.kind != PR_ABSENT)
		  layer_put (&wp.obj);
	      }
	    if (!merge_feed (m, &p))
	      break;
	  }
      }
      if (m->kind == V_ERROR)
	abort ();
      if (m->kind == V_NONDIR)
	{
	  const struct mobj *o = &model.obj[m->top.obj.handle - 1];
	  view_put (v, path, 'f', o->data, o->mode, o->uid);
	}
      else if (m->kind == V_DIR)
	{
	  struct layer_obj sub[3];
	  unsigned nsub = m->ndirs;
	  const struct mobj *o = &model.obj[m->dirs[0].handle - 1];
	  memcpy (sub, m->dirs, nsub * sizeof *sub);
	  view_put (v, path, 'd', 0, o->mode, o->uid);
	  view_walk (v, path, sub, nsub);
	}
    }
}

static int
vent_cmp (const void *a, const void *b)
{
  return strcmp (((const struct vent *) a)->path,
		 ((const struct vent *) b)->path);
}

#define NLOWER 2

static void
view_take (struct view *v, unsigned first_layer)
{
  struct layer_obj roots[NLOWER + 1];
  unsigned n = 0;
  for (unsigned l = first_layer; l <= NLOWER; l++)
    roots[n++] = model_handle (model.root[l]);
  v->n = 0;
  view_walk (v, "", roots, n);
  qsort (v->e, v->n, sizeof v->e[0], vent_cmp);
}

static const struct vent *
view_find (const struct view *v, const char *path)
{
  for (int i = 0; i < v->n; i++)
    if (strcmp (v->e[i].path, path) == 0)
      return &v->e[i];
  return NULL;
}

static bool
under (const char *path, const char *dir)
{
  size_t len = strlen (dir);
  return strncmp (path, dir, len) == 0 && path[len] == '/';
}

static bool
view_has_children (const struct view *v, const char *path)
{
  for (int i = 0; i < v->n; i++)
    if (under (v->e[i].path, path))
      return true;
  return false;
}

static void
view_remove (struct view *v, const char *path)
{
  int kept = 0;
  for (int i = 0; i < v->n; i++)
    if (strcmp (v->e[i].path, path) != 0 && !under (v->e[i].path, path))
      v->e[kept++] = v->e[i];
  v->n = kept;
}

static void
view_add (struct view *v, const char *path, char kind, int data, int mode,
	  int uid)
{
  view_put (v, path, kind, data, mode, uid);
  qsort (v->e, v->n, sizeof v->e[0], vent_cmp);
}

static void
view_move (struct view *v, const char *src, const char *dst)
{
  size_t len = strlen (src);
  view_remove (v, dst);
  for (int i = 0; i < v->n; i++)
    if (strcmp (v->e[i].path, src) == 0 || under (v->e[i].path, src))
      {
	char moved[64];
	snprintf (moved, sizeof moved, "%s%s", dst, v->e[i].path + len);
	strcpy (v->e[i].path, moved);
      }
  qsort (v->e, v->n, sizeof v->e[0], vent_cmp);
}

/* LENIENT names the one path whose data and attributes a machine crash
   may leave undefined: an object the operation made new.  Nothing was
   in it yet.  */
/* view_eq with the lenient entry's index precomputed.  The lenient
   path is one fixed string per run, and the M2 loops call view_eq
   ~1e6 times per slice, so re-strcmping it per entry was
   measurable.  LI < 0 means no entry is lenient (NULL or absent;
   i == LI never fires). */
static bool
view_eq_at (const struct view *got, const struct view *want, int li)
{
  if (got->n != want->n)
    return false;
  for (int i = 0; i < got->n; i++)
    {
      const struct vent *g = &got->e[i], *w = &want->e[i];
      bool loose = i == li;
      if (strcmp (g->path, w->path) != 0 || g->kind != w->kind)
	return false;
      if (g->data != w->data && !(loose && g->data == -1))
	return false;
      if ((g->mode != w->mode || g->uid != w->uid)
	  && !(loose && g->mode == -1 && g->uid == -1))
	return false;
    }
  return true;
}

static int
view_lenient_index (const struct view *got, const char *lenient)
{
  if (!lenient)
    return -1;
  for (int i = 0; i < got->n; i++)
    if (strcmp (got->e[i].path, lenient) == 0)
      return i;
  return -1;
}

static bool
view_eq (const struct view *got, const struct view *want,
	 const char *lenient)
{
  return view_eq_at (got, want, view_lenient_index (got, lenient));
}

static void
view_print (const char *title, const struct view *v)
{
  fprintf (stderr, "  %s:", title);
  for (int i = 0; i < v->n; i++)
    fprintf (stderr, " %s(%c,%d,%o,%d)", v->e[i].path, v->e[i].kind,
	     v->e[i].data, (unsigned) v->e[i].mode, v->e[i].uid);
  fputc ('\n', stderr);
}

/* ---- slot states ---- */

/* What the two lower layers hold at the name.  */
enum { L_NONE, L_FILE, L_DIR, L_DIR_FULL, L_DIR_DIR, L_WHITEOUT_FILE,
       L_MARKER_FILE, L_MARKER_DIR, L_SAME_FILE, L_SAME_DIR, L_MAX };
/* What upper holds. */
enum { U_ABSENT, U_WHITEOUT, U_FILE, U_DIR, U_DIR_WH, U_DIR_OPAQUE,
       U_DIR_OPAQUE_WH, U_DIR_FULL, U_MARKER, U_FILE_MARKER,
       U_WHITEOUT_MARKER, U_MAX };

static void
add_in (unsigned layer, const char *base, const char *leaf, char kind,
	int tag)
{
  char path[64];
  snprintf (path, sizeof path, "%s/%s", base, leaf);
  model_add (layer, path, kind, tag);
}

static void
build_slot (int U, int L, const char *path, int tag)
{
  switch (L)
    {
    case L_FILE:
      model_add (1, path, 'f', tag + 1);
      break;
    case L_DIR:
      model_add (1, path, 'd', 0);
      break;
    case L_DIR_FULL:
      model_add (1, path, 'd', 0);
      add_in (1, path, "h", 'f', tag + 2);
      break;
    case L_DIR_DIR:
      model_add (1, path, 'd', 0);
      model_add (2, path, 'd', 0);
      add_in (2, path, "h", 'f', tag + 3);
      break;
    case L_WHITEOUT_FILE:
      model_add (1, path, 'w', 0);
      model_add (2, path, 'f', tag + 4);
      break;
    case L_MARKER_FILE:
      /* An OCI ".wh.<base>" file in layer 1 hides <base> in layer 2;
	 path is ".../<base>", so the marker is its sibling. */
      {
	const char *slash = strrchr (path, '/');
	char mpath[64];
	snprintf (mpath, sizeof mpath, "%.*s/.wh.%s",
		  (int) (slash - path), path, slash + 1);
	model_add (1, mpath, 'f', tag + 7);
	model_add (2, path, 'f', tag + 4);
	break;
      }
    case L_MARKER_DIR:
      {
	const char *slash = strrchr (path, '/');
	char mpath[64];
	snprintf (mpath, sizeof mpath, "%.*s/.wh.%s",
		  (int) (slash - path), path, slash + 1);
	/* A directory marker is ordinary: the name stays visible. */
	model_add (1, mpath, 'd', 0);
	model_add (2, path, 'f', tag + 4);
	break;
      }
    case L_SAME_FILE:
      {
	const char *slash = strrchr (path, '/');
	char mpath[64];
	snprintf (mpath, sizeof mpath, "%.*s/.wh.%s",
		  (int) (slash - path), path, slash + 1);
	/* Ill-formed same-layer pair: marker and target together in
	   layer 1.  Within-layer rule: the marker hides the target. */
	model_add (1, mpath, 'f', tag + 7);
	model_add (1, path, 'f', tag + 4);
	break;
      }
    case L_SAME_DIR:
      {
	const char *slash = strrchr (path, '/');
	char mpath[64];
	snprintf (mpath, sizeof mpath, "%.*s/.wh.%s",
		  (int) (slash - path), path, slash + 1);
	model_add (1, mpath, 'f', tag + 7);
	model_add (1, path, 'd', 0);
	add_in (1, path, "h", 'f', tag + 2);
	break;
      }
    }
  switch (U)
    {
    case U_WHITEOUT:
      model_add (0, path, 'w', 0);
      break;
    case U_FILE:
      model_add (0, path, 'f', tag + 5);
      break;
    case U_MARKER:
      {
	const char *slash = strrchr (path, '/');
	char mpath[64];
	snprintf (mpath, sizeof mpath, "%.*s/.wh.%s",
		  (int) (slash - path), path, slash + 1);
	model_add (0, mpath, 'f', tag + 8);
	break;
      }
    case U_WHITEOUT_MARKER:
      /* A crashed conversion pair: a chrdev whiteout at the name
	 beside its ".wh.<name>" marker.  slot_probe must report the
	 marker form with the whiteout counted as the hidden occupant,
	 or the marker plans would unlink the marker and resurrect the
	 lower name behind the whiteout. */
      model_add (0, path, 'w', 0);
      {
	const char *slash = strrchr (path, '/');
	char mpath[64];
	snprintf (mpath, sizeof mpath, "%.*s/.wh.%s",
		  (int) (slash - path), path, slash + 1);
	model_add (0, mpath, 'f', tag + 8);
	break;
      }
    case U_FILE_MARKER:
      model_add (0, path, 'f', tag + 5);
      {
	const char *slash = strrchr (path, '/');
	char mpath[64];
	snprintf (mpath, sizeof mpath, "%.*s/.wh.%s",
		  (int) (slash - path), path, slash + 1);
	model_add (0, mpath, 'f', tag + 8);
	break;
      }
    case U_DIR: case U_DIR_WH: case U_DIR_OPAQUE: case U_DIR_OPAQUE_WH:
    case U_DIR_FULL:
      model_add (0, path, 'd', 0);
      if (U == U_DIR_WH || U == U_DIR_OPAQUE_WH)
	add_in (0, path, "h", 'w', 0);
      if (U == U_DIR_OPAQUE || U == U_DIR_OPAQUE_WH)
	add_in (0, path, OVL_OPAQUE_NAME, 'f', 0);
      if (U == U_DIR_FULL)
	add_in (0, path, "g", 'f', tag + 6);
      break;
    }
}

/* ---- one run ---- */

enum optype
{
  OP_UNLINK, OP_RMDIR, OP_CREATE, OP_CREATE_REPLACE, OP_MKDIR, OP_LINK,
  OP_LINK_REPLACE, OP_COPYUP, OP_COPYUP_NODATA, OP_COPYUP_DETACHED,
  OP_RENAME, OP_RENAME_EXCL, OP_MAX
};

static const char *const op_names[] =
{
  "unlink", "rmdir", "create", "create-replace", "mkdir", "link",
  "link-replace", "copyup", "copyup-nodata", "copyup-detached", "rename",
  "rename-excl",
};

struct run
{
  enum optype op;
  int U, L;                   /* the slot p/n */
  int U2, L2;                 /* rename: the target slot */
  bool same_dir;              /* rename: target is p/m, else q/n */
};

static bool
is_rename (const struct run *r)
{
  return r->op == OP_RENAME || r->op == OP_RENAME_EXCL;
}

/* Selection predicate and driver shared by the matrix loops and
   --list, so a listed run is exactly a run that would execute.
   check_run/check_stale_guard are defined further below, after
   the view machinery they drive. */
static void check_run (const struct run *r);
static void check_stale_guard (const struct run *r);

static bool
run_selected (const struct run *r)
{
  if (sel_op && strcmp (sel_op, op_names[r->op]))
    return false;
  if (sel_U >= 0 && r->U != sel_U)
    return false;
  if (sel_L >= 0 && r->L != sel_L)
    return false;
  if (is_rename (r))
    {
      if (sel_U2 >= 0 && r->U2 != sel_U2)
	return false;
      if (sel_L2 >= 0 && r->L2 != sel_L2)
	return false;
      if (sel_same >= 0 && (int) r->same_dir != sel_same)
	return false;
    }
  else if (sel_U2 >= 0 || sel_L2 >= 0 || sel_same >= 0)
    return false;
  return true;
}

static void
run_one (const struct run *r)
{
  if (sel_verbose && !sel_list)
    fprintf (stderr, "run %s U=%d L=%d%s U2=%d L2=%d\n", op_names[r->op],
	     r->U, r->L, is_rename (r) ? (r->same_dir ? " same-dir"
						  : " cross-dir") : "",
	     r->U2, r->L2);
  check_run (r);
  if (!sel_skip_stale)
    check_stale_guard (r);
}

static const char *
dst_path (const struct run *r)
{
  return r->same_dir ? "p/m" : "q/n";
}

static struct txn_env env;

/* Everything a run leaves for the checks.  Static: it must survive the
   longjmp out of a crashed run.  */
static struct
{
  error_t plan_err, run_err;
  bool applicable, committed;
  struct plan plan;
  struct txn_args args;
  struct upper_obj src_dir, dst_dir, src_obj;
  struct layer_obj copy_from;
  struct new_attrs attrs;
  struct ovl_stat restore;
} out;

static void
dir_layers (const char *path, struct layer_obj *layers, unsigned *n)
{
  *n = 0;
  for (unsigned l = 0; l <= NLOWER; l++)
    layers[(*n)++] = model_handle (model_find (l, path));
}

static void
fill_dir_facts (struct slot *s)
{
  if (s->visible != V_DIR)
    return;
  struct view inside = { 0 };
  view_walk (&inside, "", s->objs, s->nobjs);
  s->dir_empty = inside.n == 0;
  s->upper_bare = s->top_is_upper
    && model.obj[s->objs[0].handle - 1].nent == 0;
}

/* The shell's part, without nodes: probe, plan, run.  */
static void
perform (const struct run *r, const struct view *v0)
{
  struct layer_obj layers[NLOWER + 1], layers2[NLOWER + 1];
  struct slot src, dst;
  unsigned n, n2;
  bool rename = is_rename (r);
  const char *dpath = rename && !r->same_dir ? "q" : "p";
  const char *dname = rename && r->same_dir ? "m" : "n";

  memset (&out, 0, sizeof out);
  out.applicable = true;
  dir_layers ("p", layers, &n);
  if (slot_probe (layers, n, true, "n", &src))
    abort ();
  fill_dir_facts (&src);

  const struct vent *seen = view_find (v0, "p/n");
  enum verdict_kind want = !seen ? V_NEGATIVE : seen->kind == 'd' ? V_DIR
    : V_NONDIR;
  if (src.visible != want)
    fail ("slot_probe says %d, merge.c says %d", src.visible, want);

  out.src_dir.o = layers[0];
  out.dst_dir.o = layers[0];
  out.args.src_dir = &out.src_dir;
  out.args.dst_dir = &out.dst_dir;
  out.args.src_name = "n";
  out.args.dst_name = dname;
  out.args.src_path = "p";
  out.args.dst_path = dpath;
  out.attrs = (struct new_attrs) { .mode = 0640, .uid = 1000 };
  out.args.attrs = &out.attrs;

  switch (r->op)
    {
    case OP_UNLINK:
      out.plan_err = plan_unlink (&src, &out.plan);
      break;
    case OP_RMDIR:
      out.plan_err = plan_rmdir (&src, &out.plan);
      break;
    case OP_CREATE:
    case OP_CREATE_REPLACE:
      out.plan_err = plan_create (&src, false, r->op == OP_CREATE_REPLACE,
				  &out.plan);
      break;
    case OP_MKDIR:
      out.plan_err = plan_mkdir (&src, &out.plan);
      break;
    case OP_LINK:
    case OP_LINK_REPLACE:
      out.src_obj.o = model_handle (model_find (0, "p/src"));
      out.args.src_obj = &out.src_obj;
      out.plan_err = plan_create (&src, true, r->op == OP_LINK_REPLACE,
				  &out.plan);
      break;
    case OP_COPYUP:
    case OP_COPYUP_NODATA:
    case OP_COPYUP_DETACHED:
      {
	const struct mobj *low;
	if (src.visible == V_NEGATIVE || src.top_is_upper
	    || (src.visible == V_DIR && r->op != OP_COPYUP))
	  {
	    out.applicable = false;
	    break;
	  }
	low = &model.obj[src.objs[0].handle - 1];
	out.attrs = (struct new_attrs)
	  { .mode = low->mode, .uid = low->uid, .set_times = true };
	out.copy_from = src.objs[0];
	out.args.copy_from = &out.copy_from;
	layer_stat (&out.src_dir.o, &out.restore);
	out.args.restore = &out.restore;
	plan_copyup (src.visible == V_DIR, r->op == OP_COPYUP,
		     r->op == OP_COPYUP_DETACHED, &out.plan);
	break;
      }
    case OP_RENAME:
    case OP_RENAME_EXCL:
      dir_layers (dpath, layers2, &n2);
      if (slot_probe (layers2, n2, true, dname, &dst))
	abort ();
      fill_dir_facts (&dst);
      out.dst_dir.o = layers2[0];
      if (src.visible != V_NEGATIVE && src.top_is_upper)
	{
	  out.src_obj.o = src.objs[0];
	  out.args.src_obj = &out.src_obj;
	}
      out.plan_err = plan_rename (&src, &dst, r->op == OP_RENAME_EXCL,
				  &out.plan);
      /* The handles stay good: the model never frees a named object
	 behind a handle.  */
      slot_release (&dst);
      break;
    default:
      abort ();
    }

  /* The model's handles are plain numbers, so the slot's references
     can go before the plan runs.  */
  free (src.objs);

  if (!out.applicable || out.plan_err)
    return;
  out.run_err = txn_run (&the_mut, &env, &out.plan, 0, out.plan.nsteps,
			 &out.args, &out.committed);
}

static void
mount (void)
{
  error_t err = txn_mount (&the_mut, &env, &(struct layer_obj)
			   { model.root[0] + 1, 0 },
			   &(struct layer_obj) { model.work + 1, 0 }, 7, NULL);
  if (model_upper_died)
    {
      fail ("mount: dir_rmdir of a directory that has a second name, by "
	    "the name its \"..\" does not belong to");
      abort ();
    }
  if (err)
    {
      fail ("mount: %s", strerror (err));
      abort ();
    }
}

static void
setup (const struct run *r)
{
  struct view v;

  model_reset (NLOWER);
  for (unsigned l = 0; l <= NLOWER; l++)
    {
      model_add (l, "p", 'd', 0);
      model_add (l, "q", 'd', 0);
    }
  model_add (0, "p/src", 'f', 77);
  /* Shows nothing; a mkdir over it is a plan with a guard.  */
  model_add (0, "q/w", 'w', 0);
  build_slot (r->U, r->L, "p/n", 100);
  if (is_rename (r))
    build_slot (r->U2, r->L2, dst_path (r), 200);
  /* The trees are on disk; what the mount makes is as durable as its
     own syncs made it.  */
  model_settle ();
  mount ();
  model_nlog = 0;

  /* The shell copies a lower file up before it renames it.  */
  view_take (&v, 0);
  if (is_rename (r) && model_find (0, "p/n") < 0 && view_find (&v, "p/n")
      && view_find (&v, "p/n")->kind == 'f')
    {
      struct run copy = { .op = OP_COPYUP, .U = r->U, .L = r->L };
      model_arm (MF_NONE, 0);
      perform (&copy, &v);
      if (out.run_err || !out.committed)
	abort ();
      model_settle ();
      model.locked[model.root[0]] = model.locked[model.work] = true;
    }
}

/* ---- what the operation must do, from the view alone ---- */

static struct view v_low;       /* the lower layers alone */

static bool
dir_has_lower (const char *path)
{
  int up = model_find (0, path);
  const struct vent *low = view_find (&v_low, path);
  if (up < 0)
    return true;
  for (int i = 0; i < model.obj[up].nent; i++)
    if (strcmp (model.obj[up].ent[i].name, OVL_OPAQUE_NAME) == 0)
      return false;
  return low && low->kind == 'd';
}

/* Returns the errno the operation must give, or 0 with *VN the view
   after it.  */
static error_t
expect (const struct run *r, const struct view *v0, struct view *vn)
{
  const struct vent *src = view_find (v0, "p/n"), *dst;

  *vn = *v0;
  switch (r->op)
    {
    case OP_UNLINK:
      /* Deliberate deviation: a chrdev whiteout over no lower entry
	 unlinks successfully (removing the whiteout itself leaves
	 the merged view unchanged).  Layer clients nested under an
	 overlay unlink their own whiteouts this way; see
	 plan_unlink.  Every other invisible name stays ENOENT. */
      if (!src && r->U == U_WHITEOUT && r->L == L_NONE)
	return 0;
      if (!src)
	return ENOENT;
      if (src->kind == 'd')
	return EISDIR;
      view_remove (vn, "p/n");
      return 0;
    case OP_RMDIR:
      if (!src)
	return ENOENT;
      if (src->kind != 'd')
	return ENOTDIR;
      if (view_has_children (v0, "p/n"))
	return ENOTEMPTY;
      view_remove (vn, "p/n");
      return 0;
    case OP_CREATE:
    case OP_MKDIR:
    case OP_LINK:
      if (src)
	return EEXIST;
      /* Fall through.  */
    case OP_CREATE_REPLACE:
    case OP_LINK_REPLACE:
      if (src && src->kind == 'd')
	return EISDIR;
      view_remove (vn, "p/n");
      if (r->op == OP_LINK || r->op == OP_LINK_REPLACE)
	view_add (vn, "p/n", 'f', 77, 0644, 0);
      else
	view_add (vn, "p/n", r->op == OP_MKDIR ? 'd' : 'f', 0, 0640, 1000);
      return 0;
    case OP_COPYUP:
    case OP_COPYUP_NODATA:
    case OP_COPYUP_DETACHED:
      if (r->op == OP_COPYUP_NODATA)
	for (int i = 0; i < vn->n; i++)
	  if (strcmp (vn->e[i].path, "p/n") == 0)
	    vn->e[i].data = 0;
      return 0;
    case OP_RENAME:
    case OP_RENAME_EXCL:
      dst = view_find (v0, dst_path (r));
      if (!src)
	return ENOENT;
      if (r->op == OP_RENAME_EXCL && dst)
	return EEXIST;
      if (src->kind == 'd')
	{
	  if (dst && dst->kind != 'd')
	    return ENOTDIR;
	  if (dir_has_lower ("p/n"))
	    return EXDEV;
	  if (dst && view_has_children (v0, dst_path (r)))
	    return ENOTEMPTY;
	}
      else if (dst && dst->kind == 'd')
	return EISDIR;
      view_move (vn, "p/n", dst_path (r));
      return 0;
    default:
      abort ();
    }
}

/* ---- the checks ---- */

static struct view V0, VN;
static const char *new_path;    /* the object the operation makes new */

/* legal() with VN's lenient index precomputed for V (the fold
   hoists it to the call site, which knows V only after the mount;
   it is still one scan, not one per entry). */
static bool
legal_at (const struct view *v, bool lenient, int li)
{
  return view_eq_at (v, &V0, -1)
    || view_eq_at (v, &VN, lenient ? li : -1);
}

static bool
legal (const struct view *v, bool lenient)
{
  return legal_at (v, lenient,
		   lenient ? view_lenient_index (v, new_path) : -1);
}

/* The plan renames the source to the target with one rename in upper,
   between two directories.  */
static bool plan_renames_across;
/* It first moves the target it replaces out of the way.  */
static bool plan_moves_target_out;

/* Has the logged run sent a rename between two directories of upper?
   The plan sends that one, and so does a recovery that finishes it.  */
static bool
log_renames_across (int staging)
{
  for (unsigned k = 0; k < model_nlog; k++)
    if (model_log[k].type == MO_RENAME && model_log[k].dir != model_log[k].dir2
	&& model_log[k].dir != staging && model_log[k].dir2 != staging)
      return true;
  return false;
}

/* What a machine crash makes of that one rename when it keeps the
   change to one directory only: both names, or the source gone with
   the target as it was.  Where the plan had moved the target away, the
   source and the target can both be gone.  None of this can be before
   the rename was sent (ISSUED).  The overlay cannot be more durable
   than its upper filesystem's own rename.  */
static bool
rename_torn (const struct view *v, const struct run *r, bool issued)
{
  struct view t;

  if (!plan_renames_across || !model_torn_renames || !issued)
    return false;
  t = VN;
  for (int i = 0; i < V0.n; i++)
    if (strcmp (V0.e[i].path, "p/n") == 0 || under (V0.e[i].path, "p/n"))
      view_add (&t, V0.e[i].path, V0.e[i].kind, V0.e[i].data, V0.e[i].mode,
		V0.e[i].uid);
  if (view_eq (v, &t, NULL))
    return true;
  t = V0;
  view_remove (&t, "p/n");
  if (view_eq (v, &t, NULL))
    return true;
  if (!plan_moves_target_out)
    return false;
  view_remove (&t, dst_path (r));
  return view_eq (v, &t, NULL);
}

static bool
reaches (int from, int target)
{
  if (from == target)
    return true;
  if (model.obj[from].kind == MK_DIR)
    for (int i = 0; i < model.obj[from].nent; i++)
      if (reaches (model.obj[from].ent[i].obj, target))
	return true;
  return false;
}

static void
check_no_staging_alias (int staging, unsigned drop)
{
  const struct mobj *st = &model.obj[staging];
  for (int i = 0; i < st->nent; i++)
    if (model.obj[st->ent[i].obj].kind == MK_DIR
	&& reaches (model.root[0], st->ent[i].obj))
      fail ("M2: after the finished plan, lost set %#x leaves a directory "
	    "of upper with the name %s in the staging directory", drop,
	    st->ent[i].name);
}

static void
complain (const char *what, const struct view *got)
{
  fail ("%s", what);
  view_print ("old", &V0);
  view_print ("new", &VN);
  view_print ("got", got);
  for (unsigned i = 0; i < out.plan.nsteps; i++)
    fprintf (stderr, "  step %u: op %d after %d%s\n", i, out.plan.steps[i].op,
	     out.plan.steps[i].after, i == out.plan.commit ? " (commit)" : "");
}

static void
check_staging_clean (const char *when)
{
  if (model.obj[env.staging.o.handle - 1].nent != 0)
    fail ("%s: the staging directory is not empty", when);
  for (int i = 0; i < model.obj[model.work].nent; i++)
    if (strcmp (model.obj[model.work].ent[i].name, OVL_GUARD_NAME) == 0)
      fail ("%s: the guard is still there", when);
}

static bool
view_labelled (const struct view *v, enum step_view label)
{
  switch (label)
    {
    case SV_OLD: return view_eq (v, &V0, NULL);
    case SV_NEW: return view_eq (v, &VN, NULL);
    case SV_WINDOW:
      return view_eq (v, &V0, NULL) || view_eq (v, &VN, NULL);
    }
  return false;
}

/* The view the label of the last finished step promises.  The step
   that publishes the guard is several layer calls, and the record
   counts from its link on, before the step has ended.  */
static bool
label_holds (const struct view *v, unsigned done)
{
  if (view_labelled (v, done ? out.plan.steps[done - 1].after : SV_OLD))
    return true;
  return done < out.plan.nsteps && out.plan.steps[done].op == ST_GUARD_SET
    && view_labelled (v, out.plan.steps[done].after);
}

/* The machine died and left BASE; now it dies again inside the
   recovery, at each of its mutations, losing each subset of what the
   recovery had not synced.  */
static void
check_m2_recovery (const struct run *r, const struct model *base, unsigned at,
		   uint32_t drop, bool issued)
{
  static struct model stopped;
  static struct mop log_stopped[MLOG_MAX];
  struct view got;

  for (volatile unsigned rec = 1;; rec++)
    {
      volatile bool finished = false;
      unsigned nlog, loose;

      model = *base;
      model_nlog = 0;
      model_arm (MF_CRASH, rec);
      if (setjmp (model_crash_jmp) == 0)
	{
	  mount ();
	  finished = true;
	}
      model_arm (MF_NONE, 0);
      if (finished)
	return;
      stopped = model;
      nlog = model_nlog;
      memcpy (log_stopped, model_log, nlog * sizeof *log_stopped);
      bool issued_now = issued
	|| log_renames_across (env.staging.o.handle - 1);
      loose = model_machine_died (base, 0);
      for (uint32_t drop2 = 0; drop2 < 1u << loose; drop2++)
	{
	  model = stopped;
	  model_nlog = nlog;
	  memcpy (model_log, log_stopped, nlog * sizeof *log_stopped);
	  model_machine_died (base, drop2);
	  mount ();
	  view_take (&got, 0);
	  n_m2_recovery++;
	  if (!legal (&got, true) && !rename_torn (&got, r, issued_now))
	    {
	      char what[200];
	      snprintf (what, sizeof what, "M2: machine dies before mutation "
			"%u, lost set %#x; dies again before mutation %u of "
			"the recovery, lost set %#x of %u", at,
			(unsigned) drop, (unsigned) rec, (unsigned) drop2,
			loose);
	      complain (what, &got);
	    }
	}
    }
}

/* ---- a guard record that comes back ---- */

/* What a user does next with the slots a guard named: gives the renamed
   file its old name again as a second link, or renames it back.  These
   are the states the rules of recovery act on.  */
enum follow { F_LINK_BACK, F_RENAME_BACK, F_MAX };

/* Returns false if the operation does not apply to the state.  */
static bool
follow_up (const struct run *r, enum follow f)
{
  struct layer_obj lp[NLOWER + 1], lq[NLOWER + 1];
  static struct upper_obj dir_p, dir_q, obj;
  static struct txn_args args;
  const char *qpath = r->same_dir ? "p" : "q";
  const char *qname = r->same_dir ? "m" : "n";
  struct slot at_p, at_q;
  struct plan plan;
  unsigned n;
  bool committed = false, ran = false;
  error_t err;

  dir_layers ("p", lp, &n);
  if (slot_probe (lp, n, true, "n", &at_p))
    abort ();
  dir_layers (qpath, lq, &n);
  if (slot_probe (lq, n, true, qname, &at_q))
    abort ();
  fill_dir_facts (&at_p);
  fill_dir_facts (&at_q);
  dir_p.o = lp[0];
  dir_q.o = lq[0];
  memset (&args, 0, sizeof args);
  args.src_obj = &obj;

  if (at_q.visible != V_NEGATIVE && at_q.top_is_upper)
    {
      obj.o = at_q.objs[0];
      if (f == F_LINK_BACK)
	{
	  err = at_q.visible == V_NONDIR
	    ? plan_create (&at_p, true, true, &plan) : EPERM;
	  args.src_dir = args.dst_dir = &dir_p;
	  args.src_name = args.dst_name = "n";
	  args.src_path = args.dst_path = "p";
	}
      else
	{
	  err = plan_rename (&at_q, &at_p, false, &plan);
	  args.src_dir = &dir_q;
	  args.dst_dir = &dir_p;
	  args.src_name = qname;
	  args.dst_name = "n";
	  args.src_path = qpath;
	  args.dst_path = "p";
	}
      if (!err)
	{
	  err = txn_run (&the_mut, &env, &plan, 0, plan.nsteps, &args,
			 &committed);
	  ran = !err;
	}
    }
  free (at_p.objs);
  free (at_q.objs);
  return ran;
}

/* The user synced everything they touched; nobody synced the work
   directory.  */
static void
sync_all_but_work (void)
{
  for (unsigned k = 0; k < model_nlog; k++)
    {
      if (model_log[k].dir != model.work)
	model_log[k].dir_synced = true;
      if (model_log[k].dir2 != model.work)
	model_log[k].dir2_synced = true;
    }
  for (int i = 0; i < MOBJ_MAX; i++)
    {
      model.obj[i].data_durable = model.obj[i].attr_durable = true;
      model.obj[i].kind_volatile = false;
    }
}

static unsigned long n_stale;

/* The machine dies now and loses every change that is not durable.
   BASE is the state the log starts from.  The view must stay.  */
static void
stale_guard_crash (const struct model *base, const char *what)
{
  static struct model live;
  static struct mop log_live[MLOG_MAX];
  struct view before, got;
  unsigned nlog;

  view_take (&before, 0);
  sync_all_but_work ();
  live = model;
  nlog = model_nlog;
  memcpy (log_live, model_log, sizeof log_live);
  for (int torn = 0; torn < 2; torn++)
    {
      model = live;
      model_nlog = nlog;
      memcpy (model_log, log_live, sizeof log_live);
      model_torn_renames = torn;
      model_machine_died (base, ~0u);
      mount ();
      view_take (&got, 0);
      n_stale++;
      if (!view_eq (&got, &before, NULL))
	{
	  fail ("%s", what);
	  view_print ("before the crash", &before);
	  view_print ("after the mount", &got);
	}
    }
}

/* A step failed after the commit and the guard record still stands for
   changes that may not be on disk.  The next plan with a guard would
   replace the record: try one, a mkdir over the whiteout q/w, and then
   let the machine die.  The first operation's slots must still come
   out old or new.  */
static void
check_after_failure (const struct run *r, const struct model *s0)
{
  static struct model live;
  static struct mop log_live[MLOG_MAX];
  static struct upper_obj dir_q;
  static struct txn_args args;
  static struct new_attrs attrs = { .mode = 0755 };
  struct layer_obj lq[NLOWER + 1];
  struct slot at_w;
  struct plan plan;
  struct view got;
  unsigned n, nlog;
  bool committed = false;

  dir_layers ("q", lq, &n);
  if (slot_probe (lq, n, true, "w", &at_w) || plan_mkdir (&at_w, &plan))
    abort ();
  free (at_w.objs);
  dir_q.o = lq[0];
  memset (&args, 0, sizeof args);
  args.src_dir = args.dst_dir = &dir_q;
  args.src_name = args.dst_name = "w";
  args.src_path = args.dst_path = "q";
  args.attrs = &attrs;
  (void) txn_run (&the_mut, &env, &plan, 0, plan.nsteps, &args, &committed);

  live = model;
  nlog = model_nlog;
  memcpy (log_live, model_log, sizeof log_live);
  bool issued = log_renames_across (env.staging.o.handle - 1);
  for (int torn = 0; torn < 2; torn++)
    {
      model_torn_renames = torn;
      unsigned loose = model_machine_died (s0, 0);
      if (loose > 16)
	{
	  fail ("after a failed step: %u unsynced name changes", loose);
	  continue;
	}
      for (uint32_t drop = 0; drop < 1u << loose; drop++)
	{
	  model = live;
	  model_nlog = nlog;
	  memcpy (model_log, log_live, sizeof log_live);
	  model_machine_died (s0, drop);
	  mount ();
	  view_take (&got, 0);
	  view_remove (&got, "q/w");
	  n_after_fail++;
	  if (!legal (&got, true) && !rename_torn (&got, r, issued))
	    {
	      char what[160];
	      snprintf (what, sizeof what, "a step failed after the commit and "
			"left the guard; one more plan with a guard %s; the "
			"machine dies, lost set %#x of %u", committed
			? "ran" : "was refused", (unsigned) drop, loose);
	      complain (what, &got);
	    }
	}
    }
}

static void
check_run (const struct run *r)
{
  static struct model s0, crashed, m2base;
  static struct mop log_saved[MLOG_MAX];
  struct txn_env env0;
  struct view got, after_m1;
  unsigned total, nlog_saved;
  static char ctx[160];
  error_t want;

  snprintf (ctx, sizeof ctx, "%s U=%d L=%d%s U2=%d L2=%d", op_names[r->op],
	    r->U, r->L, is_rename (r) ? (r->same_dir ? " same-dir"
					 : " cross-dir") : "", r->U2, r->L2);
  context = ctx;

  setup (r);
  s0 = model;
  env0 = env;
  view_take (&V0, 0);
  view_take (&v_low, 1);
  want = expect (r, &V0, &VN);
  new_path = r->op == OP_CREATE || r->op == OP_CREATE_REPLACE
    || r->op == OP_MKDIR ? "p/n" : NULL;

  model_arm (MF_NONE, 0);
  perform (r, &V0);
  if (!out.applicable)
    return;
  if (out.plan_err != want)
    {
      fail ("plan gives %s, the view asks for %s", strerror (out.plan_err),
	    strerror (want));
      return;
    }
  if (want)
    return;
  n_runs++;
  total = model_mutations ();
  view_take (&got, 0);
  if (out.run_err || !view_eq (&got, &VN, NULL)
      || out.committed != (out.plan.commit < out.plan.nsteps))
    {
      complain ("the whole plan does not give the new view", &got);
      return;
    }
  plan_renames_across = plan_moves_target_out = false;
  for (unsigned i = 0; i < out.plan.nsteps; i++)
    if (out.plan.steps[i].op == ST_RENAME && out.plan.steps[i].dir == R_SRC_DIR
	&& out.plan.steps[i].dir2 == R_DST_DIR && !r->same_dir)
      plan_renames_across = true;
    else if (out.plan.steps[i].op == ST_RENAME
	     && out.plan.steps[i].dir == R_DST_DIR
	     && out.plan.steps[i].dir2 == R_STAGING)
      plan_moves_target_out = true;
  if (txn_recover (&the_mut, &env, NULL))
    fail ("recovery after a finished plan fails");
  view_take (&got, 0);
  if (!view_eq (&got, &VN, NULL))
    complain ("recovery after a finished plan changes the view", &got);
  check_staging_clean ("after a finished plan");

  for (unsigned at = 1; at <= total + 1; at++)
    {
      unsigned done;

      model = s0;
      env = env0;
      model_nlog = 0;
      model_arm (MF_CRASH, at);
      if (setjmp (model_crash_jmp) == 0)
	perform (r, &V0);
      done = out.args.done;
      model_arm (MF_NONE, 0);
      crashed = model;
      nlog_saved = model_nlog;
      /* Only [0, nlog_saved) is ever read back (model_nlog is reset
	 to it before each replay); copying the whole MLOG_MAX array
	 per subset was ~20KB of churn in the hottest loop. */
      memcpy (log_saved, model_log, nlog_saved * sizeof *log_saved);
      bool issued = log_renames_across (env0.staging.o.handle - 1);

      /* M1.  */
      model_translator_died ();
      mount ();
      view_take (&after_m1, 0);
      n_m1++;
      if (!label_holds (&after_m1, done))
	{
	  char what[96];
	  snprintf (what, sizeof what, "M1: translator dies before mutation "
		    "%u (%u steps done): wrong view", at, done);
	  complain (what, &after_m1);
	}
      check_staging_clean ("M1");
      if (txn_recover (&the_mut, &env, NULL))
	fail ("M1: a second recovery fails");
      view_take (&got, 0);
      if (!view_eq (&got, &after_m1, NULL))
	complain ("M1: a second recovery changes the view", &got);

      /* M1, and the recovery dies too.  */
      for (volatile unsigned rec = 1;; rec++)
	{
	  volatile bool finished = false;
	  model = crashed;
	  model_nlog = nlog_saved;
	  model_translator_died ();
	  model_arm (MF_CRASH, rec);
	  if (setjmp (model_crash_jmp) == 0)
	    {
	      mount ();
	      finished = true;
	    }
	  model_arm (MF_NONE, 0);
	  if (finished)
	    break;
	  model_translator_died ();
	  mount ();
	  view_take (&got, 0);
	  n_m1_recovery++;
	  if (!view_eq (&got, &after_m1, NULL))
	    complain ("M1: recovery interrupted and run again gives another "
		      "view", &got);
	  check_staging_clean ("M1, recovery twice");
	}

      /* M2, with a rename between two directories whole or missing,
	 then with each half of it kept or lost on its own.  Skipped
	 wholesale under --skip-m2: M1 and the injected-failure loops
	 still cover recovery correctness, M2 adds only the unsynced
	 subset enumeration. */
      if (sel_skip_m2)
	continue;
      for (int torn = 0; torn < 2; torn++)
	{
	  model_torn_renames = torn;
	  model = crashed;
	  model_nlog = nlog_saved;
	  memcpy (model_log, log_saved, nlog_saved * sizeof *log_saved);
	  unsigned loose = model_machine_died (&s0, 0);
	  if (loose > 14)
	    {
	      fail ("M2: %u unsynced name changes, too many to enumerate",
		    loose);
	      continue;
	    }
	  for (uint32_t drop = 0; drop < 1u << loose; drop++)
	    {
	      model = crashed;
	      model_nlog = nlog_saved;
	      memcpy (model_log, log_saved, nlog_saved * sizeof *log_saved);
	      model_machine_died (&s0, drop);
	      m2base = model;
	      if (at == total + 1)
		check_no_staging_alias (env0.staging.o.handle - 1, drop);
	      mount ();
	      view_take (&got, 0);
	      n_m2++;
	      if (!legal (&got, true) && !rename_torn (&got, r, issued))
		{
		  char what[96];
		  snprintf (what, sizeof what, "M2%s: machine dies before "
			    "mutation %u, lost set %#x of %u",
			    torn ? ", torn renames" : "", at, (unsigned) drop,
			    loose);
		  complain (what, &got);
		}
	      check_m2_recovery (r, &m2base, at, drop, issued);
	    }
	}
    }

  for (int from = 0; from < 2; from++)
    for (unsigned at = 1; at <= total; at++)
      {
	model = s0;
	env = env0;
	model_nlog = 0;
	model_arm (from ? MF_FAIL_FROM : MF_FAIL, at);
	perform (r, &V0);
	model_arm (MF_NONE, 0);
	n_fail++;
	view_take (&got, 0);
	if (!from)
	  {
	    bool ok = view_eq (&got, out.committed ? &VN : &V0, NULL);
	    /* One failure stops all writes exactly when it leaves the
	       guard standing.  */
	    if (env.failed != (out.run_err && out.args.guard_set))
	      fail ("mutation %u fails (%s), guard %s: writes %s", at,
		    strerror (out.run_err), out.args.guard_set ? "left"
		    : "not left", env.failed ? "stopped" : "go on");
	    if (!ok)
	      {
		char what[96];
		snprintf (what, sizeof what, "mutation %u fails (%s, "
			  "committed %d): wrong view at once", at,
			  strerror (out.run_err), out.committed);
		complain (what, &got);
	      }
	    if (out.run_err && out.committed)
	      {
		static struct model failed_at;
		static struct mop log_failed[MLOG_MAX];
		struct txn_env env_failed = env;
		unsigned nlog_failed = model_nlog;

		failed_at = model;
		memcpy (log_failed, model_log, sizeof log_failed);
		if (out.args.guard_set)
		  check_after_failure (r, &s0);
		/* Where writes go on, a record the failure left behind
		   must not meet slots that have moved on.  */
		for (int f = 0; f <= F_MAX; f++)
		  {
		    model = failed_at;
		    env = env_failed;
		    model_nlog = nlog_failed;
		    memcpy (model_log, log_failed, sizeof log_failed);
		    if (f < F_MAX && follow_up (r, f))
		      stale_guard_crash (&s0, "a step failed after the commit, "
					 "the user went on, the machine died: "
					 "the view changed");
		  }
	      }
	  }
	model_translator_died ();
	mount ();
	view_take (&got, 0);
	if (!legal (&got, false))
	  {
	    char what[96];
	    snprintf (what, sizeof what, "mutation %u%s fail%s: wrong view "
		      "after the next mount", at, from ? " and all later" : "",
		      from ? "" : "s");
	    complain (what, &got);
	  }
	check_staging_clean ("after a failed plan and a mount");
      }
}

/* A plan with a guard ends, or dies and is recovered; the user goes on;
   the machine dies before the work directory was ever synced again.
   If the unlink of the record was not made durable, the record is back
   and recovery applies it to slots that have moved on.  */
static void
check_stale_guard (const struct run *r)
{
  static struct model s0, base;
  static char ctx[160];
  struct txn_env env0;
  unsigned total;
  struct view v;
  bool guarded = false;

  snprintf (ctx, sizeof ctx, "stale guard after %s U=%d L=%d%s U2=%d L2=%d",
	    op_names[r->op], r->U, r->L, is_rename (r)
	    ? (r->same_dir ? " same-dir" : " cross-dir") : "", r->U2, r->L2);
  context = ctx;

  setup (r);
  s0 = model;
  env0 = env;
  view_take (&v, 0);
  model_arm (MF_NONE, 0);
  perform (r, &v);
  total = model_mutations ();
  for (unsigned i = 0; i < out.plan.nsteps; i++)
    guarded |= out.plan.steps[i].op == ST_GUARD_SET;
  if (!out.applicable || out.plan_err || out.run_err || !guarded)
    return;

  for (int f = 0; f < F_MAX; f++)
    {
      model = s0;
      env = env0;
      model_nlog = 0;
      perform (r, &v);
      if (follow_up (r, f))
	stale_guard_crash (&s0, "the plan ended, the user went on, the unlink "
			   "of the guard was lost: the view changed");

      /* The same after a recovery: its unlink of the record.  */
      for (volatile unsigned at = 1; at <= total; at++)
	{
	  model = s0;
	  env = env0;
	  model_nlog = 0;
	  model_arm (MF_CRASH, at);
	  if (setjmp (model_crash_jmp) == 0)
	    perform (r, &v);
	  model_arm (MF_NONE, 0);
	  model_translator_died ();
	  base = model;
	  /* What the dead translator wrote is on disk by now.  */
	  for (int i = 0; i < MOBJ_MAX; i++)
	    base.obj[i].data_durable = base.obj[i].attr_durable = true;
	  model = base;
	  model_nlog = 0;
	  mount ();
	  if (follow_up (r, f))
	    stale_guard_crash (&base, "the plan died and was recovered, the "
			       "user went on, the unlink of the guard was "
			       "lost: the view changed");
	}
    }
}

/* ---- small pieces ---- */

static void
test_guard_record (void)
{
  struct guard_slot in[2], back[2];
  char buf[2 * TXN_PATH_MAX];
  unsigned n = 0, flags = 0;

  context = "guard record";
  memset (in, 0, sizeof in);
  strcpy (in[0].path, "a/b c/\nd");
  strcpy (in[0].name, "na\nme");
  strcpy (in[1].path, "");
  strcpy (in[1].name, "x");
  size_t len = guard_encode (GUARD_RENAME | GUARD_SRC, in, buf, sizeof buf);
  if (len == 0 || guard_decode (buf, len, &flags, back, &n) || n != 2
      || flags != (GUARD_RENAME | GUARD_SRC) || strcmp (back[0].path, in[0].path) || strcmp (back[0].name, in[0].name)
      || strcmp (back[1].path, "") || strcmp (back[1].name, "x"))
    fail ("round trip");
  for (size_t cut = 0; cut < len; cut++)
    if (guard_decode (buf, cut, &flags, back, &n) == 0)
      fail ("a record cut at %zu bytes is accepted", cut);
  buf[len] = 'x';
  if (guard_decode (buf, len + 1, &flags, back, &n) == 0)
    fail ("trailing bytes are accepted");
  for (unsigned bad = 0; bad < 256; bad++)
    if (bad == 0 || bad > 7 || (!(bad & GUARD_RENAME) && (bad & GUARD_DST)))
      {
	buf[sizeof "ovlguard2\n" - 1] = bad;
	if (guard_decode (buf, len, &flags, back, &n) == 0)
	  fail ("the flags %#x are accepted", bad);
      }
  static const char *const bad[] = { "", ".", "..", "a/b", OVL_OPAQUE_NAME };
  for (unsigned i = 0; i < 5; i++)
    {
      strcpy (in[0].name, bad[i]);
      len = guard_encode (GUARD_SRC, in, buf, sizeof buf);
      if (len && guard_decode (buf, len, &flags, back, &n) == 0)
	fail ("the name '%s' is accepted", bad[i]);
    }

  static const char *const bad_path[] = { "..", "../x", "a/..", "a/../b", ".",
					  "a/./b", "/a", "a//b", "a/" };
  strcpy (in[0].name, "n");
  for (unsigned i = 0; i < sizeof bad_path / sizeof *bad_path; i++)
    {
      strcpy (in[0].path, bad_path[i]);
      len = guard_encode (GUARD_SRC, in, buf, sizeof buf);
      if (len && guard_decode (buf, len, &flags, back, &n) == 0)
	fail ("the path '%s' is accepted", bad_path[i]);
    }
  memset (in[0].path, 'x', OVL_NAME_MAX + 1);
  in[0].path[OVL_NAME_MAX + 1] = '\0';
  len = guard_encode (GUARD_SRC, in, buf, sizeof buf);
  if (len && guard_decode (buf, len, &flags, back, &n) == 0)
    fail ("a path component of %d bytes is accepted", OVL_NAME_MAX + 1);
  static const char *const good_path[] = { "", "a", "a/b", "...", "a/..b/c" };
  for (unsigned i = 0; i < sizeof good_path / sizeof *good_path; i++)
    {
      strcpy (in[0].path, good_path[i]);
      len = guard_encode (GUARD_SRC, in, buf, sizeof buf);
      if (!len || guard_decode (buf, len, &flags, back, &n))
	fail ("the path '%s' is refused", good_path[i]);
    }

  if (recover_decide (true, US_ABSENT, false) != GA_LINK_WHITEOUT
      || recover_decide (false, US_ABSENT, false) != GA_NOTHING
      || recover_decide (true, US_WHITEOUT, false) != GA_NOTHING
      || recover_decide (true, US_NONDIR, false) != GA_NOTHING
      || recover_decide (true, US_DIR, false) != GA_NOTHING
      || recover_decide (true, US_DIR_OPAQUE, false) != GA_NOTHING
      || recover_decide (true, US_NONDIR, true) != GA_UNLINK_HIDDEN
      || recover_decide (false, US_NONDIR, true) != GA_NOTHING
      || recover_decide (true, US_DIR, true) != GA_NOTHING
      || recover_decide (true, US_WHITEOUT, true) != GA_UNLINK_HIDDEN
      || recover_decide (true, US_WHITEOUT, false) != GA_NOTHING)
    fail ("recover_decide");
}

/* Quota walk regressions: a hard-linked object counts once, a
   ".wh.<dir>" directory marker is not descended into, and a huge
   block count saturates instead of wrapping under the limit. */
static void
test_quota_walk (void)
{
  uint64_t bytes = 0;
  int shared;

  context = "quota walk";
  model_reset (NLOWER);
  model_add (0, "p", 'd', 0);
  /* Two names for one upper file (a hard link), each with bytes. */
  shared = model_add (0, "p/a", 'f', 11);
  model.obj[shared].nbytes = 1000;
  {
    int dir = model_find (0, "p");
    struct mobj *d = &model.obj[dir];
    strcpy (d->ent[d->nent].name, "b");
    d->ent[d->nent++].obj = shared;
    model.obj[shared].nlink++;
  }
  /* A directory marker with a child: only the two directory entries
     themselves may count, never the child under the marker. */
  model_add (0, "p/.wh.dir", 'd', 0);
  model_add (0, "p/.wh.dir/child", 'f', 12);
  model.obj[model_find (0, "p/.wh.dir/child")].nbytes = 5000;
  model_add (0, "p/huge", 'f', 13);
  model.obj[model_find (0, "p/huge")].nbytes = 120;

  quota_walk_bytes (&(struct layer_obj) { model.root[0] + 1, 0 }, &bytes);
  /* p (0 bytes: model dirs carry no nbytes) + shared once (1000 ->
     2 blocks = 1024) + .wh.dir itself (0) + huge (120 -> 1 block =
     512).  The marker child (5000) and the second link of shared
     must not count. */
  if (bytes != 1024 + 512)
    fail ("quota walk counts %llu, want %llu (hardlink dedupe, "
	  "marker non-descent)", (unsigned long long) bytes,
	  (unsigned long long) (1024 + 512));

  /* An already-over tree refuses even zero growth (the walk total
     above is 1536 bytes > a 1 KiB limit). */
  {
    struct layer_obj r = { model.root[0] + 1, 0 };
    if (quota_check_growth (&r, 0, 1) != EDQUOT)
      fail ("quota growth accepts an already-over tree");
  }
}

static void
test_mount (void)
{
  struct txn_env second;
  const char *what = "";
  error_t err;

  context = "mount";
  model_reset (NLOWER);
  mount ();
  model_nlog = 0;
  err = txn_mount (&the_mut, &second,
		   &(struct layer_obj) { model.root[0] + 1, 0 },
		   &(struct layer_obj) { model.work + 1, 0 }, 8, NULL);
  if (err != EWOULDBLOCK)
    fail ("a second overlay on the same upper gives %s", strerror (err));

  /* The self-test states the primitive semantics the plans rely on;
     the model must agree with what was measured in the guest.  */
  err = txn_selftest (&the_mut, &env, &what);
  if (err)
    fail ("self-test: %s: %s", what, strerror (err));
  model_nlog = 0;
  check_staging_clean ("after the self-test");
  if (model.obj[model.root[0]].nent != 0)
    fail ("the self-test left something in upper");

  /* A stray file in the staging directory is not ours to delete.  */
  model_add (0, "p", 'd', 0);
  struct mobj *staging = &model.obj[env.staging.o.handle - 1];
  int stray = model_add (0, "p/stray", 'f', 5);
  strcpy (staging->ent[staging->nent].name, "stray");
  staging->ent[staging->nent++].obj = stray;
  if (txn_recover (&the_mut, &env, NULL) || staging->nent != 1)
    fail ("recovery removed a file it did not make");
}

static void
usage (const char *prog)
{
  fprintf (stderr, "usage: %s [--op NAME] [--U N] [--L N] [--U2 N] "
	   "[--L2 N] [--same-dir 0|1] [--skip-m2] [--skip-stale] "
	   "[--verbose|--quiet] [--list] [--timing]\n"
	   "ops: unlink rmdir create create-replace mkdir link "
	   "link-replace copyup copyup-nodata copyup-detached rename "
	   "rename-excl\n", prog);
}

int
main (int argc, char **argv)
{
  /* Parse selection first: a bad filter must fail before any test
     runs, not halfway through the matrix. */
  for (int i = 1; i < argc; i++)
    {
      const char *a = argv[i];
      if (!strcmp (a, "--skip-m2"))
	sel_skip_m2 = true;
      else if (!strcmp (a, "--skip-stale"))
	sel_skip_stale = true;
      else if (!strcmp (a, "--verbose"))
	sel_verbose = true;
      else if (!strcmp (a, "--quiet"))
	sel_verbose = false;
      else if (!strcmp (a, "--list"))
	sel_list = true;
      else if (!strcmp (a, "--timing"))
	sel_timing = true;
      else if (!strcmp (a, "--help") || !strcmp (a, "-h"))
	{ usage (argv[0]); return 0; }
      else if (!strcmp (a, "--op") && i + 1 < argc)
	sel_op = argv[++i];
      else if (!strcmp (a, "--U") && i + 1 < argc
	       && sel_match_int (argv[++i], &sel_U))
	;
      else if (!strcmp (a, "--L") && i + 1 < argc
	       && sel_match_int (argv[++i], &sel_L))
	;
      else if (!strcmp (a, "--U2") && i + 1 < argc
	       && sel_match_int (argv[++i], &sel_U2))
	;
      else if (!strcmp (a, "--L2") && i + 1 < argc
	       && sel_match_int (argv[++i], &sel_L2))
	;
      else if (!strcmp (a, "--same-dir") && i + 1 < argc
	       && sel_match_int (argv[++i], &sel_same)
	       && (sel_same == 0 || sel_same == 1))
	;
      else
	{ fprintf (stderr, "crash: bad argument '%s'\n", a);
	  usage (argv[0]); return 2; }
    }
  if (sel_op)
    {
      bool known = false;
      for (int op = 0; op < OP_MAX; op++)
	if (!strcmp (sel_op, op_names[op]))
	  known = true;
      if (!known)
	{ fprintf (stderr, "crash: unknown --op '%s'\n", sel_op);
	  usage (argv[0]); return 2; }
    }

  test_guard_record ();
  test_quota_walk ();
  test_mount ();

  /* --list: enumerate the selected matrix without running it, so a
     shard count or a single-run reproduction line is one command. */
  if (sel_list)
    {
      for (int op = 0; op < OP_RENAME; op++)
	for (int U = 0; U < U_MAX; U++)
	  for (int L = 0; L < L_MAX; L++)
	    {
	      struct run r = { .op = op, .U = U, .L = L };
	      if (run_selected (&r))
		printf ("%s %d %d - - -\n", op_names[op], U, L);
	    }
      for (int op = OP_RENAME; op < OP_MAX; op++)
	for (int same = 0; same < 2; same++)
	  for (int U = 0; U < U_MAX; U++)
	    for (int L = 0; L < L_MAX; L++)
	      for (int U2 = 0; U2 < U_MAX; U2++)
		for (int L2 = 0; L2 < L_MAX; L2++)
		  {
		    struct run r = { .op = op, .U = U, .L = L,
				     .U2 = U2, .L2 = L2,
				     .same_dir = same };
		    if (run_selected (&r))
		      printf ("%s %d %d %d %d %d\n", op_names[op], U, L,
			      same, U2, L2);
		  }
      return 0;
    }

  for (int op = 0; op < OP_RENAME; op++)
    {
      double t0 = now_s ();
      for (int U = 0; U < U_MAX; U++)
	for (int L = 0; L < L_MAX; L++)
	  {
	    struct run r = { .op = op, .U = U, .L = L };
	    if (run_selected (&r))
	      run_one (&r);
	  }
      if (sel_timing)
	fprintf (stderr, "timing: %s %.2fs runs=%lu m1=%lu m2=%lu "
		 "m2rec=%lu fail=%lu\n", op_names[op], now_s () - t0,
		 n_runs, n_m1, n_m2, n_m2_recovery, n_fail);
    }

  for (int op = OP_RENAME; op < OP_MAX; op++)
    {
      double t0 = now_s ();
      for (int same = 0; same < 2; same++)
	for (int U = 0; U < U_MAX; U++)
	  for (int L = 0; L < L_MAX; L++)
	    for (int U2 = 0; U2 < U_MAX; U2++)
	      for (int L2 = 0; L2 < L_MAX; L2++)
		{
		  struct run r = { .op = op, .U = U, .L = L, .U2 = U2,
				   .L2 = L2, .same_dir = same };
		  if (run_selected (&r))
		    run_one (&r);
		}
      if (sel_timing)
	fprintf (stderr, "timing: %s %.2fs runs=%lu m1=%lu m2=%lu "
		 "m2rec=%lu fail=%lu\n", op_names[op], now_s () - t0,
		 n_runs, n_m1, n_m2, n_m2_recovery, n_fail);
    }

  if (failures)
    {
      fprintf (stderr, "crash: %d failures\n", failures);
      return 1;
    }
  printf ("crash: %lu plans run; M1 %lu prefixes, %lu interrupted "
	  "recoveries; M2 %lu subsets, %lu subsets of an interrupted "
	  "recovery; %lu injected failures, %lu crashes after one that left "
	  "the guard; %lu crashes after a guarded plan and one more "
	  "operation: ok\n",
	  n_runs, n_m1, n_m1_recovery, n_m2, n_m2_recovery, n_fail,
	  n_after_fail, n_stale);
  return 0;
}
