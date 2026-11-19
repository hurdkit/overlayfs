/* copyup.h -- bringing an object into upper (stage 2).

   Copy-up is the only transition that readers and metadata calls
   trigger, so it has one entry point that every caller can use without
   knowing the state machine.  */

#ifndef OVL_COPYUP_H
#define OVL_COPYUP_H

#include "txn.h"

enum copyup_data { COPYUP_DATA, COPYUP_NO_DATA /* O_TRUNC */ };

/* Make sure NP has an upper object.  Idempotent: returns 0 at once if
   it has one.

   Locks: NP locked on entry and on return, and unlocked in between.
   The caller must not hold mut_lock and must re-read anything it knew
   about NP.  Special files opened for write are not copied (Linux C3);
   the caller does not call this for them.

   Phases for a regular file:
   1. Serialise.  Under cu_lock: if NP->cu_busy, wait and start again
      (the other thread's copy is ours too, Linux C20); else set it.
   2. Prepare, holding no lock: an unnamed file in the upper filesystem,
      the data, the attributes, file_sync.  This is the long part.
      Readers keep reading the lower file.  A cancelled RPC stops the
      copy with EINTR and the unnamed file disappears with its port.
   3. Publish, under mut_lock: re-check that NP is still F_LOWER; copy
      the parent chain up; lock NP and its parent; if NP is detached
      keep the copy unnamed, else link it with LINK_EXCL (EEXIST here
      means upper was changed underneath: ESTALE, and the lower file is
      still intact); sync the parent directory; node_adopt_upper.
   4. Clear cu_busy and wake the waiters.

   Symlinks, devices, fifos and sockets skip the data and take their
   type from a record set on the unnamed file before the link, the way
   glibc's mknod and symlink do it
   (glibc/sysdeps/mach/hurd/mknodat.c:96-108, symlinkat.c:53-66).

   What is copied: data, size, mode, uid, gid, author, atime, mtime,
   the passive translator record, the flag UF_NODUMP.  Not copied:
   ctime (it becomes the copy time, Linux T1); UF_IMMUTABLE and
   UF_APPEND (dropped with a log line, Linux C12 without xattrs).  */
error_t copyup_ensure (struct node *np, enum copyup_data data);

/* Make sure directory DIR and every ancestor has an upper directory.
   Caller holds mut_lock and no node lock.  Works top-down along
   DIR->parent, which mut_lock keeps stable; iterative, no recursion.
   Each directory is one plan: build in work/ with the lower
   directory's owner, mode and times, then rename into place with excl.
   Stopping after any directory leaves a valid tree: an empty upper
   directory with the lower one's attributes changes nothing in the
   merged view.  */
error_t copyup_ensure_dir (struct mut *m, struct node *dir);

#endif /* OVL_COPYUP_H */
