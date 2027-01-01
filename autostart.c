/*
   Copyright (C) 1995, 1996, 1999, 2000, 2002, 2004, 2010 Free Software Foundation, Inc.
   Written by Miles Bader and Michael I. Bushnell.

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

/* autostart.c - fshelp_start_translator_long override: child
   proc/auth for autostarted translators.

   This is libfshelp's start-translator-long.c with one change:
   when a child proc/auth pair is registered (reauth.c's fsys_init
   handler), INIT_PORT_PROC and INIT_PORT_AUTH for a translator
   autostarted through this overlay are the CHILD's handles,
   replacing fetch_root's top-derived ones.  The autostarted
   translator then is a proper citizen of the child: the child's
   proc server parents it, its reauth rendezvous complete on the
   child's auth server, and its privileged ports are the child's
   (notably the boot device master, so an autostarted pfinet opens
   eth0 through the -f slot fabric).

   Why: a child process reauthenticating its ports (glibc's fork /
   setuid hooks) authenticates on the CHILD's auth server.  A
   translator autostarted through the overlay with the top-derived
   handle completes its side of every rendezvous on the TOP auth
   server, so the two halves never meet and the client hangs in
   io_reauthenticate forever (observed: sshd in a subhurd wedging
   on its stdio/log socket fds during startup reauth -- the
   overlay relay in reauth.c only covers protids served by the
   overlay itself).  The proc side matters just as much: with the
   top proc server as parent, proc_getprivports returns the REAL
   kernel device master and device_open("eth0") never reaches the
   slot fabric.

   Registration in the child's proc server works because this task
   is a member of the child's task namespace (reauth.c registers
   it): the top proc server relays new-task notifications for
   tasks we create to the child proc server.  The relay is
   asynchronous, so proc_task2proc below retries briefly on ESRCH
   when substituted.  Until the relay has succeeded once, the retry
   uses a short startup bound; later transient misses get the full
   bound.  The proc-reauthentication step is skipped only when the
   auth was substituted without the proc (no child proc registered):
   then proc and auth would cross.  With no child registered (plain
   top-level mounts) behaviour is exactly libfshelp's.

   Defining fshelp_start_translator_long here pre-empts libfshelp's
   copy.  Port rights: the ports array arrives COPY_SEND; the
   substituted handles are copied in with +1 refs that fetch_root's
   post-call deallocation loop balances, and fetch_root's replaced
   auth handle is deallocated here. */

#include "reauth.h"
#include "node.h"

#include <hurd.h>
#include <hurd/iohelp.h>
#include <hurd/netfs.h>
#include <mach/notify.h>
#include <mach.h>
#include <errno.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <assert-backtrace.h>
#include <hurd/fshelp.h>

/* Copied from libfshelp start-translator-long.c. */
struct fsys_startup_request
{
  mach_msg_header_t head;
  mach_msg_type_t flagsType;
  int flags;
  mach_msg_type_t control_portType;
  mach_port_name_inlined_t control_port;
};

struct fsys_startup_reply
{
  mach_msg_header_t head;
  mach_msg_type_t RetCodeType;
  kern_return_t RetCode;
  mach_msg_type_t realnodeType;
  mach_port_name_inlined_t realnode;
};

