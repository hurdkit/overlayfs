/* txn.h - Mutations as data: slots, plans, the executor, recovery.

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

/* Every operation that changes names in upper is a PLAN: a short array
   of primitive steps.  A pure planner (txn_plan.c) builds the plan from
   one or two SLOTS, and one executor (txn_exec.c) runs it through
   layer.h.  Nothing here knows about nodes or libnetfs, so the host
   test (tests/crash.c) runs the same planners and the same executor
   against an in-memory layer (tests/layer_model.c), stops them at every
   layer mutation, runs recovery, and compares the merged view.

   CRASH MODELS
   M1  The translator dies between two RPCs.  Upper holds exactly a
       prefix of the plan.
   M2  The machine dies.  A name change survives only if its directory
       was synced afterwards; a file's data and attributes survive only
       if the file was synced afterwards.  Any subset of the unsynced
       changes may be missing.  A rename between two directories is
       taken both ways a filesystem may write it: as one change, whole
       or missing, durable once both directories were synced; and as
       two changes, the name entering one directory and leaving the
       other, each durable with its own directory (ext2fs writes each
       directory on its own).  With one of the two lost, the object has
       both names or no name.

       Where an operation is itself one rename in upper between two
       directories, that is also what a machine crash can leave of it:
       the overlay cannot be more durable than its upper filesystem's
       own rename.  Every other rename a plan makes is between upper
       and the staging directory, and there the plans and recovery
       keep to the old view or the new one (see STAGED DIRECTORIES).

   THE VISIBLE RULE
   Each step is labelled with the merged view a crash after it leaves
   (enum step_view).  Steps before the commit touch only objects with
   no name in upper: unnamed files and the staging directory.  The
   directory operations that have no atomic form on the Hurd (there is
   no RENAME_EXCHANGE and no RENAME_WHITEOUT) open a WINDOW in which a
   slot that must hide a lower name is absent.  A window is always
   inside a GUARD.

   THE GUARD RECORD
   A file named OVL_GUARD_NAME in --workdir that lists one or two slots
   as (path of the directory below the upper root, name), with flags
   that say what the plan is in the middle of:
     GUARD_SRC, GUARD_DST  that slot must not be absent: it hides a
			   lower name.
     GUARD_RENAME          the first slot is being renamed to the second.
   It is written to an unnamed file, synced, published by one link and
   the work directory synced, so it is never seen half written and is
   durable before the window opens.  It is unlinked when the plan ends,
   after the directories the plan changed were synced, and the work
   directory is synced again: a record that came back after a machine
   crash would be applied to slots that later operations have changed.
   mut_lock makes plans serial, so one record is enough.

   Recovery at mount reads the state that exists and applies these
   rules, in this order; then it unlinks the record.
     rename, both slots name one upper inode    link a whiteout over the
						first: the rename of a
						file is finished
     rename, first is a directory, second free  rename it: the rename of
						a directory is finished
     a slot that must not be absent is absent   link a whiteout there
   Each rule leaves a state in which it does nothing, so recovery can
   be interrupted and run again.  Every window therefore ends in the
   old view or the new one, never in between.

   STAGED DIRECTORIES
   A directory is published by a rename out of the staging directory
   and retired by a rename into it, and recovery empties and removes
   what it finds there.  A directory that a machine crash left with a
   name in the staging directory and one in upper would lose its
   whiteouts and its marker that way.  Two rules prevent it.  A plan
   syncs both directories of such a rename before it ends and before it
   purges, the one the name left first, so a finished plan leaves no
   directory with both names.  Inside a guard, recovery compares the
   directory in each guarded slot with what the staging directory
   holds; if one is the same directory, it applies the rules, keeps the
   record, wipes nothing, says so and sets env->failed.  No RPC takes
   one name off such a directory, so a filesystem check has to; the
   mount after it finishes the recovery.  Outside a guard there is no
   slot to compare with, so recovery looks at ".." of every directory in
   the staging directory: one whose ".." is another directory has a
   name there, and recovery wipes nothing, says so and sets env->failed.
   A directory with a second name whose ".." still names the staging
   directory cannot be told from a leftover and is removed; only the
   filesystem check before the mount prevents that.

   AFTER A FAILED STEP
   Before the commit, the executor undoes the renames, links and
   unlinks it made, newest first, and removes the guard.  One step
   cannot be undone, a link that replaced a file; a plan names it, and a
   step that fails after it is tried once more instead, as recovery
   would.  If that or an undo fails, the guard stays for the next mount
   and env->failed is set; the shell then refuses every write until the
   overlay is mounted again.  After the commit nothing is undone: the
   error is returned and *COMMITTED tells the shell to follow the disk.
   If the guard is still set then (a sync of the window failed, or the
   record could not be removed), it stays for the next mount and
   env->failed is set as well: the record stands for changes that may
   not be on disk, and the next plan with a guard would replace it.  */

