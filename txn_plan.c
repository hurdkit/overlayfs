/* txn_plan.c - The planners: one slot or two in, a step list out.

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

/* Pure: no RPC, no lock, no allocation.  The order of the steps in each
   plan is the crash analysis; DESIGN.md section E reads these lists.

   Two rules recur.

   A sync stands between a step whose loss would lose data or bring a
   deleted name back, and the step that relies on it.  Under a machine
   crash any unsynced name change may be missing while a later one
   survived.

   A guard is cleared only after every directory the window touched was
   synced, the staging directory included, so the guard cannot go while
   the window is still open on disk.

   A rename between the staging directory and upper is two directory
   writes, and a machine crash may keep either one alone.  With only the
   new name kept, the directory has both names, and the next mount would
   empty it through the one in the staging directory.  So the directory
   the name left is synced first, right after the rename, and the other
   one after it; once the first sync is done the directory has at most
   one name.  Inside that short window a guard tells recovery which
   directory of upper the name in the staging directory may belong to
   (txn_exec.c, guard_resolve).  */

#include "txn.h"

#include <stdlib.h>
#include <string.h>

/* Overflow now latches p->overflow instead of abort()ing the
   translator: planners check it (plan_mkdir et al. return
   ENOSPC) and the caller never runs a truncated plan.  add()
   still returns a scratch step past the end so planner code
   that fills fields unconditionally stays safe; the latched
   flag is what keeps the partial plan from executing. */
static struct step *
add (struct plan *p, enum step_op op, enum step_view after)
{
  if (p->nsteps >= PLAN_MAX_STEPS)
    {
      p->overflow = 1;
      memset (&p->steps[PLAN_MAX_STEPS - 1], 0,
	      sizeof p->steps[0]);
      p->steps[PLAN_MAX_STEPS - 1].op = op;
      p->steps[PLAN_MAX_STEPS - 1].after = after;
      return &p->steps[PLAN_MAX_STEPS - 1];
    }
  struct step *s = &p->steps[p->nsteps++];
  memset (s, 0, sizeof *s);
  s->op = op;
  s->after = after;
  return s;
}

static void
add_commit (struct plan *p)
{
  p->commit = p->nsteps - 1;
}

/* 0 if the plan fit, ENOSPC if it overflowed (see add). */
static error_t
plan_check (struct plan *p)
{
  return p->overflow ? ENOSPC : 0;
}

static void
add_link (struct plan *p, enum step_ref dir, enum step_name name,
	  enum step_ref obj, enum link_mode mode, enum step_view after)
{
  struct step *s = add (p, ST_LINK, after);
  s->dir = dir;
  s->name = name;
  s->obj = obj;
  s->link_mode = mode;
}

static void
add_rename (struct plan *p, enum step_ref dir, enum step_name name,
	    enum step_ref dir2, enum step_name name2, bool excl,
	    enum step_view after)
{
  struct step *s = add (p, ST_RENAME, after);
  s->dir = dir;
  s->name = name;
  s->dir2 = dir2;
  s->name2 = name2;
  s->excl = excl;
}

static void
add_dir_name (struct plan *p, enum step_op op, enum step_ref dir,
	      enum step_name name, enum step_view after)
{
  struct step *s = add (p, op, after);
  s->dir = dir;
  s->name = name;
}

static void
add_obj (struct plan *p, enum step_op op, enum step_ref obj,
	 enum step_view after)
{
  add (p, op, after)->obj = obj;
}

/* A marker-whiteout slot holds no entry at the name: the first step
   that mutates the slot must remove the ".wh.<name>" marker inside
   the same guard window, before anything is linked at the name, or
   the lower object resurrects.  DIR/NAME say which slot.  AFTER
   says what a crash right after this step leaves: SV_WINDOW when
   the unlink is still inside the window (recovery finishes it),
   SV_NEW when it runs after the commit. */