static error_t
service_fsys_startup (fshelp_open_fn_t underlying_open_fn, void *cookie,
		      mach_port_t port, long timeout, fsys_t *control,
		      task_t task)
{
  const mach_msg_type_t flagsCheck =
    {
      .msgt_name = MACH_MSG_TYPE_INTEGER_32,
      .msgt_size = 32,
      .msgt_number = 1,
      .msgt_inline = TRUE,
      .msgt_longform = FALSE,
      .msgt_deallocate = FALSE,
      .msgt_unused = 0
    };
  const mach_msg_type_t control_portCheck =
    {
      .msgt_name = MACH_MSG_TYPE_PORT_SEND,
      .msgt_size = 8 * sizeof(mach_port_name_inlined_t),
      .msgt_number = 1,
      .msgt_inline = TRUE,
      .msgt_longform = FALSE,
      .msgt_deallocate = FALSE,
      .msgt_unused = 0
    };
  const mach_msg_type_t RetCodeType =
    {
      .msgt_name = MACH_MSG_TYPE_INTEGER_32,
      .msgt_size = 32,
      .msgt_number = 1,
      .msgt_inline = TRUE,
      .msgt_longform = FALSE,
      .msgt_deallocate = FALSE,
      .msgt_unused = 0
    };
  const mach_msg_type_t realnodeType =
    {
      .msgt_name = (unsigned char) MACH_MSG_TYPE_POLYMORPHIC,
      .msgt_size = 8 * sizeof(mach_port_name_inlined_t),
      .msgt_number = 1,
      .msgt_inline = TRUE,
      .msgt_longform = FALSE,
      .msgt_deallocate = FALSE,
      .msgt_unused = 0
    };

  inline int type_check (const mach_msg_type_t *type,
			 const mach_msg_type_t *check)
    {
      union
      {
        uintptr_t word;
	mach_msg_type_t type;
      } t, c;
      t.type = *type;
      c.type = *check;
      return t.word != c.word;
    }

  error_t err;
  union
  {
    mach_msg_header_t head;
    struct fsys_startup_request startup;
  }
  request;
  struct fsys_startup_reply reply;
  mach_port_t notify_old = MACH_PORT_NULL, notify_send = MACH_PORT_NULL;

  /* Watch the startup port for sender death: a task that dies before
     sending fsys_startup (exec failure, crash in early init) would
     otherwise leave this receive blocked forever, stranding the
     transbox in TRANSBOX_STARTING and every later lookup of the node
     with it (observed with /hurd/chrdev through the child proc relay).
     The NO_SENDERS notification queues an id=70 message on this same
     port, handled below as EDIED. */
  {
    mach_port_status_t status;

    if (mach_port_get_receive_status (mach_task_self (), port, &status) == 0
	&& mach_port_insert_right (mach_task_self (), port, port,
				   MACH_MSG_TYPE_MAKE_SEND) == 0)
      {
	notify_send = port;
	if (mach_port_request_notification (mach_task_self (), port,
					    MACH_NOTIFY_NO_SENDERS,
					    status.mps_mscount, notify_send,
					    MACH_MSG_TYPE_MAKE_SEND_ONCE,
					    &notify_old) != 0)
	  notify_send = MACH_PORT_NULL;
      }
  }

  /* Bound the wait when the caller gave no timeout: a task wedged
     before sending fsys_startup (auth rendezvous through the child
     proc relay) held the receive forever and stranded the fetch.
     The NO_SENDERS watch above covers clean death; this covers a
     live-but-stuck task.  30s is far beyond a healthy startup. */
  /* Always time-bounded (see the comment above): MACH_RCV_TIMEOUT
     unconditionally, with the 30s default when the caller gave 0. */
  err = mach_msg (&request.head, (MACH_RCV_MSG | MACH_RCV_INTERRUPT
				  | MACH_RCV_TIMEOUT),
		  0, sizeof(request), port, timeout ? timeout : 30000,
		  MACH_PORT_NULL);
  if (err == MACH_RCV_TIMED_OUT)
    err = EDIED;

  if (notify_send != MACH_PORT_NULL)
    {
      mach_port_t old = MACH_PORT_NULL;

      mach_port_request_notification (mach_task_self (), port,
				      MACH_NOTIFY_NO_SENDERS, 0,
				      MACH_PORT_NULL, 0, &old);
      if (old != MACH_PORT_NULL)
	mach_port_deallocate (mach_task_self (), old);
      if (notify_old != MACH_PORT_NULL)
	mach_port_deallocate (mach_task_self (), notify_old);
      mach_port_mod_refs (mach_task_self (), port,
			  MACH_PORT_RIGHT_SEND, -1);
    }

  if (err)
    return err;

  if (request.head.msgh_id == MACH_NOTIFY_NO_SENDERS)
    return EDIED;

  reply.head.msgh_size = sizeof(reply);
  reply.head.msgh_bits =
    MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(request.head.msgh_bits), 0);
  reply.head.msgh_remote_port = request.head.msgh_remote_port;
  reply.head.msgh_local_port = MACH_PORT_NULL;
  reply.head.msgh_seqno = 0;
  reply.head.msgh_id = request.head.msgh_id + 100;
  reply.RetCodeType = RetCodeType;

  if (request.head.msgh_id != 22000)
    reply.RetCode = MIG_BAD_ID;
  else if (type_check (&request.startup.control_portType, &control_portCheck)
	   || type_check (&request.startup.flagsType, &flagsCheck))
    reply.RetCode = MIG_BAD_ARGUMENTS;
  else
    {
      mach_msg_type_name_t realnode_type;

      *control = request.startup.control_port.name;

      reply.RetCode =
	(*underlying_open_fn) (request.startup.flags,
			       &reply.realnode.name, &realnode_type, task,
			       cookie);

      reply.realnodeType = realnodeType;
      reply.realnodeType.msgt_name = realnode_type;

      if (!reply.RetCode && reply.realnode.name != MACH_PORT_NULL)
	reply.head.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
    }

  err = mach_msg (&reply.head, MACH_SEND_MSG | MACH_SEND_INTERRUPT,
		  sizeof(reply), 0,
		  request.head.msgh_remote_port,
		  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  if (err == MACH_SEND_INTERRUPTED
      && reply.realnodeType.msgt_name == MACH_MSG_TYPE_MOVE_SEND)
    mach_port_deallocate (mach_task_self (), reply.realnode.name);

  if (reply.RetCode)
    err = reply.RetCode;

  return err;
}