#ifndef OVL_TXN_H
#define OVL_TXN_H

#include "layer.h"
#include "merge.h"

#include <stdatomic.h>

#define OVL_GUARD_NAME "guard"
#define OVL_STAGING_NAME "work"

/* ---- Slot: everything the layers say about one name in one directory ---- */

/* SLOT STATE TABLE
   upper slot      lower_positive   overlay shows       removal needs
   US_ABSENT       no               nothing             -
   US_ABSENT       yes              the lower object    a whiteout
   US_WHITEOUT     any              nothing             -
   US_NONDIR       no               the upper object    plain unlink
   US_NONDIR       yes              the upper object    replace by whiteout
   US_DIR          no               upper directory     rmdir, or move out
   US_DIR          yes              merged directory    move out + whiteout
   US_DIR_OPAQUE   yes or no        upper directory     as US_DIR

   A directory that has no upper directory yet has only US_ABSENT slots.
   The shell copies the directory chain up before it runs a plan.  */
enum upper_slot
{
  US_ABSENT, US_WHITEOUT, US_NONDIR, US_DIR, US_DIR_OPAQUE,
};

struct slot
{
  enum upper_slot upper;
  /* A lower layer of the directory has the name and nothing above it
     in the lower stack whites it out.  A probe error counts as yes, so
     the overlay never exposes a lower name it could not check.  */
  bool lower_positive;
  /* A lower layer holds a whiteout or OCI marker for the name (so
     the lower stack is negative by hiding, not by absence).  Only
     slot_probe sets this; plans that must tell "nothing below"
     from "hidden below" (plan_unlink's whiteout removal) read it. */
  bool lower_hidden;
  enum verdict_kind visible;  /* V_NEGATIVE, V_NONDIR or V_DIR */
  struct ovl_stat st;         /* of the visible object */

  /* The visible object: for V_NONDIR one object, for V_DIR its layer
     directories, top first.  Owned; slot_release drops them.  */
  unsigned nobjs;
  struct layer_obj *objs;
  bool top_is_upper;          /* objs[0] is in the upper layer */
  bool parent_merged;         /* the directory of the slot has lower
				 layers */

  /* Filled by the caller for a visible directory before plan_rmdir or
     plan_rename: the merged listing is empty, and the upper directory
     holds no entry at all (no whiteout, no marker).  */
  bool dir_empty, upper_bare;

  /* The US_WHITEOUT came from an OCI ".wh.<name>" marker in upper,
     not from a chrdev whiteout at NAME: upper holds no visible
     entry at NAME (a same-layer file hidden by the marker may
     still sit there; plans that clear the slot unlink it too,
     since a removed marker would resurrect it).  The first step
     mutating the slot unlinks the marker instead of acting at
     NAME (see ST_UNLINK_MARKER); mutate.c converts the marker to
     a chrdev whiteout before running a plan, so production plans
     never see this set and the step stays inert there. */
  bool marker_whiteout;
  /* Something occupies NAME in upper under the marker: a same-layer
     file, or the chrdev whiteout a crashed conversion left beside
     the marker.  Plans that clear the slot must replace it before
     unlinking the marker (see plan_create).  Production conversion
     links the whiteout over it with LINK_REPLACE. */
  bool marker_hidden_file;
};