static void
add_marker_unlink (struct plan *p, enum step_ref dir, enum step_name name,
		   enum step_view after)
{
  add_dir_name (p, ST_UNLINK_MARKER, dir, name, after);
}

/* With a rename under way recovery may finish it, from the moment the
   record is published.  */
static void
add_guard (struct plan *p, unsigned flags)
{
  add (p, ST_GUARD_SET, flags & GUARD_RENAME ? SV_WINDOW : SV_OLD)->guard
    = flags;
}

static void
plan_init (struct plan *p)
{
  p->nsteps = 0;
  p->commit = 0;
  p->irreversible = PLAN_MAX_STEPS;
  p->overflow = 0;
}

error_t
plan_unlink (const struct slot *s, struct plan *p)
{
  plan_init (p);
  if (s->visible == V_NEGATIVE)
    {
      /* A whiteout over nothing below: removing the whiteout
	 entry itself changes no merged view (the name was absent
	 and stays absent), so allow it.  Layer clients nested
	 under us unlink their own whiteouts this way (txn cleanup
	 and recovery); answering ENOENT wedges them read-only.
	 A whiteout over a lower file still answers ENOENT, as
	 merged clients expect. */
      if (s->upper == US_WHITEOUT && !s->marker_whiteout
	  && !s->lower_positive && !s->lower_hidden)
	{
	  add_dir_name (p, ST_UNLINK, R_SRC_DIR, N_SRC, SV_NEW);
	  add_commit (p);
	  return plan_check (p);
	}
      return ENOENT;
    }
  if (s->visible == V_DIR)
    return EISDIR;

  if (s->upper == US_NONDIR && !s->lower_positive)
    add_dir_name (p, ST_UNLINK, R_SRC_DIR, N_SRC, SV_NEW);
  else
    /* The whiteout takes the place of the upper file in one directory
       rewrite, or fills an empty slot over the lower file.  */
    add_link (p, R_SRC_DIR, N_SRC, R_WHITEOUT,
	      s->upper == US_NONDIR ? LINK_REPLACE : LINK_EXCL, SV_NEW);
  add_commit (p);
  return plan_check (p);
}

error_t
plan_rmdir (const struct slot *s, struct plan *p)
{
  plan_init (p);
  if (s->visible == V_NEGATIVE)
    return ENOENT;
  if (s->visible == V_NONDIR)
    return ENOTDIR;
  if (!s->dir_empty)
    return ENOTEMPTY;

  if (s->upper == US_ABSENT)
    {
      add_link (p, R_SRC_DIR, N_SRC, R_WHITEOUT, LINK_EXCL, SV_NEW);
      add_commit (p);
    }
  else if (!s->lower_positive && s->upper_bare)
    {
      add_dir_name (p, ST_RMDIR, R_SRC_DIR, N_SRC, SV_NEW);
      add_commit (p);
    }
  else if (!s->lower_positive)
    {
      /* Only whiteouts and a marker are left inside.  Nothing below the
	 slot can show, so moving the directory out is the whole
	 removal.  */
      add_rename (p, R_SRC_DIR, N_SRC, R_STAGING, N_TMP1, true, SV_NEW);
      add_commit (p);
      add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_NEW);
      add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);
      add_dir_name (p, ST_PURGE_WORK, R_STAGING, N_TMP1, SV_NEW);
    }
  else
    {
      /* The directory is moved out whole: emptying it in place would
	 bring the lower names its whiteouts hide back one by one.  */
      add_guard (p, GUARD_SRC);
      add_rename (p, R_SRC_DIR, N_SRC, R_STAGING, N_TMP1, true, SV_WINDOW);
      add_link (p, R_SRC_DIR, N_SRC, R_WHITEOUT, LINK_EXCL, SV_NEW);
      add_commit (p);
      add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_NEW);
      add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);
      add (p, ST_GUARD_CLEAR, SV_NEW);
      add_dir_name (p, ST_PURGE_WORK, R_STAGING, N_TMP1, SV_NEW);
    }
  return plan_check (p);
}

