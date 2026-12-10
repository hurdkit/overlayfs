/* node.h - Node identity, the node cache, and the node state machine.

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

/* node.c is the only writer of struct netnode's layer state.  Other
   modules read it under the node lock.

   IDENTITY
   ========

   A node is found by exactly one of two keys at any time:

     KEY_UPPER  the object exists in upper.  Key: its inode number in
		the upper filesystem.  Two hard links in upper are one
		key, so one node.  A rename in upper does not change the
		inode, so the key survives.
     KEY_LOWER  the object exists only in lower layers.  Key: (parent
		node pointer, name).  This key cannot go stale, because
		the path of an object that is not in upper cannot change
		while mounted: stage 2 refuses to rename a directory that
		exists in a lower layer, and renaming a file copies it up
		first, which makes it KEY_UPPER.

   The root is neither; netfs_root_node holds it.

   No name cache.  A lookup asks the layers every time and uses the
   cache only to answer "which node is this object".  The layers are the
   single source of truth for names; nothing has to be invalidated.
   Finding a dropped node again: repeat the lookup.

   INODE NUMBERS
   =============

   One function, ino_of (layer, real_ino), is used by io_stat,
   io_identity and readdir, so d_ino equals st_ino by construction, and
   readdir never creates a node to learn a number.  The layer is that of
   the topmost object of the name; for a merged directory that is its
   upper directory.  See ino.h for the packing.

   st_ino survives copy-up through the origin map (upper real_ino and
   generation -> the number the object had), which ino_of consults for
   layer 0.  An entry lives until the upper object is removed through
   the overlay, or until its number is seen with another generation.

   NODE STATE MACHINE
   ==================

   kind      state      upper  lowers   meaning
   non-dir   F_LOWER    no     1        only in a lower layer
   non-dir   F_UPPER    yes    0        in upper
   dir       D_LOWER    no     1..n     only in lower layers
   dir       D_MERGED   yes    1..n     upper directory over lower ones
   dir       D_UPPER    yes    0        upper only, or opaque

   plus one flag, valid in every state:
   detached  the node has no name in the overlay any more.  A detached
	     node is in no index.  A node is detached when a layer was
	     changed underneath it, and on unlink, rmdir and rename over
	     it.  The flag is written and read under the node's own lock.
	     A detached directory refuses lookup, readdir and every
	     mutation with ENOENT, as Linux does for a dead directory:
	     otherwise the names its removed upper directory hid would
	     show again, and a create would link into a removed directory.

   Whiteout and opaque are not node states.  A whiteout is a name with
   no node (lookup is negative).  Opaque is why a directory is D_UPPER
   although lower directories of its name exist.

   Born states, from a lookup verdict: V_NONDIR in a lower -> F_LOWER;
   V_NONDIR in upper -> F_UPPER; V_DIR without upper -> D_LOWER; with
   upper and lowers -> D_MERGED; upper alone -> D_UPPER.  Transitions:
   F_LOWER -> F_UPPER and D_LOWER -> D_MERGED (copy-up), detaching,
   attaching a dir_mkfile node, and rename of D_UPPER; never a
   transition back to a LOWER state.

   MEMORY
   ======

   One node per object that is open or being walked, plus a ring of at
   most NODE_RETAIN directory nodes kept with a hard reference so that
   repeated walks do not rebuild them.  A node costs about 300 bytes
   plus one port per layer it spans.  Nothing is kept per file merely
   listed or looked up.  */

#ifndef OVL_NODE_H
#define OVL_NODE_H

#include "layer.h"
#include "merge.h"
#include <hurd/netfs.h>
#include <pthread.h>
#include <sys/stat.h>

#define NODE_RETAIN 256

/* Seed of the index's name hash; main.c sets it before the server loop.  */
extern uint64_t node_hash_seed;

enum node_state { F_LOWER, F_UPPER, D_LOWER, D_MERGED, D_UPPER };

enum key_kind { KEY_NONE, KEY_UPPER, KEY_LOWER };

struct netnode
{
  /* ---- identity; protected by cache_lock ---- */
  enum key_kind key;          /* which index holds the node */
  struct node *hash_next;
  uint32_t hash;
  bool retained;              /* the retain ring holds a reference */

  uint64_t upper_ino;         /* KEY_UPPER: real inode in upper */
  uint32_t upper_gen;         /* st_gen seen with it */
  uint32_t ifmt;              /* file type; a hit of another type or
				 generation is ESTALE */

  /* Hard reference.  Set for every directory except the root and for
     every F_LOWER node; NULL for F_UPPER (an upper file may have many
     names and needs none).  Gives "..", and in stage 2 the copy-up
     destination.  A directory found in upper under another (parent,
     name) than the one recorded is EIO, so the node graph stays a tree
     even if a layer links a directory twice.  */
  struct node *parent;
  char *name;                 /* name in parent; NULL iff parent is NULL */
  /* GUARD RULE for parent and name: a write needs the node's lock AND
     cache_lock, so a reader may hold either.  The old name is freed
     after both are released.  The inode number of a directory never
     changes, so readdir reads its parent's without the parent's lock.  */

