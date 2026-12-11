/* quota_check.c - The pure quota predicate, host-testable without
 *   a layer.  Split from quota.c (which walks a real layer) so
 *   tests/check.c can link the boundary cases without Hurd RPCs.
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

#include "quota.h"

error_t
quota_check (uint64_t current, uint64_t add, uint64_t limit_kib)
{
  uint64_t limit;

  if (limit_kib == 0)
    return 0;
  /* CLI parsing bounds limit_kib so this multiply is exact; keep the
     predicate overflow-safe anyway for any future caller. */
  if (limit_kib > UINT64_MAX / 1024u)
    return EDQUOT;
  limit = limit_kib * 1024u;
  if (current > limit || add > limit - current)
    return EDQUOT;
  return 0;
}