error_t
plan_create (const struct slot *s, bool have_object, bool replace,
	     struct plan *p)
{
  enum step_ref obj = have_object ? R_SRC_OBJ : R_TMP0;

  plan_init (p);
  if (s->visible == V_DIR)
    return replace ? EISDIR : EEXIST;
  if (s->visible == V_NONDIR && !replace)
    return EEXIST;

  if (!have_object)
    {
      add (p, ST_MKFILE, SV_OLD);
      add_obj (p, ST_SET_ATTRS, R_TMP0, SV_OLD);
    }
  if (s->marker_whiteout)
    {
      /* Over a marker whiteout there is no entry at the name for
	 the link to replace, and the sibling marker would keep
	 hiding the new file.  Unlinking the marker alone would
	 resurrect the lower object, so the unlink and the link run
	 inside a guard (as mkdir over a whiteout does): a crash
	 between them leaves the slot absent under the record, and
	 recovery links the whiteout back.  The link is the commit.
	 Production converts the marker first, so this form is inert
	 there. */
      add_guard (p, GUARD_SRC);
      if (s->marker_hidden_file)
	{
	  /* The hidden file must go before the marker (above the
	     recovery problem in reverse: once the marker is gone
	     recovery cannot tell it from a landed new file).  The
	     whiteout link replaces it in one rewrite; the marker
	     unlink then leaves the slot absent only until the new
	     link, still under the record.  The replace cannot be
	     undone (the hidden file is gone), so it is the
	     irreversible step, as in plan_rename_file. */
	  add_link (p, R_SRC_DIR, N_SRC, R_WHITEOUT, LINK_REPLACE,
		    SV_WINDOW);
	  p->irreversible = p->nsteps - 1;
	  /* Sync the replacement before the marker goes: a machine
	     crash must not be able to keep the marker unlink and lose
	     the whiteout link alone, resurrecting the hidden file
	     under the guard (recovery would read it as a landed new
	     file). */
	  add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_WINDOW);
	  add_marker_unlink (p, R_SRC_DIR, N_SRC, SV_WINDOW);
	  add_dir_name (p, ST_UNLINK, R_SRC_DIR, N_SRC, SV_WINDOW);
	  add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_WINDOW);
	}
      else
	add_marker_unlink (p, R_SRC_DIR, N_SRC, SV_WINDOW);
      add_link (p, R_SRC_DIR, N_SRC, obj, LINK_EXCL, SV_NEW);
      add_commit (p);
      add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_NEW);
      add (p, ST_GUARD_CLEAR, SV_NEW);
      return plan_check (p);
    }
  /* Over a whiteout, or over the file being replaced, the new object
     takes the slot in one directory rewrite.  */
  add_link (p, R_SRC_DIR, N_SRC, obj,
	    s->upper == US_ABSENT ? LINK_EXCL : LINK_REPLACE, SV_NEW);
  add_commit (p);
  return plan_check (p);
}

