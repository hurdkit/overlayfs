/* ino.h - Inode numbers of the overlay.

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

/* ino = (real_ino << S) | tag
     tag 0          upper
     tag 1..nlower  that lower layer
     tag 2^S - 1    interned
     S = bits needed for nlower + 2 values, fixed at mount.

   The tag is in the low bits so that a lower layer that is itself an
   overlay costs S bits per nesting level and not a fixed top byte.

   A real_ino that does not fit in 64 - S bits gets a counter value
   under the intern tag.  The table costs 16 bytes per such object seen
   and holds at most INO_INTERN_MAX; past that the caller fails with
   EOVERFLOW.  ext2fs and squashfs numbers fit in 32 bits and tmpfs
   numbers in 46, so those layers never reach it.

   Pure: no lock here.  node.c calls it under cache_lock.  */

#ifndef OVL_INO_H
#define OVL_INO_H

#include "overlayfs.h"
#include <errno.h>

#define INO_INTERN_MAX (1u << 20)

unsigned ino_shift_for (unsigned nlower);

/* False if REAL_INO does not fit beside the tag.  */
bool ino_pack (unsigned shift, uint8_t layer, uint64_t real_ino,
	       ovl_ino_t *ino);

struct ino_intern
{
  struct ino_intern_ent *slots;
  size_t nslots;              /* 0 or a power of two */
  uint32_t count;
};

/* The interned number of (LAYER, REAL_INO), allocating one on first
   sight.  ENOMEM, or EOVERFLOW when the table is full.  */
error_t ino_intern_get (struct ino_intern *t, unsigned shift, uint8_t layer,
			uint64_t real_ino, ovl_ino_t *ino);

/* ---- the origin map ----

   A copied-up object keeps the inode number it had in its lower layer.
   The map goes from the copy's inode number in upper to that number.
   32 bytes per entry; an entry is removed when the copy is.  The
   generation tells a later object that reuses the number apart.  */
struct ino_origin
{
  struct ino_origin_ent **buckets;
  size_t nbuckets;            /* 0 or a power of two */
  size_t count;
};

error_t ino_origin_put (struct ino_origin *t, uint64_t real_ino,
			uint32_t gen, ovl_ino_t ino);
bool ino_origin_get (const struct ino_origin *t, uint64_t real_ino,
		     ovl_ino_t *ino, uint32_t *gen);
void ino_origin_del (struct ino_origin *t, uint64_t real_ino);

#endif /* OVL_INO_H */
