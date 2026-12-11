/* copyup.h - Bringing an object into upper.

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

/* Copy-up is the only transition that opens and attribute calls
   trigger, so it has one entry point that every caller can use without
   knowing the state machine.  */

#ifndef OVL_COPYUP_H
#define OVL_COPYUP_H

#include "node.h"
#include "txn.h"

/* The mount's handles on upper and work.  Written by main.c before the
   server loop.  */
extern struct txn_env ovl_env;

/* EROFS unless the overlay takes writes now: it has an upper directory
   that passed the self-test, and no undo has failed.  */
error_t copyup_writable (void);

/* EDQUOT when growing the upper (or work) tree by ADD bytes would
   exceed its quota.  Re-walks the tree under the caller's
   mut_lock; see quota.c.  The *_upper/_work wrappers read the
   limits from ovl_config. */
error_t quota_grow_upper (uint64_t add_bytes);
error_t quota_grow_work (uint64_t add_bytes);

enum copyup_data { COPYUP_DATA, COPYUP_NO_DATA /* O_TRUNC */ };

/* Make sure NP has an upper object.  Idempotent: returns 0 at once if
   it has one.

   Locks: NP locked on entry and on return, and unlocked in between.
   The caller holds neither mut_lock nor another node lock, and must
   read again anything it knew about NP.

   A regular file, symlink, device, fifo or socket:
   1. Serialise.  Under cu_lock: if a copy-up of NP is running, wait and
      start again (the other thread's copy is ours too); else mark it.
   2. Prepare, holding no lock: an unnamed file in the upper filesystem,
      the data, the type record, the attributes, a sync.  This is the
      long part; readers keep reading the lower file.  A cancelled RPC
      stops the copy with EINTR.  An error, such as ENOSPC, drops the
      unnamed file, so no partial file ever has a name.
   3. Publish, under mut_lock: copy the parent chain up; lock NP and its
      parent; if NP lost its name meanwhile keep the copy unnamed, else
      link it with LINK_EXCL (EEXIST means upper was changed underneath:
      ESTALE, and the lower file is still intact); sync the parent;
      node_adopt_upper.
   4. Clear the mark and wake the waiters.

   What is copied: data, size, mode, owner, group, author, access and
   modification times, and the type or passive translator record.  The
   change time becomes the time of the copy.  A lower file with several
   links becomes a file of its own, with a new inode number.  */
error_t copyup_ensure (struct node *np, enum copyup_data data);

/* Make sure directory DIR and every ancestor has an upper directory.
   Caller holds mut_lock and no node lock.  Works top-down along the
   parent chain, which mut_lock keeps still; a loop, not a recursion.
   Each directory is one plan: built in the staging directory with the
   lower directory's attributes, synced, renamed into place with excl.
   Stopping after any directory leaves a valid tree: an empty upper
   directory with the lower one's attributes changes nothing in the
   merged view.  ENOENT if DIR or an ancestor was removed.  */
error_t copyup_ensure_dir (struct mut *m, struct node *dir);

#endif /* OVL_COPYUP_H */