error_t
plan_mkdir (const struct slot *s, struct plan *p)
{
  plan_init (p);
  if (s->visible != V_NEGATIVE)
    return EEXIST;

  add (p, ST_MKDIR_WORK, SV_OLD);
  add_obj (p, ST_SET_ATTRS, R_TMP0, SV_OLD);
  if (s->upper == US_ABSENT)
    {
      add_rename (p, R_STAGING, N_TMP0, R_SRC_DIR, N_SRC, true, SV_NEW);
      add_commit (p);
      add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);
      return 0;
    }

  /* Over a whiteout.  The directory is opaque, and that is durable,
     before it has a name in upper: what the whiteout hid stays hidden.
     A directory cannot be renamed over a whiteout, so the whiteout goes
     first, inside a guard.  A marker whiteout has no entry at the
     name to unlink: the marker goes instead, in the same window. */
  add_obj (p, ST_SET_OPAQUE, R_TMP0, SV_OLD);
  add_obj (p, ST_SYNC, R_TMP0, SV_OLD);
  add_guard (p, GUARD_SRC);
  if (s->marker_whiteout)
    {
      /* Hidden file first (see plan_create): replace it with the
	 whiteout (irreversible), unlink the marker, then unlink
	 the whiteout and rename over the empty slot, all inside
	 the guard window. */
      if (s->marker_hidden_file)
	{
	  add_link (p, R_SRC_DIR, N_SRC, R_WHITEOUT, LINK_REPLACE,
		    SV_WINDOW);
	  p->irreversible = p->nsteps - 1;
	  add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_WINDOW);
	}
      add_marker_unlink (p, R_SRC_DIR, N_SRC, SV_WINDOW);
      if (s->marker_hidden_file)
	{
	  add_dir_name (p, ST_UNLINK, R_SRC_DIR, N_SRC, SV_WINDOW);
	  add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_WINDOW);
	}
    }
  else
    add_dir_name (p, ST_UNLINK, R_SRC_DIR, N_SRC, SV_WINDOW);
  add_rename (p, R_STAGING, N_TMP0, R_SRC_DIR, N_SRC, true, SV_NEW);
  add_commit (p);
  add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);
  add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_NEW);
  add (p, ST_GUARD_CLEAR, SV_NEW);
  return plan_check (p);
}

error_t
plan_copyup (bool is_dir, bool with_data, bool detached, struct plan *p)
{
  plan_init (p);
  if (is_dir)
    {
      add (p, ST_MKDIR_WORK, SV_OLD);
      add_obj (p, ST_SET_ATTRS, R_TMP0, SV_OLD);
      add_obj (p, ST_SYNC, R_TMP0, SV_OLD);
      add_rename (p, R_STAGING, N_TMP0, R_SRC_DIR, N_SRC, true, SV_NEW);
      add_commit (p);
      add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);
      add_obj (p, ST_SET_TIMES, R_TMP0, SV_NEW);
    }
  else
    {
      add (p, ST_MKFILE, SV_OLD);
      if (with_data)
	add_obj (p, ST_COPY_DATA, R_TMP0, SV_OLD);
      add_obj (p, ST_SET_ATTRS, R_TMP0, SV_OLD);
      add_obj (p, ST_SYNC, R_TMP0, SV_OLD);
      if (detached)
	{
	  p->commit = p->nsteps;
	  return plan_check (p);
	}
      add_link (p, R_SRC_DIR, N_SRC, R_TMP0, LINK_EXCL, SV_NEW);
      add_commit (p);
    }
  /* The new name is synced so that an fsync of the copy, or of anything
     later made inside the directory, is enough to keep it.  */
  add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_NEW);
  add_dir_name (p, ST_RESTORE_TIMES, R_SRC_DIR, N_NONE, SV_NEW);
  return plan_check (p);
}

static error_t
plan_rename_file (const struct slot *src, const struct slot *dst,
		  struct plan *p)
{
  bool dst_empty_slot = dst->upper == US_ABSENT;

  if (dst->visible == V_DIR)
    return EISDIR;

  if (!src->lower_positive && !dst->marker_whiteout)
    {
      add_rename (p, R_SRC_DIR, N_SRC, R_DST_DIR, N_DST, dst_empty_slot,
		  SV_NEW);
      add_commit (p);
      return 0;
    }

