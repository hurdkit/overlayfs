/* stats.h - RPC counters of the overlayfs.stats build.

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

/* overlayfs.stats (-DOVL_STATS) counts the RPCs sent to layers and the
   lookups served, and prints the counts when it exits.  The other
   binaries compile OVL_COUNT to nothing.  */

#ifndef OVL_STATS_H
#define OVL_STATS_H

#define OVL_COUNTERS(X)							\
  X (lookup_components) X (rpc_dir_lookup) X (rpc_io_stat)		\
  X (rpc_reauth) X (rpc_dir_readdir) X (rpc_io_read) X (rpc_other)

#ifdef OVL_STATS
#include <stdatomic.h>
#define X(name) OVL_C_##name,
enum ovl_counter { OVL_COUNTERS (X) OVL_C_MAX };
#undef X
extern atomic_ulong ovl_counters[OVL_C_MAX];
#define OVL_COUNT(name) ((void) atomic_fetch_add (&ovl_counters[OVL_C_##name], 1))
#else
#define OVL_COUNT(name) ((void) 0)
#endif

#endif /* OVL_STATS_H */
