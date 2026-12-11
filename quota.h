/* quota.h - Per-mount byte quotas for the upper and work trees.
 *
 *   Copyright (C) 2026 Free Software Foundation, Inc.
 *
 *   This file is part of the GNU Hurd.
 *
 *   The GNU Hurd is free software; you can redistribute it and/or modify it
 *   under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2, or (at your option)
 *   any later version.
 *
 *   The GNU Hurd is distributed in the hope that it will be useful, but
 *   WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *   General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program; if not, write to the Free Software
 *   Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111, USA. */

#ifndef OVL_QUOTA_H
#define OVL_QUOTA_H

#include "layer.h"
#include <stdint.h>

/* Pure accounting (host-testable in tests/crash.c via the model):
   sum the allocated bytes (st_blocks * 512) of every object under
   ROOT, walking directories one component at a time through
   layer_probe/layer_io_open/layer_readdir.  A hard-linked object
   is counted once, on its first name (the walk remembers
   (ino, gen) pairs): counting per link would refuse growth a
   link can afford and charge the shared whiteout/marker inodes
   once per whiteout.  Accumulation saturates at UINT64_MAX, so a
   hostile layer cannot wrap the total under the limit.  "."
   and ".." and entries with inode 0 are skipped, as glibc's
   readdir drops them.  A layer error aborts the walk with that
   error, as does exceeding QUOTA_MAX_ENTRIES entries (a layer
   repeating names forever must not pin mut_lock).  The caller
   holds mut_lock (the walk changes no name but must not race a
   mutation). */
error_t quota_walk_bytes (const struct layer_obj *root, uint64_t *bytes);

/* EDQUOT when CURRENT + ADD would exceed LIMIT_KIB (0 = unlimited).
   Pure; overflow-safe. */
error_t quota_check (uint64_t current, uint64_t add, uint64_t limit_kib);

/* Re-walk ROOT and check CURRENT + ADD <= LIMIT_KIB.  ROOT may be
   NULL (no upper/work: quota passes).  Caller holds mut_lock. */
error_t quota_check_growth (const struct layer_obj *root,
			    uint64_t add_bytes, uint64_t limit_kib);

#endif /* OVL_QUOTA_H */
