/* txn.h -- mutations as data (stage 2).

   Every operation that changes names in upper is written as a PLAN: a
   short array of primitive steps.  A pure planner (txn_plan.c) builds
   the plan from a SLOT, and one executor (txn_exec.c) runs it through
   layer.h.  The crash analysis in rationale.md is a reading of these
   plans, and the host test replays every prefix of every plan against
   the in-memory layer model.

   CRASH MODEL
   M1  The translator dies between two RPCs (bug, kill, fault hook).
       Upper holds exactly a prefix of the plan.  Every plan is safe
       under M1 and the host and guest tests prove it.
   M2  The machine dies.  Upper may hold any subset of the steps that
       were not synced.  Plans are written so that a missing step can
       resurrect a deleted lower name but cannot lose data: a step that
       destroys data never depends on an unsynced earlier step.  Copy-up
       syncs the copy and its directory before anything relies on it.

   THE VISIBLE RULE
   Each plan has exactly one COMMIT step.  Before it the merged view is
   the old one; from it on, the new one.  (One exception, the rename of
   a file whose name exists below: its two visible steps pass through
   "both names exist", see SV_BOTH_NAMES.)  Steps before the commit touch
   only objects with no name in upper (unnamed files, the work
   directory).  The four directory operations that have no atomic form
   on the Hurd (no RENAME_EXCHANGE, no RENAME_WHITEOUT; guest
   capabilities, section 3) open a WINDOW of one or two steps in which
   a slot is absent.  A window is always inside a GUARD.

   THE GUARD RECORD
   A file named guard in --workdir that lists at most two slots as
   (upper-relative directory path, name).  Meaning: "this slot must not
   be absent".  It is published by link, so it is never seen half
   written, and unlinked when the plan ends.  mut_lock makes plans
   serial, so one record is enough.
   Recovery at mount, before anything else: for each listed slot whose
   directory still exists and whose name is absent, link a whiteout
   there; then unlink the guard.  Idempotent.  It rolls a window back
   to the old view or forward to the new one, whichever has a whiteout
   at that slot, and both are one of the two legal views.  */

#ifndef OVL_TXN_H
#define OVL_TXN_H

#include "merge.h"
#include "node.h"

/* ---- Slot: everything known about one name in one directory ---- */

/* SLOT STATE TABLE
   upper slot      lower_positive   overlay shows       needs on removal
   US_ABSENT       no               nothing             -
   US_ABSENT       yes              the lower object    a whiteout
   US_WHITEOUT     any              nothing             -
   US_NONDIR       no               the upper object    plain unlink
   US_NONDIR       yes              the upper object    replace by whiteout
   US_DIR          no               upper directory     move out (rmdir)
   US_DIR          yes              merged directory    move out + whiteout
   US_DIR_OPAQUE   yes or no        upper directory     as US_DIR  */
enum upper_slot
{
  US_NO_UPPER_DIR,            /* the directory itself is not in upper yet */
  US_ABSENT, US_WHITEOUT, US_NONDIR, US_DIR, US_DIR_OPAQUE,
};

struct slot
{
  struct node *dir;           /* referenced; locked after slot_lock */
  const char *name;
  enum upper_slot upper;
  struct ovl_stat upper_st;   /* US_NONDIR, US_DIR* */
  /* A lower layer of DIR has NAME and nothing above it in the lower
     stack whites it out.  A probe error counts as yes, so the overlay
     never exposes a lower name it could not check (Linux R6).  */
  bool lower_positive;
  enum verdict_kind visible;  /* what the overlay shows now */
  bool visible_is_dir;
  struct node *child;         /* the live node for the name, referenced,
				 or NULL.  Found by key, not created.  */
};

/* Probe NAME in DIR and fill *S.  Caller holds mut_lock (M) and no node
   lock; the namespace cannot change underneath, so no lock is needed
   to read it.  Does not copy DIR up.  */
error_t slot_open (struct mut *m, struct node *dir, const char *name,
		   struct slot *s);
void slot_close (struct slot *s);

/* ---- Plan ---- */

enum step_op
{
  ST_MKFILE,                  /* tmp[a] = unnamed file in upper fs        */
  ST_MKDIR_WORK,              /* tmp[a] = work/#<nonce>-<n>, mode 0       */
  ST_COPY_DATA,               /* tmp[a] <- data of the lower object       */
  ST_SET_ATTRS,               /* owner, mode, times, author, type record  */
  ST_SET_OPAQUE,              /* link the marker into directory tmp[a]    */
  ST_SYNC,                    /* file_sync (obj, wait)                    */
  ST_LINK,                    /* layer_link (dir, name, obj, mode)        */
  ST_RENAME,                  /* layer_rename                             */
  ST_UNLINK,
  ST_RMDIR,
  ST_GUARD_SET,               /* publish the guard for slots a[, b]       */
  ST_GUARD_CLEAR,
  ST_RESTORE_TIMES,           /* put the parent's mtime back (Linux C17)  */
  ST_PURGE_WORK,              /* empty and remove a directory moved to work:
				 deletes only whiteouts and the marker    */
};

/* What a crash right after this step leaves, for the tests.  */
enum step_view
{
  SV_OLD,                     /* merged view unchanged */
  SV_WINDOW,                  /* a guarded slot is absent on disk */
  SV_BOTH_NAMES,              /* rename of a file only: source and target
				 both name the one upper inode */
  SV_NEW,                     /* merged view is the result */
};

