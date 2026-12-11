# overlayfs

`overlayfs` is a GNU Hurd translator that shows several directories as one
tree, with the behaviour of the Linux overlayfs driver: one writable upper
directory on top of read-only lower directories. Its main use is a
writable view over a read-only image, such as a squashfs mount. Every
change goes to the upper directory; the lower directories are never
written. It is built on libnetfs.

```
settrans -a /mnt/img /hurd/squashfs -T file /srv/base.squashfs
settrans -a /mnt/rw /hurd/overlayfs --lowerdir=/mnt/img \
    --upperdir=/var/ovl/upper --workdir=/var/ovl/work
settrans -a /mnt/ro /hurd/overlayfs --lowerdir=/layers/top:/mnt/img
```

## Status

Both stages are implemented. The translator merges directories, honours
whiteouts and opaque directories in every layer, and serves reads, `mmap`,
program execution, symlinks, device nodes, fifos and sockets. With
`--upperdir` and `--workdir` it also takes writes: a file is copied to the
upper directory when it is first opened for writing or has an attribute
changed, a removed lower name is covered by a whiteout, and create, mkdir,
link, symlink, mknod, rename and their kin work as on Linux overlayfs in its
default configuration. Without an upper directory every call that would
change a file fails with `EROFS`.

The behaviour was checked in a Hurd guest by hurdkit's `make
overlayfs-test`, which runs the same scenarios on Linux 7.0 overlayfs and
on the translator and compares the logs. [What was measured](#what-was-measured)
has the results.

## Build

The build cross-compiles for x86_64-gnu against an installed prefix. The
prefix must hold the cross compiler, `mig`, glibc, and these Hurd libraries
with their headers: libnetfs, libfshelp, libiohelp, libports, libihash,
libshouldbeinlibc, and libhurdbugaddr. To build `overlayfs` and
`overlayfs.static`, run:

```
make
```

| Variable | Default | Meaning |
|---|---|---|
| `HURD_PREFIX` | `$(HOME)/opt/x86_64-gnu` | The cross prefix. |
| `CC` | `$(HURD_PREFIX)/bin/x86_64-gnu-gcc` | The cross compiler. |
| `MIG` | `$(HURD_PREFIX)/bin/mig` | The Mach interface generator. |
| `HOSTCC` | `cc` | The compiler for `make check`. |
| `CFLAGS` | `-g -O2` | Optimization and debug flags. |

hurdkit's toolchain installs the prefix in `~/opt/x86_64-gnu`, and its
`libnetfs` target installs libnetfs there.

`make` also builds `overlayfs-fault.static`, the same sources with a fault
hook for hurdkit's fault sweep: `OVERLAYFS_FAULT=fail:N` in its environment
makes the Nth change to a layer after the mount fail, and `exit:N` makes
the translator exit there. `overlayfs.static` does not contain the hook.

`make check` runs two host programs. `tests/check` builds the modules that
have no Hurd header in them (the merge rules, the directory entry parser,
inode numbering) with the address sanitizer and runs their tests, including
100,000 fuzzed directory buffers. `tests/crash` is the crash matrix: it
runs the code that plans and executes every change to the upper directory
against an in-memory filesystem, stops it before each step, and checks what
the next mount shows. See [What a crash can leave](#what-a-crash-can-leave).
`python3 tests/mutants.py` breaks that code in 37 places and checks that
the matrix notices each.

`make overlayfs.stats` builds a binary that counts the RPCs it sends to the
layers and prints the counts when it exits. `make
overlayfs-red-nocopyup.static overlayfs-red-nowhiteout.static` builds two
translators that are wrong on purpose, for proving that a guest test can
fail.

The linker warns that libnetfs's `file-exec.o` requires an executable
stack. The warning comes from libnetfs.

`make deb` (which runs `scripts/make-deb.sh`, also runnable directly)
builds a Debian binary package for `hurd-amd64` (the arch of
the hurd-1 toolchain image) holding the dynamic translator at
`/hurd/overlayfs`, stripped, with its `README.md` and `LICENSE` as
`/usr/share/doc/overlayfs/`.  The package is named
`overlayfs_<version>-1_hurd-amd64.deb` and declares no helper scripts,
because a Hurd translator needs none: nothing is started at boot.  Its
`Depends` names `hurd-libs0.3` and `libc0.3`, the packages that hold the
libraries the dynamic binary links against on a Debian GNU/Hurd system;
there is no `dpkg-shlibdeps` for a GNU/Hurd ELF on the build host, so the
list is written by hand.  The version is `PKG_VERSION` (`0.1`) with a
`+git<date>.<commit>` suffix when the tree is dirty, so a development
package never looks like a release one; pass `PKG_VERSION=` to override
it.  Install it in the guest with `dpkg -i` and mount as below.  The
static binary stays useful for a bare copy onto a system without the
Hurd libraries installed.

## Use

Copy `overlayfs.static` to `/hurd/overlayfs` on the Hurd system.
`overlayfs` is the same translator linked against the Hurd's shared
libraries.

```
settrans -a MOUNTPOINT /hurd/overlayfs --lowerdir=DIR[:DIR...] \
    [--upperdir=DIR --workdir=DIR]
