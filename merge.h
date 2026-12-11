/* merge.h - The merge rules as pure functions.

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

/* No RPC, no lock, no Hurd header.  Lookup and readdir use these two
   machines, and so will the emptiness check of rmdir and the "does a
   lower layer have this name" test, so the rules exist once.  */

#ifndef OVL_MERGE_H
#define OVL_MERGE_H

#include "layer.h"

/* True for OVL_OPAQUE_NAME.  Such a name is never visible and never
   creatable.  */
bool merge_name_reserved (const char *name, size_t len);

/* The target of an OCI whiteout entry ".wh.<target>" in NAME (len
   bytes), or NULL when NAME is not one.  The empty target (".wh.")
   and the opaque marker itself are not whiteouts by this test.  */
const char *merge_wh_target (const char *name, size_t len, size_t *tlen);

/* ---- Resolving one name across layers ---- */

enum verdict_kind
{
  V_NEGATIVE,                 /* the name does not exist in the overlay */
  V_NONDIR,                   /* one object, .top.obj */
  V_DIR,                      /* a directory made of .ndirs layers */
  V_ERROR,                    /* a layer failed; .err */
};

/* Feed probes from the top layer down.  merge_feed returns false when
   no deeper layer can change the result; the caller then stops probing.

   RULES
     nothing found yet:
       PR_ABSENT      -> continue
       PR_WHITEOUT    -> V_NEGATIVE, stop
       PR_NONDIR      -> V_NONDIR at this layer, stop
       PR_DIR         -> V_DIR, add layer, continue
       PR_DIR_OPAQUE  -> V_DIR, add layer, stop
       PR_ERROR       -> V_ERROR, stop
     a directory found already:
       PR_ABSENT      -> continue
       PR_WHITEOUT    -> stop
       PR_NONDIR      -> stop (a file under a directory is hidden)
       PR_DIR         -> add layer, continue
       PR_DIR_OPAQUE  -> add layer, stop
       PR_ERROR       -> V_ERROR, stop (never show a partial merge)

   The machine keeps the objects it accepted and releases the others.  */
struct merge
{
  enum verdict_kind kind;
  error_t err;
  unsigned ndirs;             /* V_DIR: 1..nlower+1 */
  struct probe top;           /* V_NONDIR: the object and its stat.
				 V_DIR: .st is the stat of dirs[0], and
				 .obj is not used.  */
  struct layer_obj dirs[OVL_MAX_LOWER + 1];  /* V_DIR, top first */
  bool done;
};

void merge_init (struct merge *m);
bool merge_feed (struct merge *m, struct probe *p);   /* consumes *p */
void merge_release (struct merge *m);                  /* drop all refs */

/* ---- Merging directory listings ---- */

/* A snapshot of one merged directory: an immutable array of entries
   after dirsnap_seal.  Built by feeding every layer's entries top
   layer first.  The first layer to mention a name owns it.  A whiteout
   owns its name too and is dropped at seal, which is how it hides the
   same name in deeper layers.  Reserved names are dropped on entry.

   MEMORY: about 40 bytes plus the name per entry.  What a snapshot
   allocates is charged against one global budget, and an empty
   snapshot is charged nothing.  Past the budget the add fails with
   ENOMEM.  A hostile layer cannot make the overlay allocate without
   limit.  */
struct dirsnap;

extern size_t dirsnap_budget_bytes;     /* default 256 MiB */
size_t dirsnap_charged_bytes (void);

/* Key of the name hash.  The translator sets it once at mount.  */
extern uint64_t dirsnap_hash_seed;

struct dirsnap_ent
{
  uint64_t real_ino;          /* in layer .layer; readdir.c maps it with
				 ino_of at emit time */
  const char *name;           /* NUL-terminated */
  uint8_t layer;
  uint8_t d_type;
  uint8_t namlen;
  bool whiteout;              /* never true after seal */
};

error_t dirsnap_new (struct dirsnap **snap);

/* Whether a layer fed earlier already owns the name of ENT.  The caller
   asks before it spends RPCs to classify an entry.  */
bool dirsnap_has (const struct dirsnap *snap, const struct layer_dirent *ent);

/* IS_WHITEOUT and D_TYPE come from the caller, which stats an entry
   whose type the layer left unknown or reported as a character device.
   A name that is already present is ignored.  */
error_t dirsnap_add (struct dirsnap *snap, uint8_t layer,
		     const struct layer_dirent *ent, bool is_whiteout,
		     uint8_t d_type);
void dirsnap_seal (struct dirsnap *snap);
size_t dirsnap_count (const struct dirsnap *snap);       /* after seal */
const struct dirsnap_ent *dirsnap_at (const struct dirsnap *snap,
				      size_t index);
void dirsnap_free (struct dirsnap *snap);

#endif /* OVL_MERGE_H */