/* Probe NAME in the directory made of LAYERS, top first.  HAVE_UPPER
   says LAYERS[0] is the upper directory.  The namespace must not change
   underneath (the caller holds mut_lock).  Fails only on a layer error
   that makes the visible object unknown.  */
error_t slot_probe (const struct layer_obj *layers, unsigned n,
		    bool have_upper, const char *name, struct slot *s);
void slot_release (struct slot *s);

/* A visible directory that a lower layer contributes to.  Such a
   directory cannot be renamed (EXDEV), as on Linux without
   redirect_dir.  */
static inline bool
slot_dir_has_lower (const struct slot *s)
{
  return s->visible == V_DIR && (!s->top_is_upper || s->nobjs > 1);
}

/* ---- Plan ---- */

enum step_op
{
  ST_MKFILE,                  /* tmp0 = unnamed file in the upper fs      */
  ST_MKDIR_WORK,              /* tmp0 = staging/<tmp0 name>               */
  ST_COPY_DATA,               /* tmp0 <- data of args->copy_from          */
  ST_SET_ATTRS,               /* type record, owner, mode, author, times  */
  ST_SET_OPAQUE,              /* link the marker into directory .obj      */
  ST_SYNC,                    /* layer_sync (.obj or .dir, wait)          */
  ST_LINK,                    /* layer_link (.dir, .name, .obj)           */
  ST_RENAME,                  /* layer_rename (.dir/.name -> .dir2/.name2) */
  ST_UNLINK,                  /* of a whiteout or of the visible file     */
  ST_RMDIR,
  ST_GUARD_SET,               /* publish the guard for .guard             */
  ST_GUARD_CLEAR,
  ST_RESTORE_TIMES,           /* put .dir's times back (Linux C17)        */
  ST_SET_TIMES,               /* the attrs' times again, on .obj: a
				 directory's own times change when it is
				 moved to another parent                  */
  ST_PURGE_WORK,              /* empty and remove staging/.name: deletes
				 only whiteouts and the marker            */
  ST_UNLINK_MARKER,           /* unlink ".wh.<name>" (N_SRC or N_DST) in
				 .dir: the marker-whiteout slot form */
};

/* The merged view a crash right after this step leaves, once the next
   mount has run recovery.  */
enum step_view
{
  SV_OLD,                     /* unchanged */
  SV_WINDOW,                  /* inside a guard: upper is in a state no
				 client may see for long, and recovery
				 makes it the old view or the new one */
  SV_NEW,                     /* the result */
};

/* Operands name things by role, not by port, so a plan is plain data.  */
enum step_ref
{
  R_NONE,
  R_SRC_DIR, R_DST_DIR,       /* upper directories of the slots */
  R_STAGING,                  /* workdir/work */
  R_TMP0,                     /* the object this plan made */
  R_WHITEOUT,                 /* the shared whiteout inode */
  R_SRC_OBJ,                  /* the upper object of the source */
};

enum step_name { N_NONE, N_SRC, N_DST, N_TMP0, N_TMP1 };

#define GUARD_SRC 1u          /* the source slot must not be absent */
#define GUARD_DST 2u          /* the target slot must not be absent */
#define GUARD_RENAME 4u       /* the source is being renamed to the target */

struct step
{
  enum step_op op;
  enum step_ref dir, obj, dir2;
  enum step_name name, name2;
  enum link_mode link_mode;   /* ST_LINK */
  bool excl;                  /* ST_RENAME */
  unsigned guard;             /* ST_GUARD_SET: GUARD_* flags */
  enum step_view after;
};

#define PLAN_MAX_STEPS 14