  /* ---- layer state; written under the node's lock ---- */
  /* Atomic because netfs_get_translator may run without the node lock
     (libfshelp calls it unlocked).  A transition writes `upper' first
     and `state' last, and lowers[] keeps its ports until
     netfs_node_norefs, so an unlocked reader sees a valid object either
     way.  */
  _Atomic enum node_state state;
  bool detached;
  /* The value of the global change counter when nn_stat or the real
     object last changed through the overlay.  A lookup reads the
     counter before it probes and applies the probe's stat only to a
     node that has not changed since.  */
  uint64_t stat_seq;
  ovl_ino_t ino;              /* what nn_stat.st_ino reports */
  uint32_t gen;               /* bumped when the real object changes
				 (copy-up).  Per-open map ports compare
				 it; see open.h.  */

  struct upper_obj upper;     /* valid iff state is F_UPPER, D_MERGED or
				 D_UPPER.  Set once, never replaced.  */

  /* Lazily opened ports with access modes on the real object (upper if
     present, else lowers[0]).  Protected by the node lock.  */
  struct layer_io io_rd;      /* O_READ */
  struct layer_io io_rw;      /* O_READ|O_WRITE, upper only (stage 2) */

  bool cu_busy;               /* a copy-up of this node is running;
				 protected by cu_lock (copyup.c) */
  bool fresh;                 /* made by dir_mkfile and never linked: the
				 one kind of detached node that may get
				 a name */
  /* S_IFSOCK with a passive record: whether the record is exactly
     /hurd/ifsock (io.c).  0 unknown, 1 yes, 2 no.  */
  uint8_t ifsock_record;

  /* The lower objects the node was made from, top first: 1 for a
     non-directory born F_LOWER, 1..nlower for a directory born D_LOWER
     or D_MERGED, 0 otherwise.  The ports stay until netfs_node_norefs;
     after copy-up of a file the state says they are no longer used.  */
  unsigned nlower;
  struct layer_obj lowers[];
};

static inline bool
node_is_dir (struct node *np)
{
  return np->nn->ifmt == S_IFDIR;
}

/* The object that data and stat come from: upper if the state has one,
   else lowers[0].  */
const struct layer_obj *node_real (struct node *np);

/* The layers of a directory node for probing, top first: the upper
   directory if the state has one, then lowers[].  */
unsigned node_nlayers (struct node *dir);
const struct layer_obj *node_layer_dir (struct node *dir, unsigned i);

/* The upper object, or NULL in a LOWER state.  The only way other
   modules get a struct upper_obj for a node.  */
struct upper_obj *node_upper (struct node *np);

/* The only producer of overlay inode numbers.  Fails with EOVERFLOW
   only when the intern table is full.  */
error_t ino_of (uint8_t layer, uint64_t real_ino, ovl_ino_t *ino);

/* Make the root from the layer roots, top first; their references move
   into the node.  ST is the stat of LAYERS[0].  */
error_t node_make_root (struct layer_obj *layers, unsigned n,
			const struct ovl_stat *st, struct node **root);

/* Find or make the node for the object a lookup of NAME in DIR found.
   DIR is locked by the caller and stays locked.  M is the finished
   merge for the name (V_NONDIR or V_DIR); its references move into the
   node if one is made and are released otherwise.  Returns the node
   with one new hard reference, NOT locked: the caller unlocks DIR and
   then locks it.

   The reference is taken under cache_lock, and
   netfs_try_dropping_softrefs re-checks the hard count under
   cache_lock before unhashing, as libdiskfs does.  A node whose last
   reference is being dropped is therefore either revived or absent,
   never returned and then freed.

   A cached node of another type, generation or object than the layers
   show now means a layer was changed underneath.  That node is taken
   out of the index and returned in *STALE with the index's light
   reference; a new node is made.  Once DIR is unlocked the caller
   passes *STALE to node_drop_stale, which marks it detached under its
   own lock and gives the reference back.

   EIO: an upper directory found under another parent or name.  */
error_t node_get (struct node *dir, const char *name, struct merge *m,
		  struct node **np, struct node **stale);

void node_drop_stale (struct node *stale);

/* Put directory NP in the retain ring.  The caller holds a reference
   and no node lock, because the evicted node is released here.  */
void node_retain (struct node *np);

/* Fill nn_stat and nn_translated of locked NP from ST, a stat of its
   real object.  */
void node_set_stat (struct node *np, const struct ovl_stat *st);

/* The change counter now.  A lookup calls this before its first probe.  */
uint64_t node_change_seq (void);

/* Locked NP's attributes or real object are about to differ from what
   an earlier probe saw.  Every path that changes them calls this.  */
void node_changed (struct node *np);

/* The lookup's use of a probe's stat: apply ST to locked NP if NP has
   not changed since SEQ was read, else stat the real object.  */
error_t node_apply_probe_stat (struct node *np, const struct ovl_stat *st,
			       uint64_t seq);

/* Mark locked NP detached.  */
void node_set_detached (struct node *np);