```

| Option | Meaning |
|---|---|
| `--lowerdir=DIR[:DIR...]` | The lower directories. The leftmost is on top. Write a `:` inside a name as `\:`. At most 250. Required. |
| `--upperdir=DIR` | The upper directory, on top of every lower. It takes every change. Needs `--workdir`. |
| `--workdir=DIR` | A directory on the same filesystem as the upper directory and outside it. The translator builds new directories there before it moves them into place, and keeps a small record there while an operation that cannot be done in one step is under way. Use one work directory per upper directory, and leave its contents alone. |
| `--layer-timeout=SECONDS` | Bound each RPC into a layer to SECONDS; a handler still inside its RPC past the bound is interrupted server-side and the call fails `ETIMEDOUT` (best-effort; a server that cannot dispatch the interrupt stays wedged). 0 (default) = no bound. |

Run the translator as root. It acts on the layers with its own identity
and checks each caller against the merged view itself, so only as root can
it give a new file to the user who made it.

Do not change the upper or the work directory behind a mounted overlay.
Nothing crashes if you do, but what the overlay then shows is undefined, as
on Linux. The lower directories may not change either.

`fsysopts MOUNTPOINT` prints the options back. To unmount, run
`settrans -g MOUNTPOINT`. If a fifo or a passive translator inside the
overlay was opened, a translator runs on that node and holds the mount;
use `settrans -gR`.

A lower directory may be a mount point of another translator, the mount
point of the overlay itself (the directory under it), or another overlayfs
mount.

The translator refuses to start, with one line on standard error, when:

- no `--lowerdir` is given, or more than 250 directories are;
- `--upperdir` is given without `--workdir`, or the reverse;
- a layer or the work directory is not a directory or cannot be opened;
- the work directory is on another filesystem than the upper directory;
- any two of the upper, work and lower directories are the same directory,
  or one is inside another;
- the upper or the work directory is in use by another overlayfs (Linux
  only warns);
- the record in the work directory of an interrupted operation cannot be
  read or acted on;
- the upper or work directory is inside the mount point. This check runs
  after `settrans` has returned, because the translator learns its mount
  point only when it starts serving. `settrans` reports success, the
  message goes to the translator's standard error, and the translator
  exits without serving anything.

If the filesystem of the upper directory cannot do what the overlay needs
(make a 0:0 character device, replace a name by a link in one step, move a
directory between parents), the translator says which of these failed and
mounts read-only. It tests them in the work directory at every mount.

## How names are merged

For each name the translator asks the layers from the top down.

- A file, symlink, device, fifo or socket ends the search. It hides
  everything of that name below.
- A directory merges with the directories of that name below it, until a
  layer holds something else under that name.
- A **whiteout** is a character device with device number 0:0, the form
  Linux writes. It makes the name absent and hides everything below.
  An OCI `.wh.<name>` entry is also a whiteout of `<name>`, by name
  alone: it hides `<name>` in the layers below the one holding the
  marker (a marker in a lower layer never hides a name a higher
  layer holds), the file behind it is never shown, and a directory
  of that name is ordinary. A `.wh.<name>` in the upper directory
  is converted to a character-device whiteout the first time a
  write passes its checks over that slot.
- An **opaque directory** is a directory that holds an entry named
  `.wh..wh..opq`. Directories below it are not merged into it.

Linux marks an opaque directory with the `trusted.overlay.opaque` extended
attribute. The Hurd has no call that stores such an attribute, so this
translator uses the marker entry, the convention of aufs and of OCI image
layers.

Layers are asked on every lookup. The translator caches no names, so it has
nothing that can go out of date. That costs RPCs: a file found in the top
layer costs 2, and a directory present in two layers costs 5. `ls -l` of a
5,000-entry directory took 0.36 s through the overlay on an ext2fs upper
directory, against 0.08 s on ext2fs itself, and 0.34 s on a squashfs lower,
against 0.20 s on the squashfs mount (one guest, three runs each).

## How writes work

- **Copy-up.** Opening a lower file for writing, or with `O_TRUNC`, copies
  it to the upper directory first; so do `chmod`, `chown`, `utimes`,
  `truncate`, `link` and `rename`. The copy has the file's data, mode,
  owner, group and times; blocks of zeros stay holes where the upper
  filesystem has holes. With `O_TRUNC` no data is copied. The copy is built
  with no name, synced, and then linked, so a half-made copy is never
  visible, and a copy that fails (no space, an interrupted call) leaves
  nothing behind. The directories above the file are made in the upper
  directory first, empty, with the lower directories' attributes. Device
  nodes, fifos and sockets are not copied when they are opened.
- **Open files.** A descriptor opened before the copy reads the copy from
  its next call on. A mapping made before the copy stays on the lower file.
- **Removal.** Removing a name that exists in a lower directory leaves a
  whiteout in the upper directory. A directory can be removed when the
  merged view of it is empty.
- **Creation over a removed name.** A new file replaces the whiteout in one
  step. A new directory is made opaque, so the removed directory's old
  contents stay hidden.
- **Rename.** A file moves in the upper directory; if its old name exists
  below, a whiteout takes that name. A directory that exists in a lower
  directory cannot be renamed: `rename` fails with `EXDEV`, and `mv` then
  copies it. A directory made in the upper directory can be renamed.
- **Hard links.** `link` copies the file up first. A lower file with
  several names becomes a separate file under the name that was written.
  Only the owner of a file, root, or a caller who may both read and write
  it may link it (see [Differences from Linux](#differences-from-linux)).
- **Inode numbers** stay the same across a copy-up while the overlay is
  mounted, except for a lower file with several names.
- **Permissions.** The caller is checked against the merged view: write and
  search permission on the directory, the sticky bit, ownership for
  `chmod`, `chown` and `utimes`. A caller who may not search a directory
  gets `EACCES` from every call on a name in it, whether the name exists
  or not. A call that is refused changes nothing in the upper directory:
  every check is made before a file is copied up. A new object belongs to
  the caller; its
  group is the caller's, or the directory's if that is setgid. `chown`, and
  a write by a caller who is not root, drop the setuid and setgid bits.

## What a crash can leave

A change to the upper directory is a short list of steps, each a single
call to the upper filesystem. The lists are in `txn_plan.c`, and
[DESIGN.md](DESIGN.md) section E reads them one by one. After the
translator dies at any point, and after the machine loses power at any
point, the next mount shows one of:

- the tree as it was before the operation, or
- the tree as it is after it.

No deleted name comes back, and no file is left with half its data. The
overlay does not sync a plain create, unlink or rename, just as the
filesystem underneath does not, so a power loss may undo the last few of
those; use `fsync` or `sync` as on any filesystem. `fsync` on a file in the
overlay reaches the upper file, and is enough to keep the data of a file
that was copied up.

There is one exception after a power loss, and the overlay has it from the
upper filesystem. A rename from one directory to another is one rename in
the upper filesystem for every directory, and for a file whose old name
exists in no lower layer. A filesystem that writes each directory on its
own, as ext2fs does, can keep the new name and the old one, or lose both:
then the file or the directory is gone, as it would be on that filesystem
without an overlay. If the rename replaced an empty directory, that one
can be gone as well, so that neither name shows anything. Sync the two
directories, or the filesystem, after a rename you cannot afford to lose. A rename inside one directory, and the
rename of a file whose old name exists in a lower layer, do not have this
state.

At mount the translator finishes or rolls back an operation that was
interrupted, using the record in the work directory, and removes what it
had staged there. It removes only what it can tell is its own; a file of
yours found there is left, with a message. After a power loss, check the
upper filesystem (`fsck`) before you mount the overlay, as before any use
of it. If the translator still finds a directory of the upper directory
that also has a name in the work directory, which only a torn rename can
leave, it says which, changes neither, and mounts read-only; mount again
after the check. It cannot find every such directory: it sees one that an
interrupted operation recorded, and one whose `..` no longer names the
work directory. One that it does not see is removed from the work
directory, and its name in the upper directory is left broken until the
filesystem is checked. Such a directory is new or empty, so no file is
lost, but a lower directory of that name is hidden. The check before the
mount is what prevents this.

If a step fails in the middle (the upper filesystem is full, or gives an
error), the translator undoes the steps before it. If an undo fails as
well, or a step fails after the point of no return while the record in the
work directory is still needed, it stops taking writes (`EROFS`) until it
is mounted again, which runs the same recovery.

`make check` proves these claims against a model of the upper filesystem,
and hurdkit's fault sweep repeats them in a guest with
`overlayfs-fault.static`.

## Differences from Linux

Stricter than Linux, on purpose:

| Case | Linux 7.0 | This translator | Why |
|---|---|---|---|
| A whiteout in a directory that exists in one layer only | `ls` lists it, `stat` says it is absent | Hidden from both | One rule for lookup and listing. |
| Overlapping layers | Some cases only warn | Refused | Two layers that share files have no defined view. |
| An entry named `.wh..wh..opq` | An ordinary file | Never shown, in any layer, and it cannot be created (`EPERM`) | It is the opaque marker. |
| A second overlay on the same upper or work directory | A warning | Refused | Two writers of one upper directory corrupt each other. |
| An upper filesystem that lacks a needed operation | Mounts; some operations fail later with `EIO` or `EXDEV` | Mounts read-only and says why | The failure shows at mount, not in an `rmdir`. |
| The work directory at mount | Emptied | Only the overlay's own leftovers are removed | A mistake there would delete a user's file. |
| `link` of a file the caller does not own | Allowed unless `fs.protected_hardlinks` is 1, which the distributions set | Always as with `fs.protected_hardlinks=1`: only the owner and root, or a caller who may read and write a regular file that is not setuid or setgid-executable; else `EPERM` | A link to a lower file copies it up, and a user must not make the overlay copy a file he cannot read. |
| A name with a `/` in it, in an RPC that takes one name (`dir_mkdir`, `dir_link`, `dir_rename` and the like; no libc sends one) | Cannot be expressed | `EINVAL`; trailing slashes are taken off as a libc leaves them on | The layers would resolve such a name themselves. |

Not the same as Linux:

| Case | This translator |
|---|---|
| An upper directory written by Linux | Whiteouts are read. Opaque directories are not: Linux stores that flag, and redirects and metacopy, in `trusted.overlay.*` attributes the Hurd cannot read. |
| One lower directory and no upper | Allowed. Linux needs two lowers for a read-only overlay. |
| `redirect_dir`, `index`, `metacopy`, `xino`, `nfs_export`, `verity`, data-only lowers, `userxattr`, `uuid`, `volatile` | Not implemented. These are off by default on Linux or rarely used. So `chmod` of a large lower file copies all of it, as on Linux by default. |
| Inode number of a copied-up file after a remount | The upper file's own. Linux keeps the lower number in an attribute the Hurd cannot store. |
| Removing a file from a sticky directory that another user owns | `EACCES`. Linux gives `EPERM`. The Hurd's own filesystems give `EACCES` too. |
| `mknod` of a device by a user who is not root | Allowed, as on the Hurd's own filesystems; Linux gives `EPERM`. The node is the user's, and a translator set on it runs as its owner. A character device 0:0 is refused for everyone (`EPERM`): it is a whiteout. |
| `open` of a directory with `O_TRUNC` | `EINVAL`, as on the Hurd's ext2fs. Linux gives `EISDIR`. |
| `open` with `O_CREAT` of a symlink whose target does not exist | `ENOENT`, as from every libnetfs translator. Linux and the Hurd's ext2fs create the target. |
| Timestamps | Whole seconds on an ext2fs upper, as ext2fs keeps them. Linux keeps nanoseconds. |
| `touch` by a caller with write permission who is not the owner | Refused, as on the Hurd's own filesystems. |
| Inode numbers | The layer's number shifted left, with the layer's index in the low bits. Linux shows the layer's number unchanged when all layers are on one filesystem. |
| `st_dev` | The translator's process id, as for every Hurd translator. It changes at each mount. |
| Order of names in a listing | Top layer first. Linux lists the lowest layer first. |
| Active translators inside a layer | Not crossed: the translator sees the node under them. A passive translator record in a layer is started on the overlay's node when the name is opened. |
| A layer changed while mounted | Undefined on Linux too. Here a lookup always shows the layers as they are; a directory that was already walked keeps the list of layers it was made with until it has been unused for a while. |

## Known limits

- **One writer at a time.** Every change of a name is done under one lock.
  Reads, writes to open files, and the copying of file data are not.
- **Removing a directory, or renaming onto one,** reads it under that lock
  until the first visible entry. A directory that is empty because every
  lower entry in it was removed is read whole (one whiteout per entry), and
  a lower filesystem that does not answer holds every change of a name
  until it does.
- **Races were tested on one processor only**; the guest kernel has no
  second one.
- **A tmpfs upper directory.** The Hurd's tmpfs fills holes, does not
  update a directory's modification time when an entry is added or removed,
  and on the system this was tested on stops the kernel when a file is cut
  to a shorter length that is not zero (with or without the overlay).
- **File flags** (`chflags`) are not copied up, and the high flag bits are
  refused.
- **Names longer than 255 bytes** cannot be listed or looked up. The Hurd's
  directory entry holds an 8-bit length.
- **Device numbers** with a major above 255 or minor bits 8 to 15 cannot be
  shown by any Hurd translator.
- **Symlink targets longer than 4096 bytes** in a layer give `EIO`.
- **A directory with more than 2^24 entries in one layer** gives `EIO`.
- **Listing memory.** Each open directory holds a snapshot of its merged
  listing until it is closed, about 40 bytes plus the name per entry. All
  snapshots share a budget of 256 MiB; past it a listing fails with
  `ENOMEM`.
- **Listing a directory on a filesystem that reports no entry types**
  (ext2fs, tmpfs) costs a lookup and a stat per entry, because a whiteout
  can only be told from a file by its device number. squashfs reports
  types, so only its character devices cost that.
- **A layer that stops answering** blocks the calls that need it, unless
  `--layer-timeout=SECONDS` is given: each RPC into a layer is then
  bounded by a watchdog that interrupts the layer server-side past
  the bound, and the call fails `ETIMEDOUT` (a lookup reports `EIO`
  through the usual probe-error path). Best-effort: a server that
  cannot dispatch the interrupt while wedged stays wedged. Dead
  translators already fail `EIO` at once, with or without the bound,
  and the overlay can still be unmounted. A name in a merged
  directory then fails too, because the translator never shows a
  merge with a layer missing.
- **Access times.** The translator reads with `O_NOATIME` and never sets a
  time. ext2fs itself updates a directory's access time when a name is
  looked up in it, by its relatime rule, and the translator cannot prevent
  that.
- **`$ORIGIN` in a program's run path** resolves relative to the root of
  the translator that holds the program. This is a fault of the Hurd's
  exec path and shows on a squashfs mount as well. `LD_LIBRARY_PATH` and
  absolute run paths work.
- **A running fifo or passive translator** on an overlay node keeps
  `settrans -g` from succeeding, as on other Hurd filesystems. Use
  `settrans -gR`.
- **Locks** taken through the overlay are not seen by programs that open
  the layers directly.

## What was measured

On a Hurd x86_64 guest (QEMU, one processor), with the upper directory on
ext2fs unless a row says otherwise.

**Crash matrix, on the host** (`make check`, about twelve seconds). 2,050
plans over 12 operations and 48 states of each name. Stopped before every
layer mutation and every sync: 26,274 translator deaths, 180,000
interrupted recoveries, 122,458 machine deaths with a subset of the
unsynced changes lost (each once with a rename between two directories
whole or missing, once with its two halves lost separately), 1,324,424 of
those with a second death inside the recovery, 48,448 injected failures,
58,955 machine deaths after a failure that left the record in the work
directory, and 39,752 after a recorded operation, one more operation on
the same names and a lost removal of the record. Every one ends in the
tree before the operation or the tree after it, or, for the one rename
described under [What a crash can leave](#what-a-crash-can-leave), in what
the upper filesystem's own rename leaves.

**Against Linux 7.0 overlayfs, in the guest** (hurdkit's `make
overlayfs-test`; every scenario is run on Linux and on the translator and
the logs are compared). With the upper directory on ext2fs, over one or two
ext2fs lowers, a squashfs lower, a lower with whiteouts and an opaque
directory, and an upper that already holds whiteouts: every row agrees, for
reading, copy-up, removal, rename, creation and the permission checks as an
unprivileged user; the upper directory holds whiteouts and opaque
directories where Linux's does; the view is the same after a remount; the
lowers are byte for byte unchanged; a copy-up that does not fit leaves no
partial file; eight processes writing for 60 seconds leave a consistent
tree. With the upper directory on tmpfs four rows differ, only in the
modification time of directories, which the Hurd's tmpfs does not update;
and the copy-up row cannot run to its end on the test system, because a
shrinking truncate on that tmpfs stops the kernel, with or without the
overlay.

**Fault sweep, in the guest** (`overlayfs-fault.static`). For 24 single
calls (symlink, link, mkfifo, mkdir, rename of files and directories,
unlink, rmdir, mkdir over a removed directory, open for writing, open with
`O_TRUNC`, chmod, utimes of a sparse file, chown of a symlink, chmod of a
fifo), each layer mutation in turn was made to fail, and separately the
translator was made to exit there: 490 cases, of which 442 injected a
fault. After the next mount the tree was the one before the call or the
one after it in 432. In the other 10, all in a rename of a lower file that
has a second hard link, the tree was the one before the call except that
the file had been copied up, which shows as its link count (2 becomes 1,
as on Linux, which does not undo a copy-up either). In 61 of the 432 the
only trace of the interrupted call was the same kind: parent directories
that had been copied up, with their link count and modification time.

**Cost of a copy-up.** A 100 MiB file from a squashfs lower:

| Upper | `cp` of the file | `cp`, then `fsync` | Copy-up on open |
|---|---|---|---|
| ext2fs | 0.44 s | 6.8 s | 7.2 s |
| tmpfs | 0.25 s | | 0.20 s |

The copy itself takes 0.47 s; the other 6.8 s is the upper filesystem
writing the file out, which the overlay asks for before it gives the copy
its name. That sync is the limit, and it is what makes a crash unable to
leave half a file.

**Cost of a create and an unlink.** 1,000 empty files, median of seven
rounds: 0.37 s to create and 0.35 s to unlink through the overlay (0.38 s
and 0.34 s when measured again after the review fixes, five rounds), against
0.29 s and 0.29 s in a bare ext2fs directory. The difference is the
overlay's extra RPCs per file: a probe of each layer, and the owner, mode
and author of the new file set one by one before it is linked.

**Cost of the syncs that keep staged directories whole.** A mkdir, a
directory copy-up, a mkdir over a removed name and the rmdir of such a
directory each send one RPC more than before the fixes of the first
review (6, 12, 17 and 13 to the upper filesystem, counted with
`overlayfs.stats`). In time that is no measurable difference: 1,000
mkdirs took 1.71 s (range 1.71 to 1.74 over five rounds) against 1.72 s
(1.69 to 1.74) before, and a mkdir over a removed name 6.4 ms both
before and after.

**Emptiness test.** `rmdir` of a directory with 20,000 entries in a lower
layer answers `ENOTEMPTY` in 1 ms, and the longest create+unlink in
another directory meanwhile took 3 ms. Before the test stopped at the
first visible entry these were 0.27 s and 0.3 to 0.5 s.

**Also tried in the guest.** 33,000 lower files removed through the
overlay on an ext2fs upper, where one inode takes 32,000 links: the
whiteouts are on two inodes, the directories list empty, files can be
created over them and removed again, six of the directories can be
removed, and after a remount nothing is back. The squashfs translator
under the lower killed when a fifth of a 100 MiB copy-up was written: the
open fails with `EIO`, upper holds no file of that name, the space is free
again, the work directory is empty, and after both are mounted again the
file reads whole from the lower. 31 hand-made records in the work
directory: the 22 malformed ones (among them paths with `..`) stop the
mount with a message and change nothing; the 9 well-formed ones do what
the three recovery rules say to the names they give and nothing else.
Raw RPCs with a name such as `aaa/bbb` or `../x`, as an unprivileged
user: `EINVAL`, and nothing is made anywhere.

**Memory.** After 4,000 mixed operations (create, rename, unlink, mkdir,
rmdir, symlink) the translator had 22,984 bytes allocated at exit; after
100,000 it had 25,144.

## Source layout

`overlayfs.h` holds the module map, the lock order, and what each libnetfs
callback holds when it is entered. In short: `layer_hurd.c` is the only
file that sends an RPC to a layer and it checks every reply; `merge.c`,
`wire.c` and `ino.c` are pure and tested on the host; `txn_plan.c` turns an
operation into a list of steps and `txn_exec.c` runs it, undoes it and
recovers it, both tested on the host against `tests/layer_model.c`;
`node.c` keeps the node cache and the lock that serialises changes;
`copyup.c` brings an object into the upper directory; `mutate.c`, `io.c`,
`lookup.c` and `readdir.c` are the libnetfs callbacks and the four server
routines the translator replaces; `main.c` parses options, checks the
layers, runs the recovery before it starts, and supplies the demuxer.

## License

GNU General Public License, version 2 or (at your option) any later
version. See [LICENSE](LICENSE). The code is original; the Linux driver was
read for behaviour only.