struct plan
{
  unsigned nsteps;
  /* Index of the commit step: from it on the operation has happened and
     is not undone.  Equal to nsteps for a plan that publishes nothing
     (the copy-up of an unlinked open file).  */
  unsigned commit;
  /* Index of the one step before the commit that cannot be undone (a
     link that replaced a file), or PLAN_MAX_STEPS.  */
  unsigned irreversible;
  /* Latched by add() on planner overflow (steps past
     PLAN_MAX_STEPS are dropped into a scratch slot): planners
     return ENOSPC and the executor never sees a truncated plan. */
  unsigned overflow;
  struct step steps[PLAN_MAX_STEPS];
};

/* ---- Planners (pure).  Each returns 0 or the errno the operation
   must fail with before any step runs. ---- */

error_t plan_unlink (const struct slot *s, struct plan *p);
/* S->dir_empty and S->upper_bare must be filled for a visible
   directory.  */
error_t plan_rmdir (const struct slot *s, struct plan *p);
/* Create a non-directory.  HAVE_OBJECT: the object exists (a hard link,
   or the dir_link of a dir_mkfile node) and is R_SRC_OBJ.  With
   REPLACE a visible non-directory is replaced (dir_link without excl);
   otherwise a visible name is EEXIST.  */
error_t plan_create (const struct slot *s, bool have_object, bool replace,
		     struct plan *p);
error_t plan_mkdir (const struct slot *s, struct plan *p);
/* Copy a lower object up into the slot it occupies.  WITH_DATA is false
   for O_TRUNC and for anything but a regular file.  DETACHED plans an
   unnamed copy with no link step.  The steps before P->commit name
   nothing and may run without mut_lock.  */
error_t plan_copyup (bool is_dir, bool with_data, bool detached,
		  struct plan *p);
/* SRC's object is in upper already if it is a non-directory (the shell
   copied it up).  DST->dir_empty and DST->upper_bare must be filled for
   a visible directory.  Renaming a name onto itself and into its own
   subtree are the shell's to refuse.  */
error_t plan_rename (const struct slot *src, const struct slot *dst,
		     bool excl, struct plan *p);

/* ---- Executor ---- */

/* The mount's handles on upper and work.  Written by txn_mount; after
   that `whiteout', `marker', `counter' and `failed' change only under
   mut_lock.  */
struct txn_env
{
  struct upper_obj upper_root;
  struct upper_obj work;      /* --workdir: holds the guard */
  struct upper_obj staging;   /* --workdir/work */
  /* One inode each, linked wherever a whiteout or an opaque marker is
     needed, and made anew when the filesystem refuses another link.  */
  struct upper_obj whiteout, marker;
  uint64_t nonce;             /* in staging names; differs per mount */
  atomic_uint counter;
  bool failed;                /* the guard was left for the next mount:
				 no more writes */
};

/* Attributes for a new or copied object.  */
struct new_attrs
{
  uint32_t mode;              /* permission bits */
  uint32_t uid, gid, author;
  bool set_times;
  int64_t atime_s, mtime_s;
  uint32_t atime_ns, mtime_ns;
  const char *type_argz;      /* symlink, device, fifo, socket or passive
				 record to set; NULL for a plain file */
  size_t type_argz_len;
};

#define TXN_PATH_MAX 4096

struct txn_args
{
  struct upper_obj *src_dir, *dst_dir;
  const char *src_name, *dst_name;
  /* The directories as paths below the upper root, components
     separated by '/', "" for the root.  Needed only by a plan with a
     guard.  */
  const char *src_path, *dst_path;
  struct upper_obj *src_obj;         /* R_SRC_OBJ */
  const struct layer_obj *copy_from; /* ST_COPY_DATA source and size */
  uint64_t copy_size;
  const struct new_attrs *attrs;     /* ST_SET_ATTRS */
  /* ST_RESTORE_TIMES: the directory's times before the plan.  */
  const struct ovl_stat *restore;

  /* Out.  The caller owns tmp0 once it is set and puts it.  */
  struct upper_obj tmp0;
  unsigned done;              /* steps completed */
  bool guard_set;
  char tmp_name[2][40];
};