  if (!src->lower_positive)
    {
      /* Plain rename (no source whiteout needed), but the target
	 marker would keep hiding the renamed file, and a rename
	 cannot land over the hidden same-layer file the marker may
	 cover.  Guarded form: replace any hidden file with the
	 whiteout, sync, unlink the marker and the whiteout, then
	 rename, all under the record.  Production converts the
	 marker first, so this form is inert there. */
      add_guard (p, GUARD_RENAME | GUARD_DST);
      if (dst->marker_hidden_file)
	{
	  add_link (p, R_DST_DIR, N_DST, R_WHITEOUT, LINK_REPLACE,
		    SV_WINDOW);
	  p->irreversible = p->nsteps - 1;
	  add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_WINDOW);
	}
      add_marker_unlink (p, R_DST_DIR, N_DST, SV_WINDOW);
      add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_WINDOW);
      if (dst->marker_hidden_file)
	{
	  add_dir_name (p, ST_UNLINK, R_DST_DIR, N_DST, SV_WINDOW);
	  add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_WINDOW);
	}
      add_rename (p, R_SRC_DIR, N_SRC, R_DST_DIR, N_DST, true, SV_NEW);
      add_commit (p);
      add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_NEW);
      add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_NEW);
      add (p, ST_GUARD_CLEAR, SV_NEW);
      return plan_check (p);
    }

  /* The source name exists below, so it needs a whiteout.  A rename
     would leave the slot empty and show the stale lower file.  Two
     links never do: first the target names the file too, then the
     whiteout takes the source name.  In between both names reach the
     data.  The guard says a rename is under way, so that a crash there
     ends in the new view and not with both names.  The first link is
     synced before the source name goes, or a machine crash could keep
     the whiteout and lose the only name of the file.  A marker
     whiteout at the target has no entry at the name: LINK_REPLACE
     lands the new name there, and the marker is unlinked in the
     same window or it would keep hiding the name just linked. */
  add_guard (p, GUARD_RENAME);
  add_link (p, R_DST_DIR, N_DST, R_SRC_OBJ,
	    dst_empty_slot ? LINK_EXCL : LINK_REPLACE, SV_WINDOW);
  if (!dst_empty_slot)
    p->irreversible = p->nsteps - 1;
  add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_WINDOW);
  if (dst->marker_whiteout)
    {
      /* Before the commit, still under the record: the target link
	 above already named the file (replacing any hidden same-layer
	 file), so unlinking the marker cannot resurrect the lower
	 target.  A crash here leaves the file under both names with
	 the marker gone, and recovery's both-names rule finishes the
	 rename.  After the commit instead, an interrupted recovery
	 could clear the marker and finish while a later crash still
	 held the pre-commit state, resurrecting the target. */
      add_marker_unlink (p, R_DST_DIR, N_DST, SV_WINDOW);
      add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_WINDOW);
    }
  add_link (p, R_SRC_DIR, N_SRC, R_WHITEOUT, LINK_REPLACE, SV_NEW);
  add_commit (p);
  add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_NEW);
  add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_NEW);
  add (p, ST_GUARD_CLEAR, SV_NEW);
  return plan_check (p);
}

static error_t
plan_rename_dir (const struct slot *src, const struct slot *dst,
		 struct plan *p)
{
  bool src_needs_whiteout = src->lower_positive;
  bool dst_is_dir = dst->upper == US_DIR || dst->upper == US_DIR_OPAQUE;
  /* The target slot must be emptied by a step of its own: a directory
     cannot be renamed over a whiteout, nor over a directory that still
     holds whiteouts.  */
  bool unlink_dst = dst->upper == US_WHITEOUT;
  /* An empty target directory could be replaced by the rename itself,
     but when a step that can fail follows, the undo must be able to put
     the target back.  */
  bool move_dst_out = dst_is_dir && (!dst->upper_bare || src_needs_whiteout);
  /* More than the one rename: a guard says a rename is under way, so
     that recovery finishes it whichever step the crash came after.  */
  bool guarded = src_needs_whiteout || unlink_dst || move_dst_out;
  unsigned guard = !guarded ? 0 : GUARD_RENAME
    | (src_needs_whiteout ? GUARD_SRC : 0)
    | ((unlink_dst || move_dst_out) && dst->lower_positive ? GUARD_DST : 0);