error_t
fshelp_start_translator_long (fshelp_open_fn_t underlying_open_fn,
                              void *cookie, char *name, char *argz,
                              mach_msg_type_number_t argz_len,
                              mach_port_t *fds,
                              mach_msg_type_name_t fds_type,
                              mach_msg_type_number_t fds_len,
                              mach_port_t *ports,
                              mach_msg_type_name_t ports_type,
                              mach_msg_type_number_t ports_len,
                              int *ints,
                              mach_msg_type_number_t ints_len,
                              uid_t owner_uid,
                              int timeout, fsys_t *control)
{
  error_t err;
  file_t executable;
  mach_port_t bootstrap = MACH_PORT_NULL;
  mach_port_t task = MACH_PORT_NULL;
  mach_port_t prev_notify, proc, saveport;
  mach_port_t saved_auth = MACH_PORT_NULL;
  mach_port_t child_auth = MACH_PORT_NULL;  /* borrowed refs, dropped
					       after substitution */
  mach_port_t child_proc = MACH_PORT_NULL;
  int deallocate_proc;
  int substituted_auth = 0;
  int substituted_proc = 0;

  /* Message-shape invariants (upstream asserts here): a malformed
     call must fail this fetch, not abort the whole translator. */
  if (ports_len <= INIT_PORT_BOOTSTRAP
      || ports_type != MACH_MSG_TYPE_COPY_SEND
      || fds_type != MACH_MSG_TYPE_COPY_SEND)
    return EINVAL;

  /* Child proc+auth substitution (see the file header): the
     autostarted translator becomes a citizen of the registered
     child (its proc server parents it, its auth completes
     reauths, its privileged ports are the child's).  This task is
     registered in the child's task namespace (reauth.c), so the
     top proc server relays new-task notifications for tasks we
     create to the child proc server, which creates their records;
     proc_task2proc below retries briefly to cover the relay race. */
  {
    child_auth = reauth_child_auth ();
    child_proc = reauth_child_proc ();
    /* setnullauth translators (/hurd/null, /hurd/mtab) drop all
       credentials right after startup, reauthenticating every
       inherited port with an empty handle derived from their
       INIT_PORT_AUTH.  With the child's auth substituted, that
       reauth of the inherited stdio (top-level /dev/null protids
       completing on the TOP auth) never rendezvouses and the
       translator wedges before serving -- every later open of
       /dev/null then hangs in getroot.  They are therefore NOT
       substituted: they keep the top-derived auth (setnullauth
       completes against the top-level stdio it inherited) and
       serve with it.  Child clients reauthenticating a /dev/null
       fd at fork would still cross auths, so the child's
       /dev/null is instead started actively from within the
       child (subhurd-init runsystem hook), where its stdio comes
       from overlay regular files and setnullauth completes via
       the relay. */
    int setnullauth_translator = name != NULL
      && (strcmp (name, "/hurd/null") == 0
	  || strcmp (name, "/hurd/mtab") == 0);
    if (!setnullauth_translator
	&& child_auth != MACH_PORT_NULL && child_proc != MACH_PORT_NULL
	&& ports_len > INIT_PORT_AUTH
	&& ports_len > INIT_PORT_PROC)
      {
	mach_port_t old_auth = ports[INIT_PORT_AUTH];
	mach_port_mod_refs (mach_task_self (), child_auth,
			    MACH_PORT_RIGHT_SEND, 1);
	ports[INIT_PORT_AUTH] = child_auth;
	/* Keep the replaced handle for the ESRCH fallback below. */
	saved_auth = old_auth;
	substituted_auth = 1;
	if (ports[INIT_PORT_PROC] == MACH_PORT_NULL)
	  {
	    mach_port_mod_refs (mach_task_self (), child_proc,
				MACH_PORT_RIGHT_SEND, 1);
	    ports[INIT_PORT_PROC] = child_proc;
	    substituted_proc = 1;
	  }
	/* CRDIR/stderr must be relay-covered too, for translators
	   that fetch further translators at lookup time.  Their
	   fetch_root (libfshelp) reauthenticates CRDIR and fd 2
	   against a newauth derived from INIT_PORT_AUTH; with the
	   child's auth substituted, those rendezvous must
	   complete on the CHILD auth server, so the CRDIR protid
	   must be served by THIS translator (reauth.c's relay
	   completes it on either auth) and fd 2 must be the
	   child's /dev/null protid (its server completes on the
	   child auth).  The inherited ports are top-level
	   protids whose servers complete rendezvous on the TOP
	   auth only, wedging the nested fetch in
	   auth_user_authenticate forever (observed: procfs
	   fetching /hurd/magic for /proc/self, session child
	   parked in dir_lookup behind it).  Applied to every
	   substituted translator, not just procfs: any of them may
	   fetch at lookup time.  (An earlier procfs-only scoping
	   existed because a general swap broke socket-server
	   startup; the defects were in this block, not the idea:
	   the peropen root_parent port was borrowed without a
	   reference -- it dangles once fetch_root's caller drops
	   its CWDIR copy, breaking `..' through the swapped CRDIR
	   -- and the peropen was O_READ-only, unlike getroot's
	   caller flags.  Both are fixed below: +1 ref on
	   root_parent, O_RDWR flags.)  Best-effort: on any failure
	   the inherited ports stay (degraded, not fatal). */
	if (ports_len > INIT_PORT_CRDIR && netfs_root_node
	    && ports_len > INIT_PORT_CWDIR
	    && ports[INIT_PORT_CWDIR] != MACH_PORT_NULL)
	  {
	    struct iouser *rootuser = NULL;
	    struct peropen *rootpo = NULL;
	    struct protid *rootpi = NULL;
	    struct peropen rootctx =
	      { .root_parent = ports[INIT_PORT_CWDIR] };
	    /* netfs_make_peropen takes its OWN +1 on root_parent
	       (make-peropen.c), so no extra reference is owed here:
	       the caller's CWDIR copy stays owned by the caller.
	       (An earlier +1 here leaked one send right per
	       substituted autostart on the success path.) */
	    /* Mirror the replaced auth handle's ids into the swap
	       protid (libnetfs getroot builds its iouser from the
	       caller's presented ids).  A {0} simple iouser would
	       make the swapped CRDIR look like root to any holder
	       that uses it without reauthenticating first.
	       Best-effort: any failure keeps the {0} fallback. */
	    error_t rerr = iohelp_create_simple_iouser (&rootuser, 0, 0);
	    if (!rerr && saved_auth != MACH_PORT_NULL)
	      {
		uid_t *eu = NULL, *au = NULL, *eg = NULL, *ag = NULL;
		mach_msg_type_number_t neu = 0, nau = 0, neg = 0, nag = 0;
		if (!auth_getids (saved_auth, &eu, &neu, &au, &nau,
				  &eg, &neg, &ag, &nag)
		    && (neu + nau) > 0)
		  {
		    /* Effective+auxiliary arrive split; merge into
		       contiguous arrays for the complex iouser. */
		    uid_t *allu = malloc ((neu + nau) * sizeof (uid_t));
		    gid_t *allg = malloc (((neg + nag) ?: 1) * sizeof (gid_t));
		    struct iouser *realuser = NULL;
		    if (allu && allg)
		      {
			memcpy (allu, eu, neu * sizeof (uid_t));
			memcpy (allu + neu, au, nau * sizeof (uid_t));
			memcpy (allg, eg, neg * sizeof (gid_t));
			memcpy (allg + neg, ag, nag * sizeof (gid_t));
			if (!iohelp_create_complex_iouser (&realuser,
							   allu, neu + nau,
							   allg, neg + nag))
			  {
			    iohelp_free_iouser (rootuser);
			    rootuser = realuser;
			  }
		      }
		    free (allu);
		    free (allg);
		  }
		if (eu) vm_deallocate (mach_task_self (), (vm_address_t) eu,
					neu * sizeof (uid_t));
		if (au) vm_deallocate (mach_task_self (), (vm_address_t) au,
					nau * sizeof (uid_t));
		if (eg) vm_deallocate (mach_task_self (), (vm_address_t) eg,
					neg * sizeof (uid_t));
		if (ag) vm_deallocate (mach_task_self (), (vm_address_t) ag,
					nag * sizeof (uid_t));
	      }
	    if (!rerr)
	      {
		pthread_mutex_lock (&netfs_root_node->lock);
		rootpo = netfs_make_peropen (netfs_root_node, O_RDWR,
					     &rootctx);
		if (!rootpo)
		  rerr = errno;
		if (!rerr)
		  {
		    rootpi = netfs_make_protid (rootpo, rootuser);
		    if (!rootpi)
		      rerr = errno;
		    else
		      rootuser = NULL; /* protid owns it now */
		  }
		pthread_mutex_unlock (&netfs_root_node->lock);
		if (!rerr)
		  {
		    mach_port_t oldcrdir = ports[INIT_PORT_CRDIR];
		    mach_port_t rootright = ports_get_send_right (rootpi);
		    ports[INIT_PORT_CRDIR] = rootright;
		    if (oldcrdir != MACH_PORT_NULL)
		      mach_port_deallocate (mach_task_self (), oldcrdir);
		    if (fds_len > STDERR_FILENO)
		      {
			mach_port_mod_refs (mach_task_self (), rootright,
					    MACH_PORT_RIGHT_SEND, 1);
			file_t nullport = MACH_PORT_NULL;
			retry_type nretry = FS_RETRY_NORMAL;
			string_t nname = "";
			error_t nerr = dir_lookup (rootright, "dev/null",
						   O_WRONLY, 0, &nretry,
						   nname, &nullport);
			mach_port_deallocate (mach_task_self (), rootright);
			if (!nerr && nullport != MACH_PORT_NULL
			    && nretry == FS_RETRY_NORMAL && nname[0] == '\0')
			  {
			    mach_port_t oldfd = fds[STDERR_FILENO];
			    fds[STDERR_FILENO] = nullport;
			    if (oldfd != MACH_PORT_NULL)
			      mach_port_deallocate (mach_task_self (),
						    oldfd);
			  }
			else if (nullport != MACH_PORT_NULL)
			  mach_port_deallocate (mach_task_self (), nullport);
		      }
		    ports_port_deref (rootpi);
		    rootpi = NULL;
		  }
		if (rootuser)
		  iohelp_free_iouser (rootuser);
		if (rerr && rootpo)
		  /* Swap failed after peropen creation: release it
		     (its root_parent ref goes with it).  No CWDIR
		     reference of ours to drop: make_peropen took
		     its own. */
		  netfs_release_peropen (rootpo);
	      }
	  }
      }
  }

  /* Drop the borrowed child refs from the getters: ports[] holds
     its own +1s (taken at substitution) and the ESRCH fallback
     restores saved_auth, so nothing here needs them past this
     point.  On the non-substituted path they were never used. */
  if (child_auth != MACH_PORT_NULL)
    mach_port_deallocate (mach_task_self (), child_auth);
  if (child_proc != MACH_PORT_NULL)
    mach_port_deallocate (mach_task_self (), child_proc);

  executable = file_name_lookup (name, O_EXEC, 0);
  if (executable == MACH_PORT_NULL)
    {
      /* Undo the substitution before bailing: restore the caller's
	 AUTH handle into the ports array and drop our +1 refs on
	 the child handles, or both rights leak (and the array is
	 left pointing at the child's auth for the next fetch). */
      if (substituted_auth)
	{
	  mach_port_deallocate (mach_task_self (),
				ports[INIT_PORT_AUTH]);
	  ports[INIT_PORT_AUTH] = saved_auth;
	  saved_auth = MACH_PORT_NULL;
	}
      if (substituted_proc)
	{
	  mach_port_deallocate (mach_task_self (),
				ports[INIT_PORT_PROC]);
	  ports[INIT_PORT_PROC] = MACH_PORT_NULL;
	}
      return errno;
    }

  err = mach_port_allocate (mach_task_self (),
                            MACH_PORT_RIGHT_RECEIVE,
                            &bootstrap);
  if (err)
    goto lose;

  err = mach_port_insert_right (mach_task_self (),
                                bootstrap, bootstrap,
                                MACH_MSG_TYPE_MAKE_SEND);
  if (err)
    goto lose;

  err = task_create (mach_task_self (),
#ifdef KERN_INVALID_LEDGER
		     NULL, 0,
#endif
		     0, &task);
  if (err)
    goto lose;

  err = task_priority (task, 25, FALSE);

  if (err)
    goto lose_task;

  if (ports[INIT_PORT_PROC] == MACH_PORT_NULL)
    {
      proc = getproc ();
      deallocate_proc = 1;
    }
  else
    {
      proc = ports[INIT_PORT_PROC];
      deallocate_proc = 0;
    }

  proc_child (proc, task);
  err = proc_task2proc (proc, task, &ports[INIT_PORT_PROC]);
  /* Until the child proc relay has succeeded once, ESRCH may mean
     that registration is missing and no retry can help; keep the
     startup probe short.  Once the relay is known to work, later
     misses are per-task ordering races and get the original grace. */
  if (err == ESRCH && substituted_auth)
    {
      int tries;
      int max_tries = reauth_child_proc_relay_worked () ? 200 : 10;
      for (tries = 0; tries < max_tries && err == ESRCH; tries++)
	{
	  struct timespec ts = { 0, 25 * 1000 * 1000 };
	  nanosleep (&ts, NULL);
	  err = proc_task2proc (proc, task, &ports[INIT_PORT_PROC]);
	}
      if (err == ESRCH)
	{
	  /* The child proc never learned this task (relay race lost
	     under load, or registration missing): falling back to the
	     top-level proc+auth fetch_root prepared beats failing the
	     fetch with ENOENT.  The translator then serves as a top
	     citizen instead of a child one; translators that require
	     child privports are started from the runsystem hook and
	     never reach this path.  Restore the child's auth handle
	     we replaced, drop the substitution flags so the proc
	     reauth below runs against the top pair, and take the
	     task's proc handle from the top proc server. */
	  mach_port_t topproc = getproc ();

	  ports[INIT_PORT_AUTH] = saved_auth;
	  saved_auth = MACH_PORT_NULL;
	  ports[INIT_PORT_PROC] = MACH_PORT_NULL;
	  substituted_auth = 0;
	  substituted_proc = 0;
	  err = proc_child (topproc, task);
	  if (!err)
	    err = proc_task2proc (topproc, task, &ports[INIT_PORT_PROC]);
	  mach_port_deallocate (mach_task_self (), topproc);
	}
    }
  if (!err && substituted_proc)
    reauth_note_child_proc_relay_worked (proc);
  if (!err)
    {
      err = proc_setowner (ports[INIT_PORT_PROC],
                           owner_uid,
                           owner_uid == (uid_t) -1);
      if (err == EOPNOTSUPP)
        err = 0;
    }
  if (deallocate_proc)
    mach_port_deallocate (mach_task_self (), proc);
  if (saved_auth != MACH_PORT_NULL)
    {
      mach_port_deallocate (mach_task_self (), saved_auth);
      saved_auth = MACH_PORT_NULL;
    }
  if (err)
    goto lose_task;

  /* Proc reauthentication.  When only the auth was substituted the
     proc port belongs to this task's proc server, which
     rendezvouses on this task's auth, not the child's, so the step
     is skipped then; when both were substituted (the usual case)
     proc and auth are the child's and the step meets normally. */
  if (!(substituted_auth && !substituted_proc)
      && MACH_PORT_VALID (ports[INIT_PORT_AUTH])
      && HURD_PORT_USE (&_hurd_ports[INIT_PORT_AUTH],
                        port != ports[INIT_PORT_AUTH]))
    {
      mach_port_t rend, newport = MACH_PORT_NULL;

      rend = mach_reply_port ();
      err = proc_reauthenticate (ports[INIT_PORT_PROC],
                                 rend, MACH_MSG_TYPE_MAKE_SEND);

      if (!err)
        err = auth_user_authenticate (ports[INIT_PORT_AUTH],
                                      rend, MACH_MSG_TYPE_MAKE_SEND,
                                      &newport);

      mach_port_mod_refs (mach_task_self (), rend,
                          MACH_PORT_RIGHT_RECEIVE, -1);

      if (err)
        goto lose_task;

      err = proc_reauthenticate_complete (newport);
      if (err)
        {
          mach_port_deallocate (mach_task_self (), newport);
          goto lose_task;
        }

      mach_port_deallocate (mach_task_self (), ports[INIT_PORT_PROC]);
      ports[INIT_PORT_PROC] = newport;
    }

  saveport = ports[INIT_PORT_BOOTSTRAP];
  ports[INIT_PORT_BOOTSTRAP] = bootstrap;

#ifdef HAVE_FILE_EXEC_PATHS
  err = file_exec_paths (executable, task, EXEC_DEFAULTS, name, name,
			 argz, argz_len, 0, 0,
			 fds, fds_type, fds_len,
			 ports, ports_type, ports_len,
			 ints, ints_len, 0, 0, 0, 0);
  if (err == MIG_BAD_ID)
#endif
    err = file_exec (executable, task, EXEC_DEFAULTS,
		     argz, argz_len, 0, 0,
		     fds, fds_type, fds_len,
		     ports, ports_type, ports_len,
		     ints, ints_len, 0, 0, 0, 0);

  mach_port_deallocate (mach_task_self (), bootstrap);
  ports[INIT_PORT_BOOTSTRAP] = saveport;

  if (err)
    goto lose_task;

  err = mach_port_request_notification (mach_task_self (),
                                        bootstrap,
                                        MACH_NOTIFY_NO_SENDERS,
                                        0,
                                        bootstrap,
                                        MACH_MSG_TYPE_MAKE_SEND_ONCE,
                                        &prev_notify);
  if (err)
    goto lose_task;

  err = service_fsys_startup (underlying_open_fn,
                              cookie, bootstrap,
                              timeout, control, task);
 lose_task:
  if (err)
    task_terminate (task);

 lose:
  /* Failure after substitution but before the late saved_auth
     cleanup: put the caller's AUTH back and drop our child refs,
     or the ports array keeps child handles (leaked + wrong for
     the next fetch).  No-ops on the paths that already restored. */
  if (saved_auth != MACH_PORT_NULL)
    {
      if (substituted_auth)
	{
	  mach_port_deallocate (mach_task_self (),
				ports[INIT_PORT_AUTH]);
	  ports[INIT_PORT_AUTH] = saved_auth;
	}
      else
	mach_port_deallocate (mach_task_self (), saved_auth);
      saved_auth = MACH_PORT_NULL;
    }
  if (substituted_proc && ports[INIT_PORT_PROC] != MACH_PORT_NULL)
    {
      mach_port_deallocate (mach_task_self (),
			    ports[INIT_PORT_PROC]);
      ports[INIT_PORT_PROC] = MACH_PORT_NULL;
    }
  if (bootstrap != MACH_PORT_NULL)
    mach_port_destroy (mach_task_self (), bootstrap);
  if (executable != MACH_PORT_NULL)
    mach_port_deallocate (mach_task_self (), executable);
  if (task != MACH_PORT_NULL)
    mach_port_deallocate (mach_task_self (), task);
  if (ports[INIT_PORT_PROC] != MACH_PORT_NULL)
    {
      mach_port_deallocate (mach_task_self (), ports[INIT_PORT_PROC]);
      ports[INIT_PORT_PROC] = MACH_PORT_NULL;
    }

  return err;
}