/* Run steps FIRST up to END (exclusive) of P.  M may be NULL only for
   steps before P->commit of a plan_copyup plan, which change no name.
   Stops at the first failing step and returns its error, after the
   undo described at the top of this file.  A layer answer that means
   the slot is not what the planner saw (EEXIST, ENOENT, ENOTDIR,
   EISDIR, ENOTEMPTY) is returned as ESTALE.  *COMMITTED is set when the
   commit step has succeeded; the caller applies its node transitions
   exactly then.  */
error_t txn_run (struct mut *m, struct txn_env *env, const struct plan *p,
		 unsigned first, unsigned end, struct txn_args *args,
		 bool *committed);

/* Link the shared chrdev whiteout inode at DIR/NAME in upper.
   Used by mutate.c to convert an OCI ".wh.<name>" marker in upper
   to a real whiteout before planning over its slot.  Caller holds
   mut_lock (M carries the proof). */
error_t txn_link_whiteout (struct mut *m, struct txn_env *env,
			   struct upper_obj *dir, const char *name,
			   enum link_mode mode);

/* ---- Mount ---- */

/* What recovery does for one guarded slot.  Pure.  MARKER_HIDDEN
   says a same-layer file sits hidden under an OCI marker (or under
   a chrdev whiteout plus marker pair) at the slot: recovery must
   remove it before linking the whiteout, or the exclusive link
   fails and the hidden file resurrects. */
enum guard_action { GA_NOTHING, GA_LINK_WHITEOUT, GA_UNLINK_HIDDEN };
enum guard_action recover_decide (bool dir_exists, enum upper_slot slot,
				  bool marker_hidden);

/* The guard record.  Pure; the parser treats the bytes as hostile.
   FLAGS with GUARD_RENAME has two slots, source then target; without
   it one slot.  guard_decode accepts only what guard_encode writes for
   a slot inside upper: a path of components with no "." or ".." among
   them, and a name that is one component and not the marker's.  A
   record it refuses stops the mount, with a message.  */
struct guard_slot { char path[TXN_PATH_MAX]; char name[OVL_NAME_MAX + 1]; };
size_t guard_encode (unsigned flags, const struct guard_slot *slots,
		     char *buf, size_t size);
error_t guard_decode (const char *buf, size_t len, unsigned *flags,
		      struct guard_slot *slots, unsigned *n);

/* Resolve the guard by the rules at the top of this file, then wipe the
   staging directory; neither removes the record nor wipes when a
   guarded directory also has a name in the staging directory, and does
   not wipe when a directory there has another parent (STAGED
   DIRECTORIES); sets ENV->failed in both cases.  A directory rename that recovery cannot finish
   (the upper filesystem refuses it) falls back to the third rule: the
   target stays removed.  Idempotent: a
   crash anywhere inside it and a second run give the same result.  The
   wipe removes whiteouts, markers and directories that become empty.
   It never removes anything else: no plan puts a regular file there, so
   one is left and reported through LOG.  */
error_t txn_recover (struct mut *m, struct txn_env *env,
		     void (*log) (const char *msg, const char *name));

/* Check each primitive the plans rely on, inside the staging directory:
   an unnamed file takes the mode it was made with and can be linked; a
   link with LINK_EXCL refuses an existing name; LINK_REPLACE swaps out
   a file and a whiteout and refuses a directory; a 0:0 character device
   can be made and stats as one; a directory moves to another parent
   with excl and back, replaces an empty directory, and is refused over
   a whiteout.  Returns 0, or an error
   with *WHAT naming the primitive that failed.  Leaves nothing behind.  */
error_t txn_selftest (struct mut *m, struct txn_env *env, const char **what);

/* Prepare ENV for writes, in this order: lock the upper root and the
   work directory (EWOULDBLOCK: another overlay uses one of them); open
   or make the staging directory; make the shared whiteout; txn_recover;
   make the marker.  UPPER_ROOT and WORK are referenced, not consumed.  */
error_t txn_mount (struct mut *m, struct txn_env *env,
		   const struct layer_obj *upper_root,
		   const struct layer_obj *work, uint64_t nonce,
		   void (*log) (const char *msg, const char *name));

#endif /* OVL_TXN_H */
