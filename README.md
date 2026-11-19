# overlayfs

`overlayfs` is a GNU Hurd translator that shows several directories as one
tree, with the behaviour of the Linux overlayfs driver: an upper directory
on top of read-only lower directories. Its main use is a view over a
read-only image, such as a squashfs mount. It is built on libnetfs.

```
settrans -a /mnt/img /hurd/squashfs -T file /srv/base.squashfs
settrans -a /mnt/ro /hurd/overlayfs --lowerdir=/layers/top:/mnt/img
```

## Status

This is stage 1 of 2: the merged view, read-only. The translator merges
directories, honours whiteouts and opaque directories in every layer, and
serves reads, `mmap`, program execution, symlinks, device nodes, fifos and
sockets. Every call that would change a file fails with `EROFS`. With
`--upperdir` the upper directory is shown on top and is never written.

Stage 2 adds writes: copy-up, whiteouts, rename. Its design is in
[DESIGN.md](DESIGN.md) and its headers are in `stage2/`. None of it is
implemented.

The stage 1 behaviour was checked in a Hurd guest against a log of the same
operations on Linux 7.0 overlayfs. No test suite in this repository runs in
a guest yet; hurdkit's `make overlayfs-test` is being written for that.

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

`make check` builds the modules that have no Hurd header in them (the merge
rules, the directory entry parser, inode numbering) with the host compiler
and the address sanitizer, and runs their tests, including 100,000 fuzzed
directory buffers.

`make overlayfs.stats` builds a third binary that counts the RPCs it sends
to the layers and prints the counts when it exits.

The linker warns that libnetfs's `file-exec.o` requires an executable
stack. The warning comes from libnetfs.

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
| `--upperdir=DIR` | The upper directory, on top of every lower. Needs `--workdir`. |
| `--workdir=DIR` | A directory on the same filesystem as the upper directory, for stage 2. Stage 1 checks it and does not use it. |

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
- the upper or work directory is inside the mount point. This check runs
  after `settrans` has returned, because the translator learns its mount
  point only when it starts serving. `settrans` reports success, the
  message goes to the translator's standard error, and the translator
  exits without serving anything.

## How names are merged

For each name the translator asks the layers from the top down.

- A file, symlink, device, fifo or socket ends the search. It hides
  everything of that name below.
- A directory merges with the directories of that name below it, until a
  layer holds something else under that name.
- A **whiteout** is a character device with device number 0:0, the form
  Linux writes. It makes the name absent and hides everything below.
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

## Differences from Linux

Stricter than Linux, on purpose:

| Case | Linux 7.0 | This translator | Why |
|---|---|---|---|
| A whiteout in a directory that exists in one layer only | `ls` lists it, `stat` says it is absent | Hidden from both | One rule for lookup and listing. |
| Overlapping layers | Some cases only warn | Refused | Two layers that share files have no defined view. |
| An entry named `.wh..wh..opq` | An ordinary file | Never shown, in any layer | It is the opaque marker. |

Not the same as Linux:

| Case | This translator |
|---|---|
| An upper directory written by Linux | Whiteouts are read. Opaque directories are not: Linux stores that flag, and redirects and metacopy, in `trusted.overlay.*` attributes the Hurd cannot read. |
| One lower directory and no upper | Allowed. Linux needs two lowers for a read-only overlay. |
| `redirect_dir`, `index`, `metacopy`, `xino`, `nfs_export`, `verity`, data-only lowers, `userxattr`, `uuid`, `volatile` | Not implemented. These are off by default on Linux or rarely used. |
| Inode numbers | The layer's number shifted left, with the layer's index in the low bits. Linux shows the layer's number unchanged when all layers are on one filesystem. |
| `st_dev` | The translator's process id, as for every Hurd translator. It changes at each mount. |
| Order of names in a listing | Top layer first. Linux lists the lowest layer first. |
| Active translators inside a layer | Not crossed: the translator sees the node under them. A passive translator record in a layer is started on the overlay's node when the name is opened. |
| A layer changed while mounted | Undefined on Linux too. Here a lookup always shows the layers as they are; a directory that was already walked keeps the list of layers it was made with until it has been unused for a while. |

## Known limits

- **Read-only.** See [Status](#status).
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
- **A layer that stops answering** blocks the calls that need it; there are
  no timeouts. A layer whose translator has died gives `EIO` at once, and
  the overlay can still be unmounted. A name in a merged directory then
  fails too, because the translator never shows a merge with a layer
  missing.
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

## Source layout

`overlayfs.h` holds the module map and the lock order. In short:
`layer_hurd.c` is the only file that sends an RPC to a layer and it checks
every reply; `merge.c`, `wire.c` and `ino.c` are pure and tested on the
host; `node.c` keeps the node cache; `lookup.c`, `readdir.c` and `io.c`
are the libnetfs callbacks and the four server routines the translator
replaces; `main.c` parses options and checks the layers before it starts.

## License

GNU General Public License, version 2 or (at your option) any later
version. See [LICENSE](LICENSE). The code is original; the Linux driver was
read for behaviour only.