/* Stat the real object and node_set_stat.  NP locked.  */
error_t node_refresh_stat (struct node *np);

/* A port with MODES on the real object, opened on first use.  NP
   locked.  O_WRITE needs an upper object; every open for writing copied
   the file up, so EBADF without one means a caller skipped that.  */
error_t node_io (struct node *np, int modes, const struct layer_io **io);

/* ---- the mutation lock (overlayfs.h, RULE M and RULE N2) ---- */

struct mut;                   /* proof that mut_lock is held */

/* Take mut_lock.  HELD is the one node lock the caller holds, or NULL;
   it is unlocked first.  Everything the caller knew about HELD must be
   read again afterwards.  */
struct mut *mut_enter (struct node *held);

/* Lock up to four nodes.  NULL entries and duplicates are skipped.  The
   order is a node before its ancestors (files first, then directories
   by the length of their parent chain, then by address), and the
   holder never waits for one node lock while it holds another: if a
   lock is taken it lets go of all, waits for that one, and starts
   again.  So no order another thread uses can deadlock with it.  */
void mut_lock_nodes (struct mut *m, struct node *nodes[], unsigned n);
void mut_unlock_nodes (struct mut *m, struct node *nodes[], unsigned n);

/* Release mut_lock, give back the references and names the transitions
   put aside, then lock RELOCK if not NULL (libnetfs expects some
   callbacks to return with their node locked).  */
void mut_exit (struct mut *m, struct node *relock);

/* ---- finding nodes without asking the layers ---- */

/* The live node of the object that slot probe found under NAME in DIR,
   with a new reference, or NULL.  IN_UPPER and ST describe the visible
   object.  */
struct node *node_find_child (struct mut *m, struct node *dir,
			      const char *name, bool in_upper,
			      const struct ovl_stat *st);

/* The directories from the root down to DIR as "a/b/c" in BUF, for the
   guard record.  ENAMETOOLONG if it does not fit.  */
error_t node_path (struct mut *m, struct node *dir, char *buf, size_t size);

/* Whether ANCESTOR is DIR or one of its ancestors.  */
bool node_is_within (struct mut *m, struct node *dir, struct node *ancestor);

/* ---- transitions.  Caller: mut_lock, NP locked, and for a node that
   has a name the directory of that name locked too, from the commit
   step to here, so that no lookup sees the new layer state under the
   old key. ---- */

/* F_LOWER -> F_UPPER or D_LOWER -> D_MERGED.  UP is the upper object,
   whose reference moves into the node, and ST its stat.  Rekeys unless
   the node is detached, bumps gen, closes the io ports.  KEEP_INO
   records the origin so that st_ino stays; false for a lower file with
   several links, whose other names are now another file.  */
void node_adopt_upper (struct mut *m, struct node *np, struct upper_obj *up,
		       const struct ovl_stat *st, bool keep_ino);

/* The last name of NP is gone: out of the index, detached.  */
void node_detach (struct mut *m, struct node *np);

/* A detached F_UPPER node made by node_new_upper got its first name.  */
void node_attach (struct mut *m, struct node *np);

/* NP's active translator died: clear transbox->active so the next
   lookup restarts from the passive record, and unindex NP if nothing
   references it.  Called unlocked from the dead-name sweep. */
void node_translator_died (struct node *np);

/* Sweep every indexed node whose transbox active port is ACTIVE. */
void node_translator_died_by_active (mach_port_t active);

/* A D_UPPER directory moved.  Takes a reference on NEWPARENT; the old
   parent's is given back by mut_exit.  */
error_t node_reparent (struct mut *m, struct node *np,
		       struct node *newparent, const char *newname);

/* A new F_UPPER node for a file the overlay just made in upper, with no
   name yet: detached, in no index.  UP's reference moves into the node.
   Returned with one reference, not locked.  Needs no lock.  */
error_t node_new_upper (struct upper_obj *up, const struct ovl_stat *st,
			struct node **np);

/* The overlay changed the type of locked NP's object (a symlink, device,
   fifo or socket is made from a plain file by a translator record).  */
void node_retype (struct node *np, const struct ovl_stat *st);

/* The upper object with inode number REAL_INO is gone for good.  */
void node_origin_forget (uint64_t real_ino);

/* A listing saw the upper object REAL_INO with generation GEN.  Drops
   an origin recorded for an earlier object of that number.  */
void node_origin_check (uint64_t real_ino, uint32_t gen);

/* ---- lock rank (overlayfs.h, RULE N1) ---- */

/* Lock NP.  Asserts that this thread's overlay code holds no node lock.  */
void node_lock (struct node *np);
void node_unlock (struct node *np);

/* libnetfs entered a callback with a node locked: count it, so that
   node_unlock may release it and node_lock refuses a second one.  */
void node_lock_adopt (void);
/* The callback returns a node locked to libnetfs.  */
void node_lock_disown (void);

/* Drop a reference.  Asserts that no node lock is held, because the
   last drop locks NP.  */
void node_rele (struct node *np);

#endif /* OVL_NODE_H */
