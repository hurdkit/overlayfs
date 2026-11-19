# overlayfs for the Hurd: design

This is the design the translator was built from, kept true to the code.
Stage 1, the read-only merged view, is implemented and was run in a Hurd
guest. Stage 2, writes, is design only: its headers are in `stage2/` and
nothing in sections "E. Crash ordering", the mutation examples, or the
stage 2 rows of the tables has run. The section
[Implementation reconciliation](#implementation-reconciliation) lists every
place where the code differs from the first sketch, and
[libnetfs defaults](#libnetfs-defaults) what each library default does here.

Headers: `overlayfs.h` (module map, lock order), `layer.h`, `merge.h`,
`ino.h`, `node.h`, `open.h`, and for stage 2 `stage2/txn.h`,
`stage2/copyup.h`, `stage2/layer-changing.h`, `stage2/node-mut.h`. Paths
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
upper and work on different filesystems, one layer inside another, and in
stage 2 a work directory already locked by another overlay. In stage 2, if
the upper filesystem fails the self-test it mounts read-only and says which
primitive failed.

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

A mutation (`mutate.c`, stage 2). Every mutator has this shape:

```c
error_t
netfs_attempt_unlink (struct iouser *user, struct node *dir, const char *name)
{
  error_t err = perm_dirmod (user, dir, name);           /* overlay's view */
  if (err) return err;
  struct mut *m = mut_enter (dir);                       /* drops dir's lock */
  struct slot s; struct plan p; bool committed = false;
  err = slot_open (m, dir, name, &s);
  if (!err) err = s.visible == V_NEGATIVE ? ENOENT : s.visible_is_dir ? EISDIR : 0;
  if (!err) err = plan_unlink (&s, &p);                  /* pure */
  if (!err)
    {
      struct node *held[] = { s.child, dir };
      mut_lock_nodes (m, held, 2);                       /* deeper first */
      err = txn_run (m, &p, &s, NULL, NULL, &committed);
      if (committed && s.child) node_detach (m, s.child);
      mut_unlock_nodes (m, held, 2);
    }
  slot_close (&s);
  mut_exit (m, dir);                                     /* dir locked again */
  return err;
}
```

A metadata call on a file that may still be in a lower layer (`io.c`):

```c
error_t
netfs_attempt_chmod (struct iouser *cred, struct node *np, mode_t mode)
{
  error_t err = node_refresh_stat (np);
  if (!err) err = fshelp_isowner (&np->nn_stat, cred);
  if (!err) err = copyup_ensure (np, COPYUP_DATA);       /* idempotent */
  if (!err) err = layer_chmod (node_upper (np), mode);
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
3. `struct slot` (`txn.h`). Everything known about one name in one
   directory: what the upper slot holds, whether a lower layer has the name,
   what the overlay shows, and the live node if there is one. Every mutator
   starts by opening one or two slots.
4. `struct plan` (`txn.h`). A mutation as an array of at most ten primitive
   steps, each labelled with the view a crash after it leaves.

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
  holds and drops it.
- *Mutations are data.* Planners are pure functions from a slot to a step
  list. The crash analysis below is a reading of those lists, and a host
  test replays every prefix of every plan against an in-memory layer, then
  runs recovery, then checks the merged view with the same `merge.c` the
  translator uses. Recovery reads the state that exists and applies one
  rule, so running it twice changes nothing.
- *A guard record replaces the atomic exchange the Hurd lacks.* The four
  directory operations that must swap a directory and a whiteout write
  "this slot must not be absent" to the work directory first. Recovery is
  one idempotent rule: an absent guarded slot gets a whiteout.
- *Non-directories never need the work directory.* A file is built with no
  name (`dir_mkfile`) and published by `dir_link`. With `excl` off, libdiskfs
  `dir_link` swaps out an existing non-directory in the same step
  (`hurd/libdiskfs/dir-link.c:60-66, 120-133`). So "create over a whiteout"
  and "replace an upper file by a whiteout" are each one atomic RPC.
- *One narrow waist.* `layer.h` has no Mach type in it. `layer_hurd.c` is the
  only file that sends an RPC to a layer and it checks every reply. In stage
  2 `layer_model.c` implements the same header in memory for host tests.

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
xattr whiteout. No crossing of active translators inside layers. No handling of the OCI `.wh.<name>` file form; only
`.wh..wh..opq` is reserved. No timeouts on layer RPCs.

**Interface depth.** The shell sees about a dozen functions:
`layer_probe`, `merge_feed`, `node_get`, `node_io`, `copyup_ensure`,
`mut_enter/exit`, `slot_open`, one `plan_*` per operation, `txn_run`, and
four node transitions. Behind them sit the retry and reauthentication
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

A node moves from `KEY_LOWER` to `KEY_UPPER` at copy-up, under the parent
directory's lock, which is the lock lookups hold while they probe and insert.
So no lookup can see the new upper object before the node is rekeyed.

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

Copy-up would change the topmost object, so the **origin map** records
`upper real_ino -> previous ino` and `ino_of` consults it for tag 0.

| Structure | Cost | Grows with |
|---|---|---|
| origin map | 24 bytes per entry | objects copied up in this mount and still present |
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
(caps section 2). That is a listed difference from Linux. Stage 1 never
copies up, so it has no origin map yet; `ino_of` gains the lookup in stage 2.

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
| `F_LOWER` | `F_UPPER` | copy-up | `cu_busy` during the data copy with no lock; then `mut_lock`, node, parent directory from the link to the rekey |
| `D_LOWER` | `D_MERGED` | directory copy-up | `mut_lock`, node, parent |
| any | + `detached` | unlink, rmdir, rename over it | `mut_lock`, node, the directory of the slot |
| `F_UPPER` detached | `F_UPPER` | `dir_link` of a `dir_mkfile` node | `mut_lock`, node, directory |
| `F_LOWER` detached | `F_UPPER` detached | copy-up of an unlinked open file; the copy stays unnamed | `mut_lock`, node |
| `D_UPPER` | `D_UPPER` | rename: parent and name change | `mut_lock`, node, both parents |

There is no way back to a lower state, no `D_MERGED` to `D_UPPER` on a live
node, and no rename of `D_LOWER` or `D_MERGED`.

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
| 2 | node locks (`np->lock`) | `nn_stat`, the lazy io ports, layer state as I/O sees it; for a directory, what its names resolve to | `mut_lock` | Without `mut_lock`: at most one, and never wait for another node lock. With `mut_lock`: several, deeper first, then by address |
| 3 | `cu_lock` | copy-up busy flags, condition variable | 1, 2 | Leaf. A waiter holds nothing else |
| 4 | `cache_lock` | both indexes, origin map, intern table, retain ring | 1, 2 | Leaf. No RPC inside |
| 5 | `open_lock` | per-open side table | 1, 2 | Leaf |

Deeper-first is forced by libnetfs: `netfs_release_peropen` locks the node
and then its shadow root, an ancestor
(`hurd/libnetfs/release-peropen.c:37-44`).

- **Lookup** uses the procfs pattern (contracts section 2): probe and
  `node_get` under the directory's lock, unlock it, then lock the child.
  A reference is never dropped with a node lock held, because the last drop
  locks the node dropped; that is why `node_retain` and the release of a
  stale node run between the unlock and the lock.
- **`..`**: read `parent` under the child's lock, take a reference, unlock,
  lock the parent. The parent pointer is a node field, so no layer is asked
  and no second lock is needed. At the root, libnetfs's own rule is kept
  (`hurd/libnetfs/dir-lookup.c:122-173`).
- **Copy-up of `a/b/c`**: `copyup_ensure_dir` runs under `mut_lock`, reads
  the parent chain (stable under `mut_lock`), and copies top-down. Each
  directory locks itself and then its parent. It is a loop, not a recursion.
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
  The port is cached per open with the node's `gen`; after a copy-up the next
  `io_map` reopens on the upper file. An older mapping stays on the lower
  file, as on Linux (F3).
- **Readdir snapshot.** Per open, built on the first request and rebuilt on
  each later request for entry 0 (Linux D5). A reply holds at most 1 MiB of
  records; the client continues from the entry number it reached. Every directory goes
  through it, merged or not, so a hand-placed whiteout is hidden from both
  lookup and listing. Linux lists it in some unmerged directories (research
  D9); this is stricter. Snapshot memory is charged to one 256 MiB budget.
- Per-open state is in a side table keyed by the peropen pointer, because
  `struct peropen` has no user field (`hurd/libnetfs/netfs.h:50-68`). It is
  created on first use and freed by `netfs_peropen_destroy_hook`.

### E. Crash ordering

Crash models are in `txn.h`: M1, the translator dies between RPCs and upper
holds a prefix; M2, the machine dies and unsynced steps may be missing in any
combination. "Safe" below means: the merged view after the crash and the
next mount is the old view or the new view, or a named third state in which
every byte of user data is still reachable. `U_D` is the upper directory of
the parent `D`, `N` the name, `WH` the shared whiteout inode.

**1. Copy-up of a file.** The parent chain is in upper already (operation 2).

1. `dir_mkfile` an unnamed file. Crash: no name exists; libdiskfs has the
   inode on its orphan list (`hurd/libdiskfs/dir-link.c:113-116`). Old view.
2. Copy the data, skipping zero blocks. Crash: as 1.
3. Set owner, mode, times, author, type record. Crash: as 1.
4. `file_sync` the copy. Crash: as 1.
5. `dir_link (U_D, N, excl)`. **Commit.** Crash after: upper has a complete,
   synced copy with the right attributes. Same content, so the view is
   unchanged either way. `EEXIST` means upper changed underneath: `ESTALE`,
   lower intact.
6. `file_sync (U_D)`. Crash before it under M2: the link may be lost and the
   lower file shows again. Nothing was written to the copy yet, because the
   open that asked for copy-up has not returned. This step is why a later
   `fsync` of the file is enough to keep the user's writes.
7. Restore `U_D`'s mtime (Linux C17). Crash before: directory mtime is the
   copy time. Cosmetic.

A cancelled copy drops the unnamed file. There is never a partial file under
a name.

**2. Copy-up of a directory chain** `a/b/c`, top-down, each directory:

1. `mkdir work/#k` with mode 0. Crash: an empty directory in work, wiped at
   mount. Old view.
2. Set the lower directory's owner, mode, times, author. Crash: as 1.
3. `dir_rename (work/#k -> U_parent/name, excl)`. **Commit.** Crash after: an
   empty upper directory with the lower one's attributes, which merges to the
   same view.
4. Restore the parent's mtime. Cosmetic.

A crash between two directories leaves a shorter chain of such directories.
Re-running finds them and continues.

**3. Unlink of a lower name.**

1. `dir_link (U_D, N, WH, excl)`. **Commit**, and the only step. Before: old
   view. After: new view.

**4. Unlink of an upper name that covers a lower one.**

1. `dir_link (U_D, N, WH, replace)`. **Commit**, and the only step. The upper
   file and the whiteout swap in one directory rewrite. The file's data goes,
   which is what unlink means.

If no lower layer has the name, the plan is one `dir_unlink`.

**5. rmdir of a merged directory.** The merged view was checked empty under
`mut_lock`, so the upper directory holds only whiteouts and perhaps the
marker.

1. Publish the guard `{(path of D, N)}`. Crash: recovery finds a directory in
   the slot, does nothing, removes the guard. Old view.
2. `dir_rename (U_D/N -> work/#k)`. **Window.** Crash: the slot is absent and
   guarded, so recovery links a whiteout. New view. If the guard is lost too
   (M2 only), the lower directory and the lower names its whiteouts hid show
   again. Nothing is lost; deleted names return. This is the documented
   worst case of the design.
3. `dir_link (U_D, N, WH, excl)`. **Commit.** New view.
4. Remove the guard. Crash before: recovery finds a whiteout, does nothing.
5. Purge `work/#k`: delete its whiteouts and marker, then `rmdir`. Crash:
   left in work, wiped at mount.

Moving the directory out before emptying it matters: deleting its whiteouts
in place would bring lower names back one at a time.

**6. mkdir over a whiteout.**

1. `mkdir work/#k`. Old view.
2. Set the caller's uid, the gid by libdiskfs's rule
   (`hurd/libdiskfs/node-create.c:65-116`), the mode. Old view.
3. Link the opaque marker inside `work/#k`. Old view. The directory is
   opaque before it has a name in upper.
4. Publish the guard `{(path of D, N)}`. Old view.
5. `dir_unlink (U_D, N)`, the whiteout. **Window.** Crash: recovery links a
   whiteout back. Old view; `work/#k` is wiped.
6. `dir_rename (work/#k -> U_D/N, excl)`. **Commit.** New view: an empty
   opaque directory, so the old lower directory stays hidden.
7. Remove the guard.

**7. Rename of a file that exists below** (`D1/a` to `D2/b`). The file is
copied up first by operation 1, outside `mut_lock`; then:

1. `dir_link (U_D2, b, the upper file, replace or excl)`. Crash after: `a`
   and `b` both name the one upper inode. This is the named third state. All
   data is reachable under both names, and `a` shows the current data, not
   the stale lower file.
2. `dir_link (U_D1, a, WH, replace)`. New view.

No guard and no window: both steps are atomic and neither exposes the lower
`a`. A file with no lower name uses one `dir_rename`.

**8. Create over a whiteout.**

1. `dir_mkfile` in `U_D`. Old view.
2. Set the caller's ids, the mode, and the type record for a symlink, device,
   fifo or socket. Old view.
3. `dir_link (U_D, N, replace)`. **Commit.** The whiteout and the new file
   swap in one step.

**Directory rename** (source must be `D_UPPER`, else `EXDEV`) uses the same
pieces: the marker is linked into the source first when the target name
exists below (Linux M6), a guard covers the target slot when a whiteout or a
non-empty upper directory must be removed first, and a guard covers the
source slot when it needs a whiteout afterwards. A crash inside the target
window leaves the target removed and the source in place. The target was an
empty directory, so nothing is lost.

**The work directory** holds `work/` (staging: directories being built,
directories moved out, nothing else) and `guard`. At mount, in order
(`txn_mount`): lock the work directory with a non-blocking exclusive
`file_lock` held for the life of the mount; resolve the guard; wipe `work/`;
run the self-test; create the shared whiteout and marker inodes. The wipe
removes only whiteouts, markers and directories that become empty. A regular
file in `work/` cannot be ours, so it is left and logged. Linux deletes
everything there (research E10); this is stricter because a mistake there
deletes user data.

### F. Misbehaving layers

| Case | Behaviour |
|---|---|
| A layer changed underneath | No name cache, so lookups show the current layers. A node keeps its ports. A cached node whose key now leads to another object is detached and replaced (question A). A cached directory keeps the list of layers it was made with, so a directory that appears in another layer later is not merged in until the node is dropped. In stage 2, a plan step that finds the slot different from what `slot_open` saw fails: `excl` steps with `EEXIST`, reported as `ESTALE` (Linux U4), and `LINK_REPLACE` is used only right after a probe showed a whiteout or a file there. Result: undefined view, no crash, no overwrite of a name the overlay did not just check. |
| A layer RPC fails | `layer_hurd.c` turns every error that is not a Hurd errno into `EIO`. A dead layer therefore gives `EIO` and no hang (**measured**: the squashfs translator under a lower was killed during reads). In a lookup, `PR_ERROR` fails the lookup and never falls through to a deeper layer. In "does lower have the name", an error counts as yes, so a whiteout is made. In a plan, the executor stops; disk holds a crash prefix; memory is changed only if the commit step succeeded. |
| A layer RPC blocks | No timeouts. It blocks under one node lock, or under `mut_lock` for a mutation, which then stalls every mutation. Reads and writes of other open files continue. The client's interrupt cancels the RPC. No leaf lock is ever held across an RPC. |
| Whiteout in the lowest layer | Lookup is negative, readdir hides it. |
| Opaque marker in a lower layer | Stops the merge below that layer; the marker is hidden. |
| Upper and lower overlap | Refused at mount: `layer_ancestry` walks `..` from each root once, and `main.c` compares identities for every pair of upper, work and lowers (Linux E5, E7). |
| Upper or work inside the mount point | Refused. The check needs the node under the mount point, which only `netfs_startup` returns, so `settrans` has been answered when the translator prints the refusal and exits; nothing was served. |
| Lower inside the mount point, or the mount point itself | Works. `main.c` resolves every layer path before `netfs_startup`, so the path reaches the directory under the mount point (caps section 8), not this translator. **Guess:** with a passive translator record, a layer path through the mount point blocks the first lookup. |
| A lower that is another overlay | It is a filesystem like any other. Its inode numbers already carry its own tag in the low bits; ours shifts them by `S` again, which is why the tag is not a fixed top byte. Its whiteouts are invisible to us because it hides them. |
| A directory linked twice or into itself | See question C. |
| A dirent with a bad length or a `/` in the name | `EIO` from `layer_readdir`. An entry with inode 0 is skipped, as glibc's `readdir` skips it. A directory of more than 2^24 records is `EIO`, so a layer that repeats itself forever ends. |
| A symlink that claims more than 4096 bytes, an object with inode 0 or an unknown file type | `EIO` at `layer_hurd.c`. The symlink cap also bounds what libnetfs's lookup copies without a check. |
| Two overlays on one work directory | The second fails at mount on the `file_lock` (Linux only warns, research E6). |

### G. Module map

It is the top comment of `overlayfs.h`. **`layer_hurd.c` is the only module
that issues RPCs to layers.** Pure modules: `merge.c`, `wire.c`, `ino.c`,
and in stage 2 `txn_plan.c`. Shell: `node.c`, `lookup.c`, `readdir.c`,
`io.c`, `main.c`, and in stage 2 `txn_exec.c`, `copyup.c`, `mutate.c`.
`node.c` is the only writer of node layer state.

### H. Test seams

1. **Host unit tests** of the pure modules (`make check`): the `merge_feed`
   rule table, the `dirsnap` builder, `wire_dirent_next` under a seeded
   fuzzer and the address sanitizer, `ino_pack` and the intern table; in
   stage 2 also `recover_decide`.
2. **Host crash matrix.** `txn_plan.c`, `txn_exec.c`, `merge.c` link against
   `layer_model.c`. For every operation, every slot state it accepts, and
   every prefix length: run the prefix, run recovery, compute the merged
   view with `merge.c`, and assert it equals the old view, the new view, or
   the named third state. Then run the whole plan twice. This runs in
   milliseconds and needs no guest. The model is the weak part of this seam,
   so the next seam exists.
3. **Guest fault matrix.** `overlayfs.fault` is the same source with
   `-DOVL_FAULT`, which turns `layer_fault_gate` from an empty inline into a
   counter. `OVERLAYFS_FAULT=exit:N` exits before the Nth changing RPC, and
   `fail:N` makes it return an error. Stage 1 declares the gate and has no
   changing RPC to put it in. The driver runs each operation with n = 1, 2, … until it completes,
   remounts with `overlayfs.static`, and compares the tree to the before and
   after listings with the oracle's `m` function. The gate is the only
   difference between the binaries.
4. **Mount self-test.** The real binary checks the upper filesystem's
   primitives in `work/` at every mount, so a model assumption that is false
   on some filesystem fails at mount and not in an rmdir.
5. **Linux oracle.** One script of operations run on a Linux 7.0 overlay
   mount and on the translator, and the two logs compared, with the listed
   differences. Stage 1 matched the read-only records (**measured**).
6. **Lock assertions** in every build: the thread-local node-lock count
   described in `overlayfs.h` (`node_lock`, `node_lock_adopt`,
   `node_lock_disown`, `node_rele`).
7. **RPC counters.** `make overlayfs.stats` builds the same sources with
   counters of the RPCs sent to layers, printed at exit.

## Stage split

**Stage 1, read-only merge (done).** `main.c` (options, layer roots, overlap
checks), all of `layer.h`'s reading group, `merge.c`, `wire.c`, `ino.c`,
`node.c` with both keys in one index, `ino_of` and the retain ring,
`lookup.c`, `readdir.c`, `io.c` reads with the `io_map`, `ifsock` and
`file_set_size` overrides. `--upperdir` is accepted and is layer 0, read
only. Every mutator returns `EROFS`. Whiteouts and markers are honoured in
every layer. Nodes are born in all five states.

**Stage 2, writes.** Adds `mut_lock`, `cu_lock`, the changing groups of
`layer.h`, `txn_plan.c`, `txn_exec.c`, `copyup.c`, `mutate.c`, `txn_mount`,
and `layer_model.c` with the crash matrix. It adds transitions between
states that stage 1 already has. `struct netnode`, both keys, `gen`,
`detached`, `struct probe`, `struct merge`, `struct dirsnap` and
`struct ovl_open` do not change. The one stage 1 behaviour that changes is
that `node_io` may open `io_rw`.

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
- Stage 2 syncs the guard record and the work directory before a window
  step, to narrow the machine-crash case listed as the worst.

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
- We accept an extra `file_sync` of the parent directory per copy-up in
  exchange for `fsync` of a copied-up file being enough. Its cost is not
  measured.
- We accept four extra RPCs (the guard) on mkdir over a whiteout, rmdir of a
  directory that exists below, and directory renames that touch whiteouts, in
  exchange for a crash there resolving to a legal view.
- We accept that under a machine crash that also loses the guard, a deleted
  lower name can return. Data is never lost in that case.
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
  four RPCs on rare operations.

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
| Stat after lookup | one `io_stat` per component in `netfs_validate_stat` | the probe's stat answers the call libnetfs makes right after the lookup, through a thread-local marker | Missed: saves one RPC per component. The marker is cleared by the next `netfs_validate_stat` or lookup on the thread. One hole: `O_CREAT|O_EXCL` on a name that exists skips libnetfs's stat, so the thread's next `netfs_validate_stat` of that same node is answered from the probe once. |
| Search permission | not specified | checked against `nn_stat` as last filled, with no stat of the directory | Linux checks the overlay inode's attributes, which it does not refresh from a layer either. A client's `io_stat` does stat the layer. |
| Lock-rank count | `node_lock` asserts zero | also `node_lock_adopt` and `node_lock_disown` | Missed: libnetfs locks nodes itself, before and after a callback, so the count has to be told. |
| Parent release | `netfs_node_norefs` releases the parent | in a loop, not a recursion | Missed: a layer decides how deep the tree is. |
| Snapshot builder | `open_build_snapshot` exported from `open.h` | static in `readdir.c` | Narrowed: stage 2's emptiness test will export it. |
| Readdir reply | whole directory | at most 1 MiB per reply | Missed: glibc asks with no size limit, and a snapshot may hold 256 MiB. |
| Entry order | not specified | top layer first | Linux lists the lowest layer first (D4). Nothing depends on it. |
| `ifsock_getsockaddr` | forwarded | forwarded; the node keeps the port in `np->sockaddr` | The reply copies the right, so someone must hold it. |
| Fault gate | `OVL_FAULT_AT`, `OVL_FAULT_ERRNO` | `OVERLAYFS_FAULT=fail:N` or `exit:N`; declared only | Synthesis decision. |
| RPC counters | none | `overlayfs.stats`, `stats.h` | To measure what a lookup costs. |
| Stage 2 declarations | in `layer.h` and `node.h` | in `stage2/` | `layer.h` and `node.h` declare what exists. |

## libnetfs defaults

What each library default or callback does in stage 1.

| Call | Behaviour |
|---|---|
| `netfs_attempt_statfs` | The numbers of the top layer's filesystem (the upper if there is one), with `ST_RDONLY`, `f_type` `FSTYPE_MISC`, `f_fsid` the translator's pid and `f_namelen` 255. |
| `io_select` | The library default: always ready. Fifos and devices are served by the translators libnetfs starts on them, not by the overlay. |
| `file_lock`, record locks | The library's, on the overlay node, not forwarded. Two upper names of one inode are one node, so they share a lock (**measured**). Locks are invisible to users of the layers. |
| `file_chflags` | `EROFS`. Stage 2 must never forward the high 16 bits: libdiskfs leaks the node lock on them. |
| `file_getcontrol` | The library default: the owner of the root, uid 0, or the translator's own uid. |
| `file_get_storage_info` | The library default, `STORAGE_NETWORK`. Not forwarded. |
| `file_sync`, `file_syncfs` | Succeed and do nothing; stage 1 writes nothing. |
| `dir_notice_changes`, `file_notice_changes` | The library default, `EOPNOTSUPP`. |
| `netfs_append_args` | Prints `--lowerdir`, `--upperdir` and `--workdir` as given, so `fsysopts` shows them. There are no run-time options. |
| Shutdown | `fsys_goaway` syncs through `netfs_attempt_syncfs`, which cannot fail, so a goaway is never left with RPCs inhibited. A busy mount answers `EBUSY` and keeps serving (**measured**). |
| Access times | Ports that read are opened with `O_NOATIME`. The overlay sends no time change. A lookup in an ext2fs directory still lets ext2fs update that directory's atime by its own rule. |
| `st_nlink` | The real object's count; 1 for a directory merged from more than one layer, as Linux. |
| `st_dev` | The translator's pid, one value for every node. A fifo or a node with a passive translator is answered by the translator started on it, as on every Hurd filesystem. |
| `st_fstype` | `FSTYPE_MISC`. |
| `st_blocks`, `st_blksize`, times, owner, mode | The real object's: the upper one if present, else the topmost lower. |
| `file_set_translator` | Passive: `EROFS`. Active: the library's own, which touches no layer. |
| `file_exec` | The library's. It honours the setuid and setgid bits a layer reports. |

## Open questions and risks

- Is `dir_link` with `excl` off acceptable as a load-bearing primitive when
  it is code-read and not measured? The self-test checks it at every mount,
  and a guest probe of link-replace over a file and over a 0:0 device should
  be the first thing run. If it fails on some upper filesystem, the fallback
  is to link the object into `work/` and `dir_rename` it over the slot, which
  costs one more step and no new idea.
- Does libdiskfs keep rename and link durable in the order issued, on this
  fork with its journal calls (`hurd/libdiskfs/dir-link.c:46`)? If it does,
  M2 reduces to M1 and the "guard lost" case disappears. Not investigated.
- Should the overlay refuse to start when the translator is not root? It
  cannot give new files to other users then. Linux has no equivalent.
- Should a read-only overlay with one lower be allowed? Linux refuses it
  (research E1). This design allows it because it is useful for testing
  stage 1.
- What should a lower file named `.wh.<something>` do? Here it is an
  ordinary visible file, unless it is exactly `.wh..wh..opq`.
- Is 256 MiB the right snapshot budget for a 2 GiB guest?
- The cost of a lookup is measured (tradeoffs, first item). `ls -l` of a
  5,000-entry directory took 0.36 s through the overlay on an ext2 upper
  against 0.08 s on ext2fs itself, and 0.34 s on a squashfs lower against
  0.20 s on the squashfs mount (**measured**, one guest, three runs each).
  Two cheaper shapes were not taken because each caches something a layer
  could contradict: remembering that a directory has no opaque marker, and
  answering the `io_stat` that follows a lookup from the probe's stat.

## Next implementation step

Stage 2. Start with `layer_model.c` and the planners of `stage2/txn.h`,
because the crash matrix runs on the host before any upper directory is
touched.
