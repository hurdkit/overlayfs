/* open.h - Per-open state.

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

/* struct peropen has no field for the translator, so the state lives in
   a side table keyed by the peropen pointer.  An entry is made on the
   first dir_readdir or io_map of an open and removed by
   netfs_peropen_destroy_hook.  Opens that only read or stat have none.

   WHAT IS PER NODE AND WHAT IS PER OPEN
   - Reads and attribute calls use the node's ports (node.h: io_rd).
     libnetfs has already checked the open's modes and the callbacks get
     no peropen.  Because the port is looked up at each call, every open
     will follow a copy-up (stage 2) at its next read, with the file
     pointer that libnetfs keeps in the peropen.
   - io_map needs a layer port whose modes are exactly the open's, or a
     read-only opener could get a writable memory object (libdiskfs
     picks the objects by the port's modes).  That port is per open.
   - The readdir snapshot is per open.  */

#ifndef OVL_OPEN_H
#define OVL_OPEN_H

#include "merge.h"
#include "node.h"

struct ovl_open
{
  struct peropen *po;
  struct ovl_open *next;

  /* Serialises the calls on this open that use the fields below.  Taken
     with no node lock held; the node lock may be taken inside it.  The
     destroy hook needs no lock: the open has no user left.  */
  pthread_mutex_t lock;

  /* io_map port.  Valid while map_gen equals the node's gen.  After a
     copy-up the next io_map reopens it on the upper file.  A mapping
     made earlier stays on the lower file, as on Linux.  */
  struct layer_io map_io;
  uint32_t map_gen;
  bool map_valid;

  /* The open was made with O_TRUNC: it may send one file_set_size (0)
     although it has no O_WRITE.  */
  bool truncate_granted;

  /* Readdir snapshot.  Built on the first request, and rebuilt on
     every later request for entry 0 (a rewind), as Linux builds its
     list at open and on rewind.  Entry numbers are indices into it, so
     they are stable between calls and count every record returned.
     Index 0 is ".", 1 is "..", then the merged entries.  */
  struct dirsnap *snap;
};

/* Return the state for PO, making it if needed.  The caller holds no
   node lock and locks ST->lock before it uses the entry.  */
error_t open_state (struct peropen *po, struct ovl_open **st);

/* The merged listing of a directory made of the N layer directories
   LAYERS, top first, sealed.  The caller holds no node lock; a slow
   layer then blocks only this call.  */
error_t open_build_snapshot (const struct layer_obj *layers, unsigned n,
			     struct dirsnap **snap);

/* Whether that listing would be empty, for rmdir and for rename onto a
   directory.  It reads the layers in the same order by the same rules
   and stops at the first entry that is visible, so a directory that is
   not empty costs its whiteouts and one more entry.  */
error_t open_dir_empty (const struct layer_obj *layers, unsigned n,
			bool *empty);

/* Copy the layer directories of locked directory NP, each with its own
   reference, for open_build_snapshot.  Free with open_put_layers.  */
error_t open_get_layers (struct node *np, struct layer_obj **layers,
			 unsigned *n);
void open_put_layers (struct layer_obj *layers, unsigned n);

/* netfs_check_open_permissions saw O_TRUNC on NP and allowed it.  The
   open libnetfs makes next on this thread, if it is of NP, gets the
   grant.  NULL withdraws it; main.c does that at the start of every
   request, so a grant lives no longer than the request it was made
   in.  */
void open_grant_truncate (struct node *np);
/* Use up the grant of PO.  False if it has none.  */
bool open_take_truncate (struct peropen *po);

/* Install the peropen hooks.  */
void open_init (void);

#endif /* OVL_OPEN_H */