  /* In Linux's order: the kinds of the two names are compared before
     the overlay is asked, and it refuses a merged source before it
     looks into the target.  */
  if (dst->visible == V_NONDIR)
    return ENOTDIR;
  if (slot_dir_has_lower (src))
    return EXDEV;
  if (dst->visible == V_DIR && !dst->dir_empty)
    return ENOTEMPTY;

  /* Linux M6: a directory moved into a merged parent is made opaque,
     so that it cannot merge with a lower directory of its new name.
     The marker changes nothing where the directory is now, because an
     upper-only directory has nothing below it.  */
  if ((dst->lower_positive || dst->parent_merged)
      && src->upper != US_DIR_OPAQUE)
    {
      add_obj (p, ST_SET_OPAQUE, R_SRC_OBJ, SV_OLD);
      add_obj (p, ST_SYNC, R_SRC_OBJ, SV_OLD);
    }
  if (guard)
    add_guard (p, guard);

  if (unlink_dst && dst->marker_whiteout)
    {
      /* No visible entry at the name for the rename to refuse once
	 the hidden same-layer file is replaced by the whiteout and
	 the marker unlinked, all inside the guard window (see
	 plan_mkdir). */
      if (dst->marker_hidden_file)
	{
	  add_link (p, R_DST_DIR, N_DST, R_WHITEOUT, LINK_REPLACE,
		    SV_WINDOW);
	  p->irreversible = p->nsteps - 1;
	  add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_WINDOW);
	}
      add_marker_unlink (p, R_DST_DIR, N_DST, SV_WINDOW);
      add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_WINDOW);
      if (dst->marker_hidden_file)
	{
	  add_dir_name (p, ST_UNLINK, R_DST_DIR, N_DST, SV_WINDOW);
	  add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_WINDOW);
	}
    }
  else if (unlink_dst)
    add_dir_name (p, ST_UNLINK, R_DST_DIR, N_DST, SV_WINDOW);
  else if (move_dst_out)
    add_rename (p, R_DST_DIR, N_DST, R_STAGING, N_TMP1, true, SV_WINDOW);

  add_rename (p, R_SRC_DIR, N_SRC, R_DST_DIR, N_DST,
	      !(dst_is_dir && !move_dst_out),
	      src_needs_whiteout ? SV_WINDOW : SV_NEW);
  if (src_needs_whiteout)
    add_link (p, R_SRC_DIR, N_SRC, R_WHITEOUT, LINK_EXCL, SV_NEW);
  add_commit (p);

  if (guard)
    {
      add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_NEW);
      add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_NEW);
      if (move_dst_out)
	add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);
      add (p, ST_GUARD_CLEAR, SV_NEW);
    }
  if (move_dst_out)
    add_dir_name (p, ST_PURGE_WORK, R_STAGING, N_TMP1, SV_NEW);
  return plan_check (p);
}

error_t
plan_rename (const struct slot *src, const struct slot *dst, bool excl,
	     struct plan *p)
{
  plan_init (p);
  if (src->visible == V_NEGATIVE)
    return ENOENT;
  if (excl && dst->visible != V_NEGATIVE)
    return EEXIST;
  return src->visible == V_DIR
    ? plan_rename_dir (src, dst, p) : plan_rename_file (src, dst, p);
}

enum guard_action
recover_decide (bool dir_exists, enum upper_slot slot, bool marker_hidden)
{
  if (!dir_exists)
    return GA_NOTHING;
  if (slot == US_ABSENT)
    return GA_LINK_WHITEOUT;
  /* A hidden same-layer file under a marker: the slot probes as
     its upper file, but the guarded operation meant to clear it.
     Unlink then whiteout.  A chrdev whiteout beside the marker
     (a crashed conversion pair) probes US_WHITEOUT and needs the
     unlink too, or the exclusive link below fails EEXIST.
     Production conversion replaces the file with the whiteout in
     one link, so the file form never arises there. */
  if (marker_hidden && (slot == US_NONDIR || slot == US_WHITEOUT))
    return GA_UNLINK_HIDDEN;
  return GA_NOTHING;
}

