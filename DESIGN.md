# overlayfs for the Hurd: design

This is the design the translator was built from, kept true to the code.
Both stages are implemented and were run in a Hurd guest: stage 1, the
read-only merged view, and stage 2, writes. The section
[Implementation reconciliation](#implementation-reconciliation) lists every
place where the code differs from the first sketch, and
[libnetfs defaults](#libnetfs-defaults) what each library default does here.

Headers: `overlayfs.h` (module map, lock order, what each libnetfs callback
holds), `layer.h`, `merge.h`, `ino.h`, `node.h`, `open.h`, `txn.h` (slots,
plans, the executor, recovery) and `copyup.h`. Paths
written `hurd/…` and `glibc/…` are in the Hurd and glibc source trees.
"Contracts", "caps" and "research" are three reports made before the design:
what libnetfs and glibc demand of a proxying translator, what the guest's
filesystems can store and do, and a requirement matrix read from the Linux
7.0 overlayfs driver. Their row names (L1, D5, E6, …) are the matrix rows.
Every claim below is code-read or taken from those measured reports unless
it says **guess**, **inference** or **measured**.

## Problem

The user wants Linux overlayfs behaviour on the Hurd: a writable upper
directory over read-only lower directories, mainly a writable view of a
squashfs image, and never losing data matters more than parity. Three facts
make the shape non-obvious. First, the Hurd gives the translator only two
atomic name operations, rename and link. `RENAME_EXCHANGE` and
`RENAME_WHITEOUT` do not exist (caps section 3), and Linux uses them for
every swap between a directory and a whiteout. Second, no xattr can be stored
(caps section 2), so nothing can be remembered on an upper inode: no origin,
no opaque flag. Third, libnetfs gives a proxy no node cache, no per-open hook
in the I/O callbacks, and no lock order (contracts sections 1, 2, 9), and the
two earlier translators here both shipped deadlocks for lack of a lock table
(`hurd-filesystem-design` skill, "Lock order, written as a table").

The design keeps the decisions made before it (libnetfs with one node per
file, whiteouts as character device 0:0, the opaque marker as an entry named
`.wh..wh..opq`, the overlay's own inode numbers, lookups in layers with
`O_NOTRANS`), with one narrowing (inode numbers of hard-linked lower files,
see question A) and three additions: a guard record in the work directory, a
mount-time self-test, and layer paths resolved before `netfs_startup`.

## Usage (caller's view)

What the user types:

```sh
# writable view of a squashfs image
settrans -a /mnt/img squashfs.static /srv/base.sqfs
settrans -a /mnt/rw overlayfs.static \
    --lowerdir=/mnt/img --upperdir=/var/ovl/upper --workdir=/var/ovl/work

# read-only stack, leftmost on top
settrans -a /mnt/ro overlayfs.static --lowerdir=/layers/top:/layers/base

fsysopts /mnt/rw          # prints the three options back
settrans -g /mnt/rw       # nothing to flush except what upper has not synced
```

At mount the translator prints one line per refusal and exits non-zero:
upper and work on different filesystems, one layer inside another, an
upper or work directory already locked by another overlay, and a work
directory whose guard record cannot be resolved. If the upper filesystem
fails the self-test it mounts read-only and says which primitive failed.

The three call sites that the types were derived from. They are the whole
vocabulary an implementer needs.

A lookup step (`lookup.c`, stage 1):

```c
/* dnp is locked.  name is one component. */
struct merge m;
merge_init (&m);
for (unsigned i = 0; i < node_nlayers (dnp); i++)      /* top layer first */
  {
    struct probe p;
    layer_probe (node_layer_dir (dnp, i), name, i + 1 < node_nlayers (dnp), &p);
    if (!merge_feed (&m, &p))
      break;                                            /* deeper layers cannot matter */
  }
if (m.kind == V_NEGATIVE) err = ENOENT;
else if (m.kind == V_ERROR) err = m.err;
else err = node_get (dnp, name, &m, &np, &stale);       /* referenced, not locked */
node_unlock (dnp);
if (!err) node_lock (np);
```

A mutation (`mutate.c`). Every mutator has this shape; `one_slot` is the
body of create, link, unlink, mkdir and rmdir:

```c
m = mut_enter (NULL);                                  /* libnetfs's lock on dir was dropped */
err = mslot_open (m, dir, name, &ms);                  /* probe the layers, find the child node */
if (!err) err = plan_unlink (&ms.s, &plan);            /* pure; ENOENT, EISDIR, ... */
if (!err) err = dir_modify (user, dir, &ms.s.st, ...); /* the caller against the overlay's view */
if (!err) err = copyup_ensure_dir (m, dir);
if (!err)
  {
    struct node *held[] = { dir, ms.child };
    mut_lock_nodes (m, held, 2);
    err = txn_run (m, &ovl_env, &plan, 0, plan.nsteps, &args, &committed);
    if (committed) child_gone (m, &ms);                /* memory follows the disk */
    mut_unlock_nodes (m, held, 2);
  }
mslot_close (&ms);
mut_exit (m, NULL);
```

A metadata call on a file that may still be in a lower layer (`io.c`):

```c
error_t
netfs_attempt_chmod (struct iouser *cred, struct node *np, mode_t mode)
{
  node_lock_adopt ();                                    /* libnetfs locked np */
  err = own_and_copy_up (cred, np, &up);                 /* fresh stat, owner, copyup_ensure */
  if (!err) { node_changed (np); err = layer_chmod (up, mode); }
  if (!err) err = node_refresh_stat (np);
  node_lock_disown ();
  return err;
}
```

## Shape

**Data first.** Four structures carry the design.

1. `struct probe` and `struct merge` (`merge.h`). One layer's answer about
   one name, and the pure machine that turns answers into a verdict. Lookup,
   the "is a lower name hidden here" test, and the emptiness test share it, so
   the merge rules exist once.
2. `struct netnode` (`node.h`). A five-state machine plus a `detached` flag,
   found by one of two keys. It holds layer references that never change
   after creation, except that the upper reference is set once at copy-up.
3. `struct slot` (`txn.h`). Everything the layers say about one name in one
   directory: what the upper slot holds, whether a lower layer has the name,
   what the overlay shows, and the layer objects of what it shows. It holds
   no node, so the host test can build one. `mutate.c` wraps it with the
   live child node. Every mutator starts by opening one or two slots.
4. `struct plan` (`txn.h`). A mutation as an array of at most fourteen
   primitive steps, each labelled with the view a crash after it leaves.

**Flow.** A read path is shell, then `node.c`, then `layer_hurd.c`. A write
path is shell, then a pure planner, then the executor, then `layer_hurd.c`.
No path crosses more than three files.

**Load-bearing decisions.**

- *The layers are the only truth for names.* There is no name cache. A
  lookup probes the layers every time and uses the cache only to map an
  object to its node. Nothing can go stale, and "a layer changed underneath"
  needs no code. The cost is RPCs per component (see tradeoffs).
- *One global mutation lock, and a rule that only its holder may hold two
  node locks.* The lock table has five rows. The rule is carried by a type:
  every name-changing function in `layer.h` takes a `struct mut *`, which
  only `mut_enter` makes, and `mut_enter` takes the node lock the caller
  holds and drops it. The holder never waits for one node lock while it
  holds another (`mut_lock_nodes`).
- *Mutations are data.* Planners are pure functions from a slot to a step
  list. The crash analysis below is a reading of those lists, and a host
  test replays every prefix of every plan against an in-memory layer, then
  runs recovery, then checks the merged view with the same `merge.c` the
  translator uses. Recovery reads the state that exists and applies one
  rule, so running it twice changes nothing.
- *A guard record replaces the atomic exchange the Hurd lacks.* The
  operations that must swap a directory and a whiteout, and every rename
  that takes more than one step, first write what they are in the middle of
  to the work directory. Recovery is three idempotent rules that read the
  state on disk; after a crash at any point the view is the old one or the
  new one.
- *Non-directories never need the work directory.* A file is built with no
  name (`dir_mkfile`) and published by `dir_link`. With `excl` off, libdiskfs
  `dir_link` swaps out an existing non-directory in the same step
  (`hurd/libdiskfs/dir-link.c:60-66, 120-133`). So "create over a whiteout"
  and "replace an upper file by a whiteout" are each one atomic RPC.
- *One narrow waist.* `layer.h` has no Mach type in it. `layer_hurd.c` is the
  only file that sends an RPC to a layer and it checks every reply. In stage
  2 `tests/layer_model.c` implements the same header in memory for the
  host crash matrix.

**Invariants encoded in types.** `struct upper_obj` wraps `struct layer_obj`;
every function that changes an object takes it, so writing to a lower layer
does not compile. `ovl_ino_t` is a branded struct, so a layer's inode number
cannot be reported as the overlay's. `struct mut *` is proof of the mutation
lock. `PR_ERROR` is a probe kind of its own, so a failed layer can never be
read as "absent".

**Where validation lives.** At `layer_hurd.c` (layer replies and dirents), at
`main.c` (options and layer relations), and at the top of each netfs entry
point (client names, flags, permissions against the overlay's own stat, the
Linux permission model). Nothing inside re-checks.

**What it does not do.** No redirect, index, metacopy, xino option, or
xattr whiteout. No crossing of active translators inside layers. Layer-RPC timeouts are opt-in (`--layer-timeout`).

An OCI `.wh.<name>` entry in any layer is a whiteout of `<name>`
by name alone (`merge_wh_target` in `merge.c`); the file behind it
is consumed and never shown, and the opaque marker
`.wh..wh..opq` remains the only reserved name.

**Interface depth.** The shell sees about a dozen functions:
`layer_probe`, `merge_feed`, `node_get`, `node_io`, `copyup_ensure`,
`mut_enter/exit`, `slot_probe`, one `plan_*` per operation, `txn_run`, and
five node transitions. Behind them sit the retry and reauthentication
protocol, hostile-reply checks, the cache revival race, inode numbering, the
copy-up phases, guard handling, and crash ordering. A mutator cannot order
its own RPCs wrongly, because it does not issue any.

## Answers to the open questions

### A. Node identity, the cache, inode numbers

A node has one of two keys (`node.h`, top comment).

- `KEY_UPPER`: the object's inode number in the upper filesystem. Hard links
  in upper share it, so two names give one node. Rename does not change it.
  All upper objects are on one filesystem, because every layer lookup is one
  component with `O_NOTRANS`, and `layer_hurd.c` rejects an object whose
  `st_dev` differs from its layer root's.
- `KEY_LOWER`: (parent node pointer, name), for an object that exists only
  in lower layers. This key cannot break, because such an object's path
  cannot change while mounted: a directory that exists in a lower layer
  cannot be renamed (`EXDEV`), and a file is copied up before it is renamed. Each name of a hard-linked lower file is its own node, as on
  Linux (research H3).

A node moves from `KEY_LOWER` to `KEY_UPPER` at copy-up, under `mut_lock`,
its own lock and the parent directory's lock, which is the lock lookups hold
while they probe and insert. The parent's lock is held from the link to the
rekey, so no lookup can see the new upper object before the node is rekeyed.
A file created through the overlay gets its node the same way, before the
directory is unlocked.

A dropped node is found again by repeating the lookup. Nodes hold nothing
that the layers do not, with one exception, the inode number of a copied-up
object.

A cached node whose key now leads to another object (another type, inode
number or generation) means a layer was changed underneath. The node leaves
the index, is marked `detached`, and keeps serving whoever holds it; the
lookup makes a new node. An upper directory found under a second (parent,
name) is `EIO`.

**Inode numbers.** `ino = (real_ino << S) | tag`, tag 0 for upper, `k` for
lower `k`, the top tag value for interned numbers; `S` is the bit count for
`nlower + 2` values. The layer is that of the topmost object of the name.
`ino_of` is the only producer and is called by stat, `io_identity` (through
`nn_stat.st_ino`, `hurd/libnetfs/io-identity.c:48`) and readdir, so the three
agree and readdir creates no nodes.

Copy-up would change the topmost object, so the **origin map** (`ino.c`)
records `upper real_ino -> previous ino` with the upper object's generation,
and `ino_of` consults it for tag 0. An entry goes when the upper object is
removed through the overlay, or when its number is seen with another
generation (the object was replaced behind the overlay's back).

| Structure | Cost | Grows with |
|---|---|---|
| origin map | 32 bytes per entry | objects copied up in this mount and still present |
| intern table | 16 bytes per entry, capped at 2^20, then `EOVERFLOW` | objects whose layer inode number needs more than `64 - S` bits. None on ext2fs, squashfs, tmpfs (caps section 5) |
| nodes | about 300 bytes plus one port per layer spanned | open objects, objects being walked, plus a ring of at most 256 retained directories |
| listing a directory | nothing kept after the open closes | |

Nothing grows with files merely listed or looked up.

**Hard-linked lower files.** A lower file with `st_nlink > 1` gets no origin
entry, so its `st_ino` changes at copy-up. There is no index feature, so after
copy-up the copy and the other lower names are different files. Linux changes
the number in this case (research H2, H3, I3). Keeping it would give two
different files one `(st_dev, st_ino)`, and archivers store the second as a
hard link to the first, which loses its data in the archive. For every other
object the number is stable while mounted, as decided. It is not stable
across a remount for copied-up objects, because the origin cannot be stored
(caps section 2). That is a listed difference from Linux.

### B. Node state machine

| kind | state | upper object | lower objects | meaning |
|---|---|---|---|---|
| non-dir | `F_LOWER` | no | 1 | only in a lower layer |
| non-dir | `F_UPPER` | yes | 0 | created in upper, or copied up |
| dir | `D_LOWER` | no | 1..n | only in lower layers |
| dir | `D_MERGED` | yes | 1..n | upper directory over lower ones |
| dir | `D_UPPER` | yes | 0 | upper only, or opaque |

Plus `detached` in any state: the node has no name left and is in no index.

| from | to | by | held across it |
|---|---|---|---|
| `F_LOWER` | `F_UPPER` | copy-up (`node_adopt_upper`) | `cu_busy` during the data copy with no lock; then `mut_lock`, node, parent directory from the link to the rekey |
| `D_LOWER` | `D_MERGED` | directory copy-up | `mut_lock`, node, parent |
| any | + `detached` | unlink, rmdir, rename over it | `mut_lock`, node, the directory of the slot |
| `F_UPPER` detached and `fresh` | `F_UPPER` | `dir_link` of a `dir_mkfile` node, or a create (`node_attach`) | `mut_lock`, node, directory |
| `F_LOWER` detached | `F_UPPER` detached | copy-up of an unlinked open file; the copy stays unnamed | `mut_lock`, node |
| `D_UPPER` | `D_UPPER` | rename: parent and name change | `mut_lock`, node, both parents |

There is no way back to a lower state, no `D_MERGED` to `D_UPPER` on a live
node, and no rename of `D_LOWER` or `D_MERGED`. A file that lost its last
name cannot get a new one (`ENOENT`, as Linux); only a `dir_mkfile` node,
which never had one, can. A file whose upper inode has another name left is
not detached by an unlink of one name.

Whiteout and opaque are not node states. They are states of a slot, the pair
(upper directory, name):

| upper slot | lower has the name | overlay shows | removal needs |
|---|---|---|---|
| absent | no | nothing | |
| absent | yes | the lower object | a whiteout |
| whiteout | either | nothing | |
| non-dir | no | the upper object | unlink |
| non-dir | yes | the upper object | replace by a whiteout |
| dir | no | upper directory | move out |
| dir | yes | merged directory | move out, then a whiteout |
| opaque dir | either | upper directory only | as dir |

### C. Lock order

| # | Lock | Protects | May be held when taking it | Rules |
|---|---|---|---|---|
| 1 | `mut_lock` (global) | names in upper and work, node state transitions, node parent and name, the guard | nothing | Taken only through `mut_enter`, which drops the caller's node lock first |
| 2 | node locks (`np->lock`) | `nn_stat`, the lazy io ports, layer state as I/O sees it, `detached`; for a directory, what its names resolve to | `mut_lock` | Without `mut_lock`: at most one, and never wait for another node lock. With `mut_lock`: several, a node before its ancestors, and never waiting for one while holding another |
| 3 | `cu_lock` | copy-up busy flags, condition variable | 1, 2 | Leaf. A waiter holds nothing else |
| 4 | `cache_lock` | both indexes, origin map, intern table, retain ring | 1, 2 | Leaf. No RPC inside |
| 5 | `open_lock` | per-open side table | 1, 2 | Leaf |

Each open also has a mutex (`open.h`) for its readdir snapshot and its
`io_map` port. It is taken with no node lock held, and a node lock may be
taken inside it.

Node-before-ancestor is libnetfs's own order: `netfs_release_peropen` locks
the node and then its shadow root, an ancestor
(`hurd/libnetfs/release-peropen.c:37-44`). `mut_lock_nodes` orders up to four
nodes the same way, by walking parent pointers, which `mut_lock` keeps
still: files first, then directories by the length of their parent chain,
then by address. No depth is stored, because a rename would make it wrong.
A shadow root that a rename moved out from above its node would break any
fixed order, so the holder also never waits while it holds a node lock: if
a lock is taken it lets go of all, waits for that one, and starts again.
`overlayfs.h` lists, for every libnetfs callback, what is locked on entry
and what the overlay takes.

- **Lookup** uses the procfs pattern (contracts section 2): probe and
  `node_get` under the directory's lock, unlock it, then lock the child.
  The overlay's own code never drops a reference with a node lock held,
  because the last drop locks the node dropped; that is why `node_retain`
  and the release of a stale node run between the unlock and the lock, and
  why transitions hand the references they replace to `mut_exit`.
- **`..`**: read `parent` under the child's lock, take a reference, unlock,
  lock the parent. The parent pointer is a node field, so no layer is asked
  and no second lock is needed. At the root, libnetfs's own rule is kept
  (`hurd/libnetfs/dir-lookup.c:122-173`).
- **Copy-up of `a/b/c`**: `copyup_ensure_dir` runs under `mut_lock`, reads
  the parent chain (stable under `mut_lock`), and copies top-down. Each
  directory is locked together with its parent. It is a loop, not a
  recursion.
- **Rename** needs no separate lock; `mut_lock` is the rename lock. The
  "into its own subtree" test walks the target's parent chain.
- **Hostile layers.** A lower directory reached twice (a hard-linked or
  self-containing directory) unrolls into distinct `KEY_LOWER` nodes, one per
  path, because the key contains the parent. Programs see the repeated
  `st_ino` and stop, and no lock is taken twice. An upper directory found
  under a second (parent, name) is `EIO` from `node_get`. So the node graph
  is a tree in both cases.
- **Cache revival.** The reference is taken under `cache_lock`, and
  `netfs_try_dropping_softrefs` re-checks the hard count under `cache_lock`
  before unhashing, the libdiskfs pattern (contracts finding 7). The order is
  node then cache in both lookup and drop, which is the inversion fakeroot has
  (`hurd/trans/fakeroot.c:436-469` against `162-170`) removed.
  `netfs_node_norefs` unlocks the node first, as fakeroot does
  (`hurd/trans/fakeroot.c:177-180`), then releases the parent reference.
  Dropping a parent may drop the grandparent; the chain is walked in a loop,
  so a deep tree in a layer cannot exhaust the stack.

### D. Per-open state

- **The port for an open** is the node's, not the open's. Read, write and
  attribute callbacks receive no peropen (`hurd/libnetfs/netfs.h:275-287`),
  and libnetfs has already checked the open's modes
  (`hurd/libnetfs/io-read.c:45`, `io-write.c:39`). The node keeps a base
  port with no access modes and opens `io_rd` and `io_rw` lazily.
- **Following copy-up** falls out: each call takes the node's current port,
  so every open reads the upper copy from its next call, with libnetfs's own
  file pointer (Linux F1, F2). No switching code exists.
- **`io_map` filter.** The override reopens the real object with exactly the
  open's `O_READ`/`O_WRITE` bits and forwards `io_map` on that port, so the
  layer hands out no more than the client may have (contracts finding 3).
  The write object goes only to an open with `O_WRITE`, and such an open
  has copied the file up.
  The port is cached per open with the node's `gen`; after a copy-up the next
  `io_map` reopens on the upper file. An older mapping stays on the lower
  file, as on Linux (F3).
- **Readdir snapshot.** Per open, built on the first request and rebuilt on
  each later request for entry 0 (Linux D5). It is built with no node lock
  held, from referenced copies of the layer handles, so a slow layer blocks
  only that call. rmdir and rename use the same builder for "is it empty". A reply holds at most 1 MiB of
  records; the client continues from the entry number it reached. Every directory goes
  through it, merged or not, so a hand-placed whiteout is hidden from both
  lookup and listing. Linux lists it in some unmerged directories (research
  D9); this is stricter. Snapshot memory is charged to one 256 MiB budget.
- **`O_TRUNC`.** `netfs_check_open_permissions` is the only callback that
  sees the client's open flags, so it copies a regular file up (with no
  data for `O_TRUNC`) and truncates one that is in upper already. glibc then
  sends `file_set_size (0)` on a port that may lack `O_WRITE`. The open that
  libnetfs makes next on the same thread gets a one-time grant for that
  call (`open_grant_truncate`); any other `file_set_size` on a port without
  `O_WRITE` is `EINVAL`. The grant waits on the thread, and libnetfs
  allocates before it makes the open. So that a grant whose open was never
  made cannot reach the open of a later request, `main.c` supplies
  `netfs_demuxer` (libnetfs's, plus one line) and every request starts
  with no grant (review finding A4).
- Per-open state is in a side table keyed by the peropen pointer, because
  `struct peropen` has no user field (`hurd/libnetfs/netfs.h:50-68`). It is
  created on first use and freed by `netfs_peropen_destroy_hook`.

### E. Crash ordering

The plans below are the step lists `txn_plan.c` builds. `tests/crash.c`
replays each of them against an in-memory layer for every state of the
slots, stops before every layer mutation, and checks the merged view after
the next mount. The crash models are in `txn.h`: M1, the translator dies
between two RPCs and upper holds a prefix of the plan; M2, the machine dies,
and a name change survives only if its directory was synced afterwards, a
file's data and attributes only if the file was.

M2 takes a rename between two directories both ways a filesystem may write
it, and the matrix runs both. As one change, whole or missing, durable once
both directories were synced: a filesystem with a journal. As two changes,
the name entering one directory and leaving the other, each durable with
its own directory: ext2fs writes each directory on its own, so a power loss
can leave the object under both names or under neither. The first stage 2
model had only the first form (review finding A2a).

"Safe" means: the merged view after the crash and the next mount is the old
view or the new view. There is one exception, and it is the upper
filesystem's: where the operation is itself one `dir_rename` in upper
between two directories (plan 7 with nothing below the source name, step 4
of plan 8), a torn rename leaves what it leaves on the bare filesystem. A
file can have both names, or neither: then the file is gone, with the
target as it was. A directory likewise. The overlay cannot be more durable
than its upper filesystem's own rename; a directory cannot be linked under
a second name first, so no order of steps would help a directory, and for a
file it would take the guarded plan below, with its syncs, on every rename
across directories. Every other rename a plan makes is between upper and the
staging directory, and those are safe in the strict sense (see "Staged
directories" below). An earlier draft allowed two third states for rename
(both names of a file; an empty target directory removed); the guard record
now says that a rename is under way, and recovery finishes it. `U_D` is
the upper directory of the parent `D`, `N` the name, `WH` the shared
whiteout inode, `S` the staging directory `workdir/work`.

Two rules shaped every list, and the matrix found both:

- A sync stands between a step whose loss would lose data or bring a
  deleted name back, and the step that relies on it.
- A guard is removed only after every directory the window touched was
  synced, the staging directory and a rename's source included.
- After a rename between upper and the staging directory, both directories
  are synced before the plan ends and before anything is purged, the one
  the name left first.

**Staged directories.** A directory is published by a rename out of `S`
and retired by a rename into it, and the mount wipes `S`: it deletes the
whiteouts and the marker inside each directory there and removes it. If a
power loss keeps only the new name of such a rename, one directory has a
name in `S` and one in upper, and the wipe would strip a live directory of
its whiteouts and its marker: deleted lower names would come back. Review
finding A2a showed that a directory copy-up left that open for as long as
`S` stayed unsynced. Two things close it. Every plan syncs both
directories of such a rename (third rule above), so a finished plan leaves
no directory with both names; the matrix checks that after every finished
plan, for every subset. Between the rename and those syncs a crash can
still leave both names. Where the directory holds something the wipe would
delete, the plan is inside a guard, and recovery compares the directory in
each guarded slot with the directories in `S` by inode number and
generation. If one is the same directory, recovery applies the three rules
(they only fill an absent slot), keeps the guard, wipes nothing, prints the
name, and the overlay is mounted read-only: no RPC takes one name off a
directory that has two, so a filesystem check must, and the mount after it
finishes the recovery.

Without a guard (a plain mkdir, a directory copy-up, the rmdir of a
directory that is only in upper) no record names the slot in upper, so
recovery cannot compare. It looks up `..` in every directory it finds in
`S` instead. If `..` is not `S`, the directory has a name somewhere else:
recovery prints the same message, wipes nothing, and the overlay is
mounted read-only. Review finding C1 **measured** what happened before:
the wipe sent `dir_rmdir` for that name, which is not a call to make on a
filesystem in that state, and the mount failed with `EIO`.

This check has a limit. A rename of a directory between two directories
writes three blocks: the new name, the old name, and the `..` inside the
directory. A power loss can keep any of them. If it keeps both names and
a `..` that names `S`, no RPC shows the overlay the second name. The wipe
then removes the directory by its name in `S`, and the name in upper is
left without a directory (**measured** on a crafted ext2 image: the name
shows as a broken entry and hides the lower directory of that name).
Such a directory holds no user data: it is new, or the empty copy of a
lower directory, or one that rmdir has just found empty. `e2fsck` run
before the mount removes the name in `S` and keeps the one in upper
(**measured** on the same image). So the rule is the one for any
filesystem that lost power in the middle of a rename: check it before it
is used, with or without an overlay. The overlay sees one of the two
states that are left if that is skipped, not both.

**The guard record** is a file `guard` in the work directory: one or two
slots, each the path of a directory below the upper root and a name, and
flags. `GUARD_SRC` and `GUARD_DST` say that slot must not be absent, because
it hides a lower name. `GUARD_RENAME` says the first slot is being renamed
to the second. It is written to an unnamed file, synced, linked, and the
work directory synced, before the first step of a window. Its removal is
an unlink and a sync of the work directory, by a plan, by an undo and by
recovery alike. Without that sync a power loss could bring the record of a
finished plan back, and the next mount would apply it to slots that later
operations had changed: after `mv a b` over a lower `a` and a later
`ln b a`, rule 1 below would have replaced the new link by a whiteout
(review finding A2b). Recovery reads
the state that exists and applies three rules in order, each of which
leaves a state in which it does nothing:

The record is read as hostile bytes. Recovery walks each path from the
upper root one component at a time, and the decoder refuses a path with an
empty component, `.` or `..`, and a name that is not one component, so no
record can name a slot outside upper; `layer_hurd.c` would refuse to send
such a component as well. A record that does not decode stops the mount
with a message that names it: recovery does not guess, and a mount without
recovery could show deleted names. The most a well-formed record can do is
what the three rules say, to the slots it names: a whiteout in an absent
slot, a whiteout in place of the first of two links to one file, a
directory moved to a free name.

1. rename, and both slots name one upper inode: link a whiteout over the
   first. The rename of a file is finished.
2. rename, the first slot is a directory and the second is free: rename it.
   The rename of a directory is finished.
3. a slot that must not be absent is absent: link a whiteout there.

**1. Copy-up of a file.** The parent chain is in upper already (plan 2).
Steps 1 to 4 run with no lock held.

1. `dir_mkfile`: an unnamed file. Crash: no name exists. Old view.
2. Copy the data, skipping blocks of zeros; only the bytes a truncation
   keeps. Old view.
3. Set the type record, owner, mode, author, times. Old view.
4. `file_sync` the copy. Old view.
5. `dir_link (U_D, N, excl)`. **Commit.** The copy is complete and synced,
   so the view is the same with or without it. `EEXIST` means upper was
   changed underneath: `ESTALE`, lower intact.
6. `file_sync (U_D)`. Before it, M2 may lose the link and show the lower
   file again; nothing was written to the copy yet, because the open that
   asked for it has not returned. After it, an `fsync` of the file is
   enough to keep the user's writes.
7. Put `U_D`'s times back (Linux C17). Cosmetic.

Worst M2 state: the old view. A failed or cancelled copy drops the unnamed
file; there is never a partial file under a name. A file that was unlinked
while open gets steps 1 to 4 only and stays unnamed.

**2. Copy-up of a directory chain** `a/b/c`, top-down, each directory:

1. `mkdir S/#k`, mode 0. Left in `S` by a crash and wiped at mount.
2. Set the lower directory's record, owner, mode, author, times.
3. `file_sync (S/#k)`: the attributes are on disk before the name.
4. `dir_rename (S/#k -> U_parent/name, excl)`. **Commit.** An empty upper
   directory with the lower one's attributes merges to the same view.
5. `file_sync (S)`: the directory has left `S` on disk before anything is
   put into it.
6. Set the directory's times again: moving it changed them.
7. `file_sync (U_parent)`, then put `U_parent`'s times back.

Worst M2 state: the old view. A crash between two directories leaves a
shorter chain; the next copy-up continues.

**3. Unlink.**

- Upper file, nothing below: `dir_unlink (U_D, N)`.
- Lower file only: `dir_link (U_D, N, WH, excl)`.
- Upper file over a lower name: `dir_link (U_D, N, WH, replace)`. The
  file and the whiteout swap in one directory rewrite.

One step, the commit. Worst M2 state: the old view (the unlink is lost).

**4. rmdir.** The merged listing was checked empty under `mut_lock`, by
the walk that builds a listing, stopped at the first visible entry
(`open_dir_empty`): a directory that is not empty costs its whiteouts and
one more entry, not its size.

- Lower directory only: `dir_link (U_D, N, WH, excl)`.
- Upper directory with no entry and nothing below: `dir_rmdir`.
- Upper directory that holds only whiteouts or the marker, nothing below:
  `dir_rename (U_D/N -> S/#k)`, the commit, `file_sync (U_D)`,
  `file_sync (S)`, then purge `S/#k`.
- Upper directory over a lower name (a merged directory, or an opaque one):

  1. Publish the guard `{(path of D, N)}` (written, synced, linked, `work`
     synced). Old view.
  2. `dir_rename (U_D/N -> S/#k, excl)`. **Window**: the slot is absent.
     Recovery links a whiteout: new view.
  3. `dir_link (U_D, N, WH, excl)`. **Commit.**
  4. `file_sync (U_D)`, `file_sync (S)`.
  5. Remove the guard.
  6. Purge `S/#k`: delete its whiteouts and marker, then `rmdir`.

  Moving the directory out whole matters: deleting its whiteouts in place
  would bring lower names back one at a time.

Worst M2 state: the old view or the new view. The guard is on disk before
the window opens and is removed only when the window is closed on disk.

**5. Create a non-directory** (also `dir_link` of a `dir_mkfile` node, and
a hard link, which skip steps 1 and 2).

1. `dir_mkfile` in `S`. Old view.
2. Set the caller's ids, the mode, the author. Old view.
3. `dir_link (U_D, N)`: `excl` into a free slot, `replace` over a whiteout
   or over the file being replaced. **Commit.**

Worst M2 state: the old view, or the new file with attributes the crash
left undefined (nothing was in it yet).

**6. mkdir.** In a free slot: `mkdir S/#k`, attributes,
`dir_rename (S/#k -> U_D/N, excl)`, `file_sync (S)`. Over a whiteout:

1. `mkdir S/#k`; attributes.
2. Link the opaque marker inside `S/#k`; `file_sync (S/#k)`. The directory
   is opaque on disk before it has a name in upper.
3. Publish the guard `{(path of D, N)}`.
4. `dir_unlink (U_D, N)`, the whiteout. **Window.** Recovery links a
   whiteout back: old view.
5. `dir_rename (S/#k -> U_D/N, excl)`. **Commit.** An empty opaque
   directory: what the whiteout hid stays hidden.
6. `file_sync (S)`, `file_sync (U_D)`; remove the guard.

Worst M2 state: the old view or the new view.

**7. Rename of a non-directory** (`D1/a` to `D2/b`). The file is copied up
first by plan 1, outside `mut_lock`, once every check of the rename has
passed (question I).

- Nothing below the source name: one `dir_rename`, `excl` when the target
  slot is free. Between two directories this is the rename a power loss
  can tear (see the exception above).
- The source name exists below, so it needs a whiteout. A rename would
  leave the slot empty and show the stale lower file; two links never do:

  1. Publish the guard `rename (D1, a) -> (D2, b)`.
  2. `dir_link (U_D2, b, the file)`, `excl` or `replace`. `a` and `b` both
     name the one upper inode. Recovery rule 1 finishes from here: new view.
  3. `file_sync (U_D2)`. Without it M2 could keep step 4 and lose step 2:
     a whiteout at `a` and no name for the file.
  4. `dir_link (U_D1, a, WH, replace)`. **Commit.** New view.
  5. `file_sync (U_D1)`; remove the guard.

  If step 2 replaced a file it cannot be undone, so a failure of step 4 is
  tried once more; if that fails too the guard stays and the overlay stops
  taking writes until the next mount finishes the rename.

Worst M2 state: the old view or the new view; for the one `dir_rename`
between two directories, also both names, or the file gone.

**8. Rename of a directory.** The source must be upper-only or opaque
(`EXDEV` otherwise). In order, each step only if it applies:

1. Link the marker into the source and sync it, when the target's parent
   is merged or the target name exists below (Linux M6).
2. Publish the guard, when the plan has more steps than the one rename:
   `rename`, plus "the source slot must not be absent" if the source name
   exists below, plus the same for the target slot if it is emptied over a
   lower name.
3. Empty the target slot: `dir_unlink` a whiteout, or
   `dir_rename (U_D2/b -> S/#k)` an upper directory that holds whiteouts,
   or that an undo may have to put back.
4. `dir_rename (U_D1/a -> U_D2/b)`.
5. `dir_link (U_D1, a, WH, excl)` if the source name exists below. The
   last of 4 and 5 is the **commit**.
6. `file_sync` of both parents and, if step 3 moved a directory, of `S`;
   remove the guard.
7. Purge `S/#k`.

A crash after step 2 or 3 finds the source in place and the target free or
unchanged: recovery rule 2 moves the directory if the target is free, rule
3 covers the source name. Worst M2 state: the old view or the new view. If
the upper filesystem refuses the rename during recovery, rule 3 still
leaves no slot bare: the target stays removed and the source in place.
If step 4 is between two directories and is torn, the directory has both
names, or neither: then it is gone with what it held, and rule 3 covers
the source name.

**After a failed step.** Before the commit the executor undoes its renames,
links and whiteout unlinks, newest first, and removes the guard; the client
gets the error and the old view. If an undo fails it leaves the guard for the
next mount and refuses every write until then (`EROFS`). After the commit
nothing is undone; the error is returned and the nodes follow the disk. If
the guard is still set at that point, because a sync of the window failed
or the record could not be removed, it stays and the overlay refuses every
write until the next mount, too: the record stands for changes that may not
be on disk, and the next plan with a guard would have replaced it (review
finding A3). A
layer answer that means the slot is not what the planner saw (`EEXIST`,
`ENOENT`, `ENOTDIR`, `EISDIR`, `ENOTEMPTY`) is `ESTALE`.

**The work directory** holds `work/` (staging: directories being built,
directories moved out, nothing else) and `guard`. At mount, in order
(`txn_mount`): lock the upper root and the work directory with a
non-blocking exclusive `file_lock` held for the life of the mount; open or
make `work/`; make and sync the shared whiteout; resolve the guard by the three
rules above, syncing each change before the guard is unlinked; wipe `work/`
(neither the unlink nor the wipe if a guarded directory also has a name in
`work/`, and no wipe if a directory in `work/` has another parent: see
"Staged directories"); make and sync the marker. Then `txn_selftest` runs the primitives inside
`work/`. The wipe removes only whiteouts, markers and directories that
become empty. A regular file in `work/` cannot be ours, so it is left and
logged. Linux deletes everything there (research E10); this is stricter
because a mistake there deletes user data. Recovery is idempotent: the
matrix interrupts it at each of its own mutations, under both crash models,
and runs it again.

### F. Misbehaving layers

| Case | Behaviour |
|---|---|
| A layer changed underneath | No name cache, so lookups show the current layers. A node keeps its ports. A cached node whose key now leads to another object is detached and replaced (question A). A cached directory keeps the list of layers it was made with, so a directory that appears in another layer later is not merged in until the node is dropped. A plan step that finds the slot different from what `slot_probe` saw fails: `excl` steps with `EEXIST`, reported as `ESTALE` (Linux U4), and `LINK_REPLACE` is used only right after a probe showed a whiteout or a file there. Result: undefined view, no crash, no overwrite of a name the overlay did not just check. |
| A layer RPC fails | `layer_hurd.c` turns every error that is not a Hurd errno into `EIO`. A dead layer therefore gives `EIO` and no hang (**measured**: the squashfs translator under a lower was killed during reads). In a lookup, `PR_ERROR` fails the lookup and never falls through to a deeper layer. In "does lower have the name", an error counts as yes, so a whiteout is made. In a plan, the executor stops; disk holds a crash prefix; memory is changed only if the commit step succeeded. |
| A layer RPC blocks | With `--layer-timeout=SECONDS` (default 0 = unbounded): each MIG call into a layer is bracketed by a per-thread deadline; a watchdog sends `interrupt_operation` to the layer server past the bound, the serving thread is cancelled server-side, and the call fails `ETIMEDOUT`. Best-effort: a server that cannot dispatch the interrupt while wedged stays wedged (measured against a libnetfs test translator). Without the bound it blocks under one node lock, or under `mut_lock` for a mutation, which then stalls every mutation. Reads and writes of other open files continue. The client's interrupt cancels the RPC. No leaf lock is ever held across an RPC. |
| Whiteout in the lowest layer | Lookup is negative, readdir hides it. |
| Opaque marker in a lower layer | Stops the merge below that layer; the marker is hidden. |
| Upper and lower overlap | Refused at mount: `layer_ancestry` walks `..` from each root once, and `main.c` compares identities for every pair of upper, work and lowers (Linux E5, E7). |
| Upper or work inside the mount point | Refused. The check needs the node under the mount point, which only `netfs_startup` returns, so `settrans` has been answered when the translator prints the refusal and exits; nothing was served. |
| Lower inside the mount point, or the mount point itself | Works. `main.c` resolves every layer path before `netfs_startup`, so the path reaches the directory under the mount point (caps section 8), not this translator. **Guess:** with a passive translator record, a layer path through the mount point blocks the first lookup. |
| A lower that is another overlay | It is a filesystem like any other. Its inode numbers already carry its own tag in the low bits; ours shifts them by `S` again, which is why the tag is not a fixed top byte. Its whiteouts are invisible to us because it hides them. |
| A directory linked twice or into itself | See question C. |
| A client name that is not one component | libnetfs passes the names of `dir_mkdir`, `dir_rmdir`, `dir_unlink`, `dir_link` and `dir_rename` on as sent, and a raw RPC can carry `a/b` or `../x`. `mutate.c` takes trailing slashes off, as a libc leaves them on, and refuses the rest with `EINVAL` (`name_take`); `layer_hurd.c` refuses to send a layer any name that is empty, `.`, `..` or holds a `/`. A layer would resolve such a name itself, with the overlay's authority (review finding B1, **measured**: one such `dir_mkdir` by an unprivileged user stopped the overlay). |
| A guard record that is not the overlay's | Refused at mount with a message. The decoder accepts no path component that is empty, `.` or `..`, so recovery cannot be led out of upper (**measured** with 31 hand-made records). |
| A dirent with a bad length or a `/` in the name | `EIO` from `layer_readdir`. An entry with inode 0 is skipped, as glibc's `readdir` skips it. A directory of more than 2^24 records is `EIO`, so a layer that repeats itself forever ends. |
| A symlink that claims more than 4096 bytes, an object with inode 0 or an unknown file type | `EIO` at `layer_hurd.c`. The symlink cap also bounds what libnetfs's lookup copies without a check. |
| Two overlays on one upper or work directory | The second fails at mount on the `file_lock` of the upper root or of the work directory (Linux only warns, research E6). A translator that dies releases both locks. |

### G. Module map

It is the top comment of `overlayfs.h`. **`layer_hurd.c` is the only module
that issues RPCs to layers.** Pure modules: `merge.c`, `wire.c`, `ino.c`,
`txn_plan.c`. `txn_exec.c` reaches a layer only through `layer.h` and knows
no node, so it and `txn_plan.c` are built for the host too. Shell: `node.c`,
`lookup.c`, `readdir.c`, `io.c`, `copyup.c`, `mutate.c`, `main.c`. `node.c`
is the only writer of node layer state.

### H. Test seams

1. **Host unit tests** of the pure modules (`make check`, `tests/check.c`):
   the `merge_feed` rule table, the `dirsnap` builder and its budget,
   `wire_dirent_next` under a seeded fuzzer and the address sanitizer,
   `ino_pack`, the intern table and the origin map.
2. **Host crash matrix** (`make check`, `tests/crash.c`). `txn_plan.c`,
   `txn_exec.c` and `merge.c` link against `tests/layer_model.c`, an
   in-memory layer with the link and rename semantics measured in the guest
   and with both crash models. For 12 operations and 48 states of each slot
   (8 things upper can hold at the name, 6 things the two lowers can), 2,050
   plans run. For each: the view before is taken with `merge.c`, and the
   view after is worked out from the view alone, not from the plan. Then the
   plan is stopped before every layer mutation and every sync: the
   translator dies and the next mount must show the view the last finished
   step's label names (26,274 cases); the recovery is interrupted too and
   run again (180,000); the machine dies with every subset of the unsynced
   name changes missing, once with a rename between two directories whole
   or missing and once with its halves lost separately (122,458), and again
   inside the recovery (1,324,424); each mutation and each sync is made to
   fail, alone and with all later ones (48,448), and where a single failure
   leaves the guard, one more guarded plan is tried and the machine dies
   (58,955); a guarded plan ends or is recovered, the user links the
   renamed file back or renames it back, and the machine dies with the
   work directory unsynced (39,752). It takes about twelve seconds.
   `tests/mutants.py` breaks the planners and the executor in 37 places,
   one at a time, and requires the matrix to fail each time.
   The model is the weak part of this seam, so the next two exist.
3. **Guest fault build.** `overlayfs-fault.static` is the same source with
   `-DOVL_FAULT`, which turns `layer_fault_gate` from an empty inline into a
   counter that starts when the mount is complete. `OVERLAYFS_FAULT=exit:N`
   exits before the Nth layer mutation, and `fail:N` makes it return `EIO`;
   both print `OVERLAYFS_FAULT fired`. Every function of `layer_hurd.c` that
   changes a layer starts with the gate. `overlayfs.static` has no trace of
   it (`strings` and `nm` find nothing).
4. **Mount self-test.** The real binary checks the upper filesystem's
   primitives in `work/` at every mount, so a model assumption that is false
   on some filesystem fails at mount and not in an rmdir. The host test runs
   the same self-test against the model.
5. **Linux oracle.** One script of operations run on a Linux 7.0 overlay
   mount and on the translator, and the two logs compared, with the listed
   differences.
6. **Lock assertions** in every build: the thread-local node-lock count
   described in `overlayfs.h` (`node_lock`, `node_lock_adopt`,
   `node_lock_disown`, `node_rele`, `mut_lock_nodes`).
7. **RPC counters.** `make overlayfs.stats` builds the same sources with
   counters of the RPCs sent to layers, printed at exit.
8. **Two builds that are wrong on purpose**, to see the guest test fail:
   `overlayfs-red-nocopyup.static` and `overlayfs-red-nowhiteout.static`.

### I. Checks come before changes

No call changes a layer before every name check and every permission
check of that call has passed. A copy-up counts as a change: a refused
call must not move a file into upper, where it would use space and pin
the lower version. `mutate.c` keeps the checks of a name operation in two
functions that send nothing that writes, `one_check` and `rename_check`;
`io.c` has `owner_ok`. Each caller copies up only after its check
function returned 0.

`link` and `rename` copy a lower file up outside `mut_lock`, because the
data copy is long. They run the checks under `mut_lock`, leave it, copy
the file up, and start again; the second round finds the file in upper.
A check that fails only in the second round, because someone changed the
directory in between, leaves the copy in upper. The caller passed every
check when the copy was made.

| Entry point | Checks, in order | First layer change | The checks come first because |
|---|---|---|---|
| create (`netfs_attempt_create_file`) | writable mount; the name is one component and not the marker's; search permission on the directory; the name is free; write permission on the directory | the directory chain is copied up (`copyup_ensure_dir`) | `one_slot` calls `one_check` and stops on its error before `copyup_ensure_dir` |
| mkdir (`netfs_attempt_mkdir`) | as create | as create | as create |
| unlink (`netfs_attempt_unlink`) | writable mount; the name; search permission on the directory; the name is there and is not a directory; write permission on the directory, the sticky bit against the object | as create | as create |
| rmdir (`netfs_attempt_rmdir`) | as unlink, with: is a directory, and its merged listing is empty | as create | as create; the emptiness test reads directories only |
| mkfile (`netfs_attempt_mkfile`), the first step of symlink, mknod, mkfifo and bind | writable mount; search and write permission on the directory | an unnamed file in the staging directory (`layer_mkfile`) | `dir_modify` is the call before it |
| link (`netfs_attempt_link`) | writable mount; the name; search permission on the directory; the name is free (unless the link replaces); `name/` names nothing; the file is not a directory, still has a name or never had one, and the caller may link it (`link_allowed`; only a caller with no user id is let off, for a `dir_mkfile` node); write permission on the directory | the file is copied up (`copyup_ensure`), then the directory chain | `one_slot` copies the file up only after `one_check` returned 0 |
| rename (`netfs_attempt_rename`) | writable mount; both names; search permission on the source directory and the source is there (the lookup); permission on both directories, the sticky bit against the source and the target; `name/` for a file; the same file under both names; a directory into itself; write permission on a directory that moves; the kinds of source and target, `excl`, a merged source directory, a target that is not empty | the source file is copied up, then both directory chains | the loop copies up only after `rename_check` returned 0 |
| chmod (`netfs_attempt_chmod`) | a type change is one the overlay knows; writable mount; the caller owns the object | the object is copied up | `own_and_copy_up` calls `owner_ok` first |
| chown (`netfs_attempt_chown`) | writable mount; the caller owns the object; only root gives it away or into a group he is not in | the object is copied up | `owner_ok` and the give-away test come before `copy_up_for` |
| utimes, chauthor, chflags | chflags: no high bit; writable mount; the caller owns the object | the object is copied up | `own_and_copy_up` |
| set_translator, passive (`netfs_set_translator`, `netfs_attempt_mksymlink`, `netfs_attempt_mkdev`) | libnetfs: `FS_TRANS_EXCL` against a record that is there; the target's length, no 0:0 character device; writable mount; the caller owns the object | the object is copied up; for the node of a symlink or mknod, which is in upper already, the record itself | `own_and_copy_up` |
| open for write, open with `O_TRUNC` (`netfs_check_open_permissions`) | the type takes writes; read, write and execute permission as the open asks; write permission for `O_TRUNC` | the file is copied up, without its data for `O_TRUNC` | the function returns the error before `copyup_ensure` |
| truncate (`netfs_S_file_set_size`) | writable mount; the port was opened for writing, or is the one an `O_TRUNC` open was granted; a regular file | the file is copied up if it is not in upper yet; else the size is set | `netfs_S_file_set_size` and `set_size` return the error before `copyup_ensure` |
| write, writable mapping (`netfs_attempt_write`, `netfs_S_io_map`) | libnetfs: the port was opened for writing; a regular file | as truncate | the port's open mode was checked by the open |

**Search permission comes before any answer about a name.** `one_check`
starts with `dir_search`, the lookup that rename makes of its source and
the one libnetfs makes for `O_CREAT` check it first, and rename checks
the target directory before it compares the target with the source. So a
caller who may not search a directory gets `EACCES` for a name that is
there and for one that is not. A caller who may search it gets the name's
own answer (`ENOENT`, `EEXIST`) before the answer about write permission,
as on Linux. **Measured** as uid 1000 against a 0700 directory of root, in
a lower layer and in upper: 27 calls on a name that exists and on one
that does not all give `EACCES`, as plain ext2fs does in the same guest.
Before, `mkdir` and `link` answered `EEXIST` and `unlink` and `rmdir`
answered `ENOENT`.

What comes after the first change is only what a layer answers: no
space, a quota, an I/O error, or a slot that is not what the probe saw
(`ESTALE`).

**Measured** in the guest: uid 1000 makes 45 calls that must be refused,
at least one for every row, and after each the upper and work trees are
compared with a manifest of names, types, sizes, modes, owners and link
counts. No call changes it. On the commit before this rule nine did: a
refused link or rename left the source file in upper, and so did a chown
by the owner to another user.

## Stage split

**Stage 1, read-only merge.** `main.c` (options, layer roots, overlap
checks), all of `layer.h`'s reading group, `merge.c`, `wire.c`, `ino.c`,
`node.c` with both keys in one index, `ino_of` and the retain ring,
`lookup.c`, `readdir.c`, `io.c` reads with the `io_map`, `ifsock` and
`file_set_size` overrides. Without `--upperdir` every mutator returns
`EROFS`. Whiteouts and markers are honoured in every layer. Nodes are born
in all five states.

**Stage 2, writes.** Added `mut_lock`, `cu_lock`, the changing groups of
`layer.h`, `txn_plan.c`, `txn_exec.c`, `copyup.c`, `mutate.c`, `txn_mount`,
and `tests/layer_model.c` with the crash matrix. It added transitions
between states that stage 1 already had. `struct probe`, `struct merge`,
`struct dirsnap`, both keys and `gen` did not change. A review between the
stages changed `struct netnode` (`stat_seq` in, `depth` out, `state`
atomic) and three of its rules, before any write code was written; see the
reconciliation table.

## Synthesis decision

Three sketches were drawn; this one was chosen, with these changes from the
other two:

- **libnetfs's own `netfs_S_dir_lookup` is kept.**
  `netfs_check_open_permissions` sees the client's full open flags with the
  node locked (`hurd/libnetfs/dir-lookup.c:430-435`), so copy-up on open
  (stage 2) fits there, and this design never hands out layer ports. The
  overlay implements `netfs_attempt_lookup`, `netfs_attempt_readlink` and
  `netfs_get_translator`, and the library does symlinks, translators, `..`
  at the root and retries. The routines replaced are `netfs_S_io_map`,
  `netfs_S_dir_readdir`, `netfs_S_file_set_size` and
  `netfs_S_ifsock_getsockaddr`.
- The lock-rank assertion is in every build.
- The fault hook is `OVERLAYFS_FAULT=fail:N` or `exit:N`.
- The guard record and the work directory are synced before a window
  step, and the guard is removed only after every directory of the window
  is synced. That closed the machine-crash case the sketch listed as its
  worst (a lost guard bringing deleted names back).

## Tradeoffs accepted

- We accept two to five layer RPCs per path component, with no name cache,
  in exchange for having no cached name that can be wrong. The retain ring
  saves rebuilding directory nodes; it does not save the probe.
  **Measured** with `overlayfs.stats`: a name found in the top layer costs
  a lookup and a stat; a layer that lacks the name costs one lookup; a
  directory costs, in each layer that has it, a lookup, a stat and, except
  in the lowest layer, a lookup of the opaque marker. So a directory
  present in both of two layers costs 5 RPCs and a file 2. An `lstat` by
  path adds one stat for the client's `io_stat` and one for the root when
  the path enters the mount.
- We accept that all name mutations are serial under one lock, and that a
  stuck upper filesystem stalls all of them, in exchange for a lock table
  with one multi-lock holder. The long part of a file copy-up runs outside
  the lock.
- We accept one lookup and one stat per directory entry of unknown type when
  listing, in exchange for whiteouts that are hidden in every layer. ext2fs
  and tmpfs report no types (caps item 7).
- We accept that `st_ino` of a copied-up object changes across a remount, and
  at copy-up for hard-linked lower files, in exchange for needing no stored
  origin.
- We accept a `file_sync` of the copy and one of the parent directory per
  copy-up in exchange for `fsync` of a copied-up file being enough.
- We accept the guard (a file made, written, synced, linked and unlinked)
  and two to four directory syncs on mkdir over a whiteout, rmdir of a
  directory that exists below, a rename of a file whose name exists below,
  and directory renames that touch whiteouts or a lower name, in exchange
  for a crash there, of the translator or of the machine, resolving to the
  old view or the new one.
- We accept that a plain create, mkdir, unlink or rename is not synced by
  the overlay, as it is not by the filesystem underneath: a machine crash
  may lose it whole. A new file may then exist with the owner and mode the
  crash left; it has no data yet.
- The planner and executor split looks like indirection for a dozen short
  sequences. It is there so that crash ordering is one table that a host
  test replays, not eight hand-ordered functions.

## Alternatives considered

- **A second whiteout form, a `.wh.<name>` entry beside the slot.** It makes
  every directory swap atomic with no guard and no recovery, because the
  whiteout and the object no longer compete for one slot. It lost because
  every lookup that falls through to a lower layer would need a second upper
  lookup for the cover name, on the hottest path, and it would add a second
  permanent on-disk form. Interface depth is equal; the cost is in RPCs.
- **A name tree (dentry cache) keyed by parent and name for every node.** It
  hides the same complexity and saves probes, but upper hard links then need
  alias lists, rename must move subtrees of keys, and every cached name is a
  second copy of what the layer says. The two-key identity map needs none of
  that.
- **Per-directory locks only, with a rename lock, as Linux has.** More
  parallel, but the copy-up chain, rename and `release_peropen` then each
  need their own ordering argument, which is the class of defect both
  earlier translators shipped. It exposes lock order to every mutator; the
  chosen shape hides it in `mut_enter` and `mut_lock_nodes`.
- **Straight-line mutators that call layer functions in order.** Fewer
  types, but crash order then lives in control flow that only a guest test
  with a fault hook can check, one path at a time.
- **Accept the windows with no guard.** Simplest. A translator crash inside
  an rmdir would bring deleted files back, with certainty, and the fix costs
  a handful of RPCs on rare operations.

## Implementation reconciliation

Where the stage 1 code differs from the first sketch, and why. "Sketch
wrong" means the sketch could not work as drawn; "missed" means a
requirement it did not see; "narrowed" means the code does less on purpose.

| What | Sketch | Code | Why |
|---|---|---|---|
| Path walk | `lookup.c` replaces `netfs_S_dir_lookup` | `lookup.c` is `netfs_attempt_lookup`; the library walks | Synthesis decision. No stage 1 check needed the replacement. |
| Overlap check | `layer_is_within (a, b)`, one walk per pair | `layer_ancestry (obj)`, one walk per directory, pairs compared in `main.c` | Missed: 252 directories are 63,000 pairs, each a walk of RPCs to the root. |
| Mount point | upper inside the mount point works | upper or work inside it is refused, after `netfs_startup` | The brief for stage 1 asked for the refusal. The node under the mount point is not known earlier. `layer_from_port` wraps it. |
| Work directory | `layer_open_root` for everything | `layer_open_work` checks the filesystem against the upper root | Missed: no stat type crosses `layer.h`, so the comparison lives behind it. |
| Symlink read | `layer_readlink` | none; `layer_io_open` opens with `O_NOLINK` and `layer_read` reads the target | Narrowed: one port kind serves files and links. It never calls `file_get_translator` on a symlink, which squashfs aborts on. |
| `struct ovl_stat` | no block size | `blksize` | Missed: `st_blksize` has to come from somewhere. |
| `struct ovl_config` | `writable` | also `have_upper` | Missed: stage 1 has an upper that is not writable. |
| Opaque probe | marker lookup result not specified on error | an error other than `ENOENT` is `PR_ERROR` | Unknown opacity must not be read as "merge with what is below". |
| Dirent records | aligned; inode 0 is `EIO` | a multiple of 4; inode 0 skipped | isofs and fatfs align records to 4. glibc's `readdir` skips inode 0, so a client of the layer would not see the entry either. |
| Endless directory | not considered | `EIO` after 2^24 records in one layer directory | Missed: names already in the snapshot cost no memory, so the budget alone does not end a layer that repeats itself. |
| `struct merge` | `top` holds the topmost object for `V_DIR` too | `top.obj` is used for `V_NONDIR` only; `top.st` is the stat of `dirs[0]` | One owner per reference. |
| `struct dirsnap_ent` | name with a length, 24 bytes | NUL-terminated name, a `whiteout` flag, about 40 bytes with the hash slot | The seal drops whiteouts by the flag. `dirsnap_has` was added so that readdir asks before it spends two RPCs on an entry. |
| Inode numbers | in `node.c` | `ino.c`, pure, with `ino_of` in `node.c` taking the lock | So that `make check` covers packing and the intern table. Entries are 16 bytes, not 32. |
| Origin map | present, empty | absent | Narrowed: stage 1 has nothing to put in it. |
| `struct netnode` | as drawn | plus `hash_next`, `hash`, `retained`, `ifmt` | The sketch named two indexes and the ring without their links. One hash table holds both keys. |
| A stale cache hit | `ESTALE` | the old node is detached and a new one made; `node_get` returns the old one for the caller to release | Missed: the retain ring kept a replaced directory, so `ESTALE` lasted until 256 other directories had been walked (**measured**). |
| Retain ring | inside `node_get` | `node_retain`, called by the lookup after it unlocked the directory | Sketch wrong: the eviction drops a reference, and the last drop locks a node, which a thread holding the directory's lock must not wait for. |
| Stat after lookup | one `io_stat` per component in `netfs_validate_stat` | the probe's stat answers the call libnetfs makes right after the lookup, through a thread-local marker | Missed: saves one RPC per component. The marker carries the node's change sequence, so a node that changed since the probe is statted again; and the probe's stat is applied only to a node that has not changed since the lookup began. |
| Search permission | not specified | checked against `nn_stat` as last filled, with no stat of the directory | Linux checks the overlay inode's attributes, which it does not refresh from a layer either. A client's `io_stat` does stat the layer. |
| Lock-rank count | `node_lock` asserts zero | also `node_lock_adopt` and `node_lock_disown` | Missed: libnetfs locks nodes itself, before and after a callback, so the count has to be told. |
| Parent release | `netfs_node_norefs` releases the parent | in a loop, not a recursion | Missed: a layer decides how deep the tree is. |
| Snapshot builder | `open_build_snapshot` exported from `open.h` | as drawn; it takes layer handles, not a node | So that it runs with no node lock, and so that rmdir can ask about a directory that has no node. |
| Readdir reply | whole directory | at most 1 MiB per reply | Missed: glibc asks with no size limit, and a snapshot may hold 256 MiB. |
| Entry order | not specified | top layer first | Linux lists the lowest layer first (D4). Nothing depends on it. |
| `ifsock_getsockaddr` | forwarded | forwarded; the node keeps the port in `np->sockaddr` | The reply copies the right, so someone must hold it. |
| Fault gate | `OVL_FAULT_AT`, `OVL_FAULT_ERRNO` | `OVERLAYFS_FAULT=fail:N` or `exit:N` | Synthesis decision. |
| RPC counters | none | `overlayfs.stats`, `stats.h` | To measure what a lookup costs. |

### Stage 2

Where the write code differs from the sketch in `stage2/*.h` (now folded
into `txn.h`, `copyup.h`, `layer.h` and `node.h`) and from the stage 2
brief.

| What | Sketch | Code | Why |
|---|---|---|---|
| `struct slot` | holds `struct node *dir` and the child node | layer objects only; `struct mslot` in `mutate.c` adds the nodes | Sketch wrong for its own test seam: the host cannot build a slot that holds a libnetfs node. |
| `US_NO_UPPER_DIR`; `txn_run` copies the directory chain up | a slot state and a job of the executor | no such state; the shell calls `copyup_ensure_dir` before `txn_run` | Same reason: the chain is made of nodes. A directory without an upper has only free slots, which is what the planner needs to know. |
| Planner errors | `plan_unlink` assumes a visible non-directory | every planner returns the operation's errno for the slot it gets | So that the matrix checks the refusals too, against the view. |
| `plan_rmdir (s, truly_empty)` | a parameter | `s->dir_empty`, `s->upper_bare`, filled by the caller | Rename needs the same two facts about its target. |
| `PLAN_MAX_STEPS` | 10 | 14 | The syncs the matrix asked for. |
| Guard removal | when the plan ends | after every directory of the window is synced, staging and the rename's source included | Sketch wrong under M2: the matrix lost the window's rename and kept the guard's unlink, and a deleted name came back. |
| Guard removal, again | `unlink` | `unlink`, then a sync of the work directory | Review finding A2b: a record that a machine crash brought back was applied to slots that later operations had changed. |
| Guard publish | `link` | written, synced, `link` with replace, work directory synced | A guard left by a plan that could not remove it describes a state that plan has left behind, so replacing it loses nothing. |
| Guard record | a list of slots that must not be absent | also "a rename from the first slot to the second is under way" | Missed: the sketch named a third state for a file rename (both names) and one for a directory rename (target gone). The guest test accepts only the old view or the new one, and with the rename recorded recovery can finish it. |
| A failure after the commit | the error is returned | with the guard still set: the guard stays and writes stop until the next mount | Review finding A3: a failed sync left the guard in charge of unsynced changes, and the next guarded plan replaced it. |
| Undo | renames and whiteout unlinks | also a link into a free slot; a step that fails after a link that replaced a file is tried once more instead | A replaced file cannot be put back, so the only way from there is forward, as recovery goes. |
| Directory rename onto an empty directory | the rename replaces it | the target is moved to staging first whenever a later step can fail | Sketch wrong: the undo could not put a replaced directory back. Found by fault injection in the matrix. |
| File rename with a lower source name | two links | a guard, two links with a sync of the target directory between them, a sync of the source directory | Under M2 the whiteout could survive and the new name not: the only name of the file lost. The guard turns "both names" after a crash into the new view. |
| Directory copy-up | mkdir, attributes, rename | also a sync before the rename, a sync of staging and the times set again after it, a sync of the parent | The attributes must be on disk before the name; moving a directory changes its times (**measured**: copied-up directories showed the copy time). |
| M2 and renames | one rename is whole or missing | also modelled as two changes, one per directory; staging is synced after every rename out of it or into it; recovery leaves a staged directory alone that a guarded slot also names, or whose `..` is not the staging directory | Review finding A2a: ext2fs writes each directory on its own. With only the new name kept, the mount's wipe would have deleted the whiteouts of a live directory. |
| Shared whiteout and marker | made at mount | made and synced at mount | A whiteout whose inode is not on disk is a dangling entry after a machine crash. |
| Self-test | moves a directory into upper and back | stays inside the work directory | It changed the upper root's mtime at every mount (**measured**), and a crash would have left a directory in the merged view. |
| Opaque on rename | when the target name exists below | when the target's parent is merged, or the name exists below | Missed: Linux M6 is about the parent (**measured** against the Linux upper). |
| `layer_mkfile` | takes `struct mut *` | takes none | It changes no name, and copy-up calls it with no lock held. |
| `layer_copy_data` | two `layer_io` | a lower object and an upper object | It opens its own ports; nothing else needs them. |
| `layer_set_size` | `struct upper_obj *` | a `layer_io` with `O_WRITE` | libdiskfs refuses `file_set_size` on a port without `O_WRITE`. |
| `layer_lock_exclusive` | "a `file_lock` on work" | a second port opened with `O_READ`, on the upper root and on work | `file_lock` refuses a port with no access mode; the brief asks that the same upper is refused too. |
| Client names | checked for length and the marker's name | one component after trailing slashes are removed, in `mutate.c`; and again before every RPC in `layer_hurd.c` | Review finding B1. |
| `link` | the directory's permissions only | also Linux's `protected_hardlinks` rule on the file; every check comes before the copy-up (question I) | Review findings B2 and C3: a user could make the overlay copy up a file he cannot read. |
| Emptiness test | the readdir snapshot | the same walk, stopped at the first visible entry (`open_dir_empty`) | Review finding A1: the whole listing was built under `mut_lock`. |
| Fault gate | counts from the start | counts from the end of the mount (`layer_fault_arm`) | `N` must count the client's mutations, or `exit:1` would kill the mount. |
| `stat_seq` (review finding 1) | per node, read in `node_get` | a global change counter read before the first probe; a node records its value | The reviewed fix still lost a change made between the probe and `node_get`. |
| Node lock order (review finding 4) | by walking parents | by walking parents, and never waiting with a node lock held | A shadow root that a rename moved is no longer an ancestor of its node; no fixed order survives that. |
| `node_born_upper` | one function, under `mut_lock` | `node_new_upper` (no lock) and `node_attach` | `dir_mkfile` needs a node and no name. |
| `copyup_ensure_dir` errors | none named | `ENOENT` for a removed directory | Review finding 3. |
| New object's group | "libdiskfs's rule" | the caller's group, or the directory's if it is setgid | **Measured**: Linux and the guest's ext2fs (which runs with `--no-inherit-dir-group`) both give the caller's group. |
| `file_syncfs` | forwarded | forwarded without `do_children` | **Measured**: the overlay is a child translator of the upper's filesystem; with children the sync at unmount waited for itself and froze the guest's root filesystem. |
| `UF_NODUMP`, `UF_IMMUTABLE`, `UF_APPEND` at copy-up | copied or logged | flags are not copied | Narrowed: no layer set in the test has them, and `file_chflags` is the call libdiskfs mishandles. |
| Cancellation of a waiting copy-up | not specified | a thread that waits for another's copy-up of the same file cannot be interrupted | Narrowed; the copying thread itself returns `EINTR`. |

## libnetfs defaults

What each library default or callback does.

| Call | Behaviour |
|---|---|
| `netfs_attempt_statfs` | The numbers of the filesystem that takes writes (the upper, or the top lower of a read-only overlay), with `f_type` `FSTYPE_MISC`, `f_fsid` the translator's pid, `f_namelen` the largest of the layers' (as Linux), and `ST_RDONLY` unless the overlay takes writes. |
| `io_select` | The library default: always ready. Fifos and devices are served by the translators libnetfs starts on them, not by the overlay. |
| `file_lock`, record locks | The library's, on the overlay node, not forwarded. Two upper names of one inode are one node, so they share a lock (**measured**). Locks survive copy-up and are invisible to users of the layers. |
| `file_chflags` | The low 16 bits: owner check, copy-up, forwarded. Any high bit: `EPERM`, or `EOPNOTSUPP` for root, and nothing is sent: libdiskfs leaks the node lock on them. |
| `file_chown`, `file_chmod` | Owner check against a fresh stat, as libdiskfs: only root gives a file away or sets bits for identities it lacks. A chown of a non-directory drops setuid, and setgid if group-execute is set, as Linux does for every caller. A write or truncate by a non-root caller drops them too. |
| `file_utimens` | Owner check, copy-up, forwarded. libnetfs has turned "now" into a time, so a caller with only write permission cannot set the times to now, as on libdiskfs. |
| `file_getcontrol` | The library default: the owner of the root, uid 0, or the translator's own uid. |
| `file_get_storage_info` | The library default, `STORAGE_NETWORK`. Not forwarded. |
| `file_sync` | Forwarded to the upper object, a directory's too. A file still in a lower layer has nothing to sync (Linux F6). |
| `file_syncfs` | Forwarded to the upper filesystem without its children. At shutdown its error is dropped, so a goaway is never left with RPCs inhibited. |
| `dir_notice_changes`, `file_notice_changes` | The library default, `EOPNOTSUPP`. |
| `netfs_append_args` | Prints `--lowerdir`, `--upperdir` and `--workdir` as given, so `fsysopts` shows them. There are no run-time options. |
| Shutdown | A busy mount answers `EBUSY` and keeps serving (**measured**). The locks on upper and work go with the process. |
| Access times | Ports that read are opened with `O_NOATIME`. The overlay sends no time change for a read. A lookup in an ext2fs directory still lets ext2fs update that directory's atime by its own rule. |
| `st_nlink` | The real object's count; 1 for a directory merged from more than one layer, as Linux. |
| `st_dev` | The translator's pid, one value for every node. A fifo or a node with a passive translator is answered by the translator started on it, as on every Hurd filesystem. |
| `st_fstype` | `FSTYPE_MISC`. |
| `st_blocks`, `st_blksize`, times, owner, mode | The real object's: the upper one if present, else the topmost lower. |
| `file_set_translator` | Passive: owner check, copy-up, the record is set on the upper object; the records of a symlink, device, fifo and socket make a node of that type, as glibc's `symlink`, `mknod`, `mkfifo` and `bind` expect. A 0:0 character device is refused with `EPERM`, as on Linux. Active: the library's own, which touches no layer. |
| `ifsock_getsockaddr` | A socket whose passive record is exactly `/hurd/ifsock` gets no translator of the overlay's own; the layer's node is reopened without `O_NOTRANS` and asked for the address. The one place a layer lookup may cross a translator. |
| `file_exec` | The library's. It honours the setuid and setgid bits a layer reports. |

## Open questions and risks

- Does libdiskfs keep rename and link durable in the order issued? The
  plans do not assume it: every step that relies on an earlier one being on
  disk has a sync between them, and the matrix checks all subsets. The one
  assumption left is in `txn.h`: one rename is whole or missing.
- Should the overlay refuse to start when the translator is not root? It
  cannot give new files to other users then, and copy-up of a file it may
  not read fails. Linux has no equivalent.
- Should a read-only overlay with one lower be allowed? Linux refuses it
  (research E1). This design allows it because it is useful for testing.
- What should a lower file named `.wh.<something>` do? Here it is an
  ordinary visible file, unless it is exactly `.wh..wh..opq`.
- Is 256 MiB the right snapshot budget for a 2 GiB guest?
- All name mutations are serial, and the emptiness check of rmdir and
  rename reads the directory under `mut_lock`. It stops at the first
  visible entry (**measured**: rmdir of a directory with 20,000 lower
  entries answered `ENOTEMPTY` in 0.27 s and held another directory's
  create for up to 0.5 s; now 1 ms and 3 ms). A directory that is empty
  because it holds many whiteouts is still read whole, and a layer that
  does not answer still stalls every other mutation.
- The node-lock rules were run on a uniprocessor guest kernel only.
- A thread waiting for another thread's copy-up of the same file cannot be
  cancelled.
- The cost of a lookup is measured (tradeoffs, first item). `ls -l` of a
  5,000-entry directory took 0.36 s through the overlay on an ext2 upper
  against 0.08 s on ext2fs itself, and 0.34 s on a squashfs lower against
  0.20 s on the squashfs mount (**measured**, one guest, three runs each).
  Two cheaper shapes were not taken because each caches something a layer
  could contradict: remembering that a directory has no opaque marker, and
  answering the `io_stat` that follows a lookup from the probe's stat.

## Next implementation step

None planned. What Linux has and this does not is listed under "What it
does not do": redirect_dir (so a directory that exists below can be
renamed), index (so hard links survive copy-up), metacopy (so chmod of a
large lower file copies no data).
