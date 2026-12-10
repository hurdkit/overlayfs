/*
   Copyright (C) 2026 Free Software Foundation, Inc.

   This file is part of the GNU Hurd.

   The GNU Hurd is free software; you can redistribute it and/or
   modify it under the terms of the GNU General Public License as
   published by the Free Software Foundation; either version 2, or
   (at your option) any later version.

   The GNU Hurd is distributed in the hope that it will be useful, but
   WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA. */

/* dead-name.c - Overlay dead-name sweep: clear retained transboxes.

   libnetfs's ports_dead_name removes only the fshelp translator-list
   entry; transbox->active is never cleared there, so a node whose
   translator died keeps serving the dead control port ("Translator
   died" on every lookup) and, in the overlay, stays indexed forever
   because netfs_try_dropping_softrefs retains translated nodes.
   This override (libports' ports_dead_name is weak) additionally
   walks the node index by identity once per dead name, clearing any
   matching node's active port via node_translator_died so the next
   lookup restarts the translator.  libdiskfs nodes survive a stale active
   port because they are inode-backed; overlay nodes are ephemeral,
   so they must be pruned here (see node.c).  The netfs_node_norefs
   KEY_NONE assert is preserved: unindexing happens only under
   cache_lock with a hard-ref recheck, exactly as in
   netfs_try_dropping_softrefs. */

#include "node.h"

#include <hurd/fshelp.h>
#include <hurd/ports.h>
#include <mach.h>
#include <pthread.h>

/* ports_dead_name is weak in libports; this strong definition wins.
   Signature must match libports/ports.h. */
void
ports_dead_name (void *notify, mach_port_t dead_name)
{
  /* libnetfs's own entry is replaced, not chained: do its two jobs
     here (list removal + RPC interrupt), then add the node sweep. */
  fshelp_remove_active_translator (dead_name);
  ports_interrupt_notified_rpcs (notify, dead_name, MACH_NOTIFY_DEAD_NAME);
  node_translator_died_by_active (dead_name);
}

/* ports_no_senders override: libports' version cancels every thread
   serving an RPC on the port (ports_interrupt_rpcs) when the last
   send right drops.  On shared protids (the root directory every
   child process inherits) an unrelated client's exit transiently
   drops the count to zero; the cancellation then kills handlers
   serving OTHER clients mid-request, and those clients block in
   mach_msg forever with no reply (traced: rc helpers wedging at
   their first overlay RPC while every server thread sits idle).
   A handler servicing a live client must never be sacrificed for a
   departed one: replies to the departed client simply go nowhere.
   So keep libports' bookkeeping (flags + deref) but skip both
   interrupt calls.  Notified RPCs (io_select waiters) on a port
   with truly no senders will drain at their own pace instead of
   being woken early; select has its own timeouts. */
void
ports_no_senders (void *portstruct, mach_port_mscount_t mscount)
{
  struct port_info *pi = portstruct;
  int dealloc;
  mach_port_t old;

  pthread_mutex_lock (&_ports_lock);
  if ((pi->flags & PORT_HAS_SENDRIGHTS) == 0)
    {
      pthread_mutex_unlock (&_ports_lock);
      return;
    }
  if (mscount >= pi->mscount)
    {
      dealloc = 1;
      pi->flags &= ~PORT_HAS_SENDRIGHTS;
    }
  else
    {
      mach_port_request_notification (mach_task_self (), pi->port_right,
				      MACH_NOTIFY_NO_SENDERS, pi->mscount,
				      pi->port_right,
				      MACH_MSG_TYPE_MAKE_SEND_ONCE, &old);
      if (old)
	mach_port_deallocate (mach_task_self (), old);
      dealloc = 0;
    }
  pthread_mutex_unlock (&_ports_lock);

  if (dealloc)
    ports_port_deref (pi);
}