/* ---- the guard record ----

   "ovlguard2\n", a flags byte, then per slot the path and the name,
   each as a 16-bit little-endian length and that many bytes.  */

static const char guard_magic[] = "ovlguard2\n";
#define GUARD_MAGIC_LEN (sizeof guard_magic - 1)
#define GUARD_FLAGS (GUARD_SRC | GUARD_DST | GUARD_RENAME)

static unsigned
guard_slots (unsigned flags)
{
  return flags & GUARD_RENAME ? 2 : 1;
}

static bool
put_string (char *buf, size_t size, size_t *pos, const char *s)
{
  size_t len = strlen (s);
  if (len > UINT16_MAX || size - *pos < len + 2)
    return false;
  buf[(*pos)++] = len & 0xff;
  buf[(*pos)++] = len >> 8;
  memcpy (buf + *pos, s, len);
  *pos += len;
  return true;
}

size_t
guard_encode (unsigned flags, const struct guard_slot *slots, char *buf,
	      size_t size)
{
  size_t pos = GUARD_MAGIC_LEN;

  if (size < pos + 1 || flags == 0 || (flags & ~GUARD_FLAGS))
    return 0;
  memcpy (buf, guard_magic, pos);
  buf[pos++] = flags;
  for (unsigned i = 0; i < guard_slots (flags); i++)
    if (!put_string (buf, size, &pos, slots[i].path)
	|| !put_string (buf, size, &pos, slots[i].name))
      return 0;
  return pos;
}

static bool
get_string (const char *buf, size_t len, size_t *pos, char *out, size_t max)
{
  if (len - *pos < 2)
    return false;
  size_t n = (unsigned char) buf[*pos] | (unsigned char) buf[*pos + 1] << 8;
  *pos += 2;
  if (n >= max || len - *pos < n || memchr (buf + *pos, '\0', n))
    return false;
  memcpy (out, buf + *pos, n);
  out[n] = '\0';
  *pos += n;
  return true;
}

/* A directory below the upper root as the shell records it: components
   separated by one '/', none of them empty, "." or "..".  Recovery
   walks it from the upper root, so it must not be able to leave.  */
static bool
guard_path_ok (const char *path)
{
  while (*path)
    {
      size_t len = strcspn (path, "/");
      if (len == 0 || len > OVL_NAME_MAX
	  || (path[0] == '.' && (len == 1 || (len == 2 && path[1] == '.'))))
	return false;
      path += len;
      if (*path == '/' && *++path == '\0')
	return false;
    }
  return true;
}

error_t
guard_decode (const char *buf, size_t len, unsigned *flags,
	      struct guard_slot *slots, unsigned *n)
{
  size_t pos = GUARD_MAGIC_LEN;

  if (len < pos + 1 || memcmp (buf, guard_magic, pos) != 0)
    return EIO;
  unsigned f = (unsigned char) buf[pos++];
  if (f == 0 || (f & ~GUARD_FLAGS)
      || (!(f & GUARD_RENAME) && (f & GUARD_DST)))
    return EIO;
  for (unsigned i = 0; i < guard_slots (f); i++)
    {
      if (!get_string (buf, len, &pos, slots[i].path, sizeof slots[i].path)
	  || !get_string (buf, len, &pos, slots[i].name,
			  sizeof slots[i].name))
	return EIO;
      size_t namelen = strlen (slots[i].name);
      if (!guard_path_ok (slots[i].path))
	return EIO;
      if (namelen == 0 || strchr (slots[i].name, '/')
	  || merge_name_reserved (slots[i].name, namelen)
	  || strcmp (slots[i].name, ".") == 0
	  || strcmp (slots[i].name, "..") == 0)
	return EIO;
    }
  if (pos != len)
    return EIO;
  *flags = f;
  *n = guard_slots (f);
  return 0;
}