/* Operands name things by role, not by port, so a plan is plain data
   that the host model can run.  */
enum step_ref
{
  R_NONE,
  R_SRC_DIR, R_DST_DIR,       /* upper directories of the slots */
  R_WORK,                     /* the staging directory */
  R_TMP0, R_TMP1,             /* objects made by this plan */
  R_WHITEOUT,                 /* the shared whiteout inode */
  R_SRC_OBJ,                  /* the upper object of the source node */
};

struct step
{
  enum step_op op;
  enum step_ref dir, obj, dir2;
  bool use_dst_name, use_dst_name2;   /* else the source slot's name */
  enum link_mode link_mode;
  bool excl;
  enum step_view after;
};

#define PLAN_MAX_STEPS 10

struct plan
{
  unsigned nsteps;
  unsigned commit;            /* index of the commit step */
  struct step steps[PLAN_MAX_STEPS];
};

/* Attributes for a new or copied object.  */
struct new_attrs
{
  uint32_t mode;              /* with the file type */
  uint32_t uid, gid, author;
  bool set_times;
  struct ovl_stat times;
  const char *type_argz;      /* symlink, device, fifo, socket or passive
				 record to set; NULL for a plain file */
  size_t type_argz_len;
};

/* ---- Planners (pure).  Each returns 0 or the errno the operation
   must fail with before any step runs. ---- */

/* The name in S is visible and is a non-directory.  */
error_t plan_unlink (const struct slot *s, struct plan *p);

/* The name is a directory whose merged view is empty (EMPTY was checked
   by the caller with a snapshot built under mut_lock).  */
error_t plan_rmdir (const struct slot *s, bool upper_dir_truly_empty,
		    struct plan *p);

/* Create a non-directory.  The slot is US_ABSENT with no lower, or
   US_WHITEOUT.  Also used for dir_link of a mkfile node and for hard
   links (the object is R_SRC_OBJ and no ST_MKFILE is planned).  */
error_t plan_create (const struct slot *s, bool have_object, struct plan *p);

error_t plan_mkdir (const struct slot *s, struct plan *p);

/* Copy a lower file or directory up into the slot it already occupies.
   WITH_DATA is false for O_TRUNC and for directories.  DETACHED plans
   an unnamed copy with no link step.  */
error_t plan_copyup (const struct slot *s, bool is_dir, bool with_data,
		     bool detached, struct plan *p);

/* SRC's object is in upper already (the caller copied it up).  Returns
   EXDEV for a directory that is D_LOWER or D_MERGED, EISDIR, ENOTDIR,
   ENOTEMPTY, EINVAL (into its own subtree is checked by the caller).  */
error_t plan_rename (const struct slot *src, const struct slot *dst,
		     bool src_is_dir, bool dst_dir_truly_empty, bool excl,
		     struct plan *p);

/* ---- Executor ---- */

struct txn_objs
{
  struct upper_obj *src_obj;         /* R_SRC_OBJ */
  const struct layer_obj *copy_from; /* ST_COPY_DATA source */
  const struct new_attrs *attrs;     /* ST_SET_ATTRS */
  struct upper_obj tmp[2];           /* out: R_TMP0, R_TMP1; the caller
					takes the one it published */
};

/* Run P.  Caller holds mut_lock and has locked the slot directories and
   the affected nodes with mut_lock_nodes.  Copies a US_NO_UPPER_DIR
   directory chain up first (copyup.h).  Stops at the first failing
   step and returns its error; what is on disk is then a crash prefix,
   which is safe by construction, and the guard, if set, is left for the
   next plan or the next mount to resolve (txn_run resolves a stale
   guard before it starts).  txn_run writes no node state.  *COMMITTED
   says whether the commit step succeeded.  The caller applies the node
   transition exactly when it did, also if a later step (a sync, a
   cleanup) failed and the error is returned to the client: memory must
   follow the disk.  */
error_t txn_run (struct mut *m, const struct plan *p, struct slot *src,
		 struct slot *dst, struct txn_objs *objs, bool *committed);

/* ---- Mount ---- */

/* What recovery does for one guarded slot.  Pure.  */
enum guard_action { GA_NOTHING, GA_LINK_WHITEOUT };
enum guard_action recover_decide (bool dir_exists, enum upper_slot slot);

/* In this order: take an exclusive, non-blocking file_lock on --workdir
   and keep it for the life of the mount (a second overlay on the same
   work directory fails with EBUSY, and a crash releases it); resolve
   the guard; wipe work/; run the self-test; create the shared whiteout
   and marker inodes.

   The wipe removes whiteouts, markers and directories that become
   empty.  It never removes anything else: a regular file in work/ was
   not put there by this design (file copies have no name until they
   are linked into upper), so it is left and logged.

   The self-test runs each primitive the plans use inside work/ and
   checks the result: unnamed file + link, link-replace over a file and
   over a 0:0 device, rename of a directory with excl, a 0:0 device
   that stats as one, rename of a directory over nothing.  If any
   fails the overlay mounts read-only and says which, at mount, not at
   the first rmdir (stricter than Linux E8).  */
error_t txn_mount (struct upper_obj *upper_root, struct upper_obj *workdir);

#endif /* OVL_TXN_H */
