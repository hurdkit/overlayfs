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

/* reauth.c - Cross-auth io_reauthenticate relay (subhurd overlay plan,
   pending cross-auth fix).

   The normal libnetfs io_reauthenticate completes its rendezvous
   against this translator's own auth server (netfs_auth_server_port,
   the TOP level's auth while the overlay runs there).  A subhurd
   child authenticates against the CHILD's auth server, registered
   here with fsys_init (--child-auth-handle).  The two halves of one
   rendezvous then wait in two different auth servers' pending tables
   forever: glibc fork/exec reauth (dtable reauth) through the overlay
   never returns, wedging every child process after its first fork.

   This override relays: it creates the new protid, completes the
   rendezvous against the TOP auth as usual (ids from the top
   handle), and additionally completes the SAME rendezvous port
   against the CHILD auth handle with the new right, so a client
   authenticating on either auth server wakes with the new port.
   The child-side completion runs on its own thread because
   auth_server_authenticate on the child auth blocks until the client
   calls auth_user_authenticate there; the top-side completion is
   synchronous and drives the client's io_reauthenticate return.

   When no child auth handle is registered (plain top-level mounts)
   this behaves exactly like libnetfs's handler. */

#include "node.h"		/* node_translator_died_by_active (below) */
#include "reauth.h"

#include <stdbool.h>
#include <pthread.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <hurd/auth.h>
#include <hurd/fs.h>
#include <hurd/fshelp.h>
#include <hurd/ports.h>
#include <hurd/fsys.h>
#include <hurd/iohelp.h>
#include "fsys_reply_U.h"	/* fsys_init_reply (libnetfs reply stubs) */
#include <hurd/netfs.h>
#include <mach.h>
#include <mach/task_notify.h>
#include <mach/task_special_ports.h>
#include <refcount.h>

/* Child handles registered via fsys_init, or MACH_PORT_NULL.
   All three share one mutex and a borrowed-reference contract:
   getters return a +1 reference the caller must drop with
   mach_port_deallocate; setters take ownership of the passed
   handle (the old one is dropped under the lock).  The lock is
   what makes replacement safe: a reader can never capture a
   name that set-then-deallocate has just freed (and Mach may
   have reused), and the dealloc-then-publish window in
   fsys_init cannot be observed.  Holds are brief (one load +
   one mod_refs); no RPC runs under the lock. */
static pthread_mutex_t child_handles_lock = PTHREAD_MUTEX_INITIALIZER;
static auth_t child_auth_handle = MACH_PORT_NULL;

static mach_port_t
borrow_handle (mach_port_t h)
{
  if (h != MACH_PORT_NULL)
    mach_port_mod_refs (mach_task_self (), h, MACH_PORT_RIGHT_SEND, 1);
  return h;
}

void
reauth_set_child_auth (auth_t handle)
{
  auth_t old;
  pthread_mutex_lock (&child_handles_lock);
  old = child_auth_handle;
  child_auth_handle = handle;
  pthread_mutex_unlock (&child_handles_lock);
  if (old != MACH_PORT_NULL)
    mach_port_deallocate (mach_task_self (), old);
}

auth_t
reauth_child_auth (void)
{
  auth_t h;
  pthread_mutex_lock (&child_handles_lock);
  h = borrow_handle (child_auth_handle);
  pthread_mutex_unlock (&child_handles_lock);
  return h;
}

/* Child proc handle registered via fsys_init, or MACH_PORT_NULL.
   Used as INIT_PORT_PROC when autostarting translators (autostart.c)
   so they are parented by the child's proc server and inherit the
   child's privileged ports (notably the boot device master). */
static mach_port_t child_proc_handle = MACH_PORT_NULL;
static bool child_proc_relay_worked;

void
reauth_set_child_proc (mach_port_t handle)
{
  mach_port_t old;
  pthread_mutex_lock (&child_handles_lock);
  old = child_proc_handle;
  child_proc_handle = handle;
  child_proc_relay_worked = false;
  pthread_mutex_unlock (&child_handles_lock);
  if (old != MACH_PORT_NULL)
    mach_port_deallocate (mach_task_self (), old);
}

mach_port_t
reauth_child_proc (void)
{
  mach_port_t h;
  pthread_mutex_lock (&child_handles_lock);
  h = borrow_handle (child_proc_handle);
  pthread_mutex_unlock (&child_handles_lock);
  return h;
}

bool
reauth_child_proc_relay_worked (void)
{
  bool worked;
  pthread_mutex_lock (&child_handles_lock);
  worked = child_proc_relay_worked;
  pthread_mutex_unlock (&child_handles_lock);
  return worked;
}

void
reauth_note_child_proc_relay_worked (mach_port_t handle)
{
  pthread_mutex_lock (&child_handles_lock);
  /* The caller's proc reference keeps HANDLE from being recycled. */
  if (child_proc_handle == handle)
    child_proc_relay_worked = true;
  pthread_mutex_unlock (&child_handles_lock);
}

/* Child exec-server file port (see reauth.h).  Discovered by the
   namespace registration thread below; read by exec.c on the
   file_exec_paths hot path under child_handles_lock (borrowed
   reference, dropped by the caller after the forward). */
static mach_port_t child_exec_handle = MACH_PORT_NULL;

void
reauth_set_child_exec (mach_port_t handle)
{
  mach_port_t old;
  pthread_mutex_lock (&child_handles_lock);
  old = child_exec_handle;
  child_exec_handle = handle;
  pthread_mutex_unlock (&child_handles_lock);
  if (old != MACH_PORT_NULL)
    mach_port_deallocate (mach_task_self (), old);
}

mach_port_t
reauth_child_exec (void)
{
  mach_port_t h;
  pthread_mutex_lock (&child_handles_lock);
  h = borrow_handle (child_exec_handle);
  pthread_mutex_unlock (&child_handles_lock);
  return h;
}

/* HURD_PID_KERNEL (hurd/include/pids.h): the kernel task's pid in
   any proc server's table.  The child proc server registers for
   new-task notifications on its kernel proc entry's port
   (proc/main.c register_new_task_notification), and its
   S_mach_notify_new_task handler accepts only that port. */
#define CHILD_HURD_PID_KERNEL 3

/* Upper pid bound for the child-proc table scans in
   register_namespace_thread (kernel pid, startup pid, exec pid).
   Early boot assigns low pids, but a registration that races a
   busy child (gate pool refilling while earlier children run)
   can see the exec server at a much higher pid; 64 truncated
   exec discovery and exec.c silently fell back to the TOP exec
   server, wedging child execs.  1024 covers any plausible child
   population (gate MAX_SLOTS is 255) at the cost of ESRCH replies
   for empty pids, which are cheap.  All three scans share this
   bound so they cannot drift apart. */
#define CHILD_PROC_SCAN_MAX_PID 1024

/* True when ARGS (proc_getprocargs output: NUL-separated argv,
   LEN bytes) has argv0 exactly NAME, optionally also matching
   DIR/NAME.  Exact match on the NUL terminator (not a prefix)
   so "/hurd/executor" does not match "/hurd/exec" and a bare
   "exec" does not match "execute-foo".  Both forms are needed
   because the exec server appears as "/hurd/exec.static" when
   started by bootstrap and as a bare "exec" when found via the
   /servers/exec translated node. */
static bool
argv0_is (const char *args, mach_msg_type_number_t len,
	  const char *name, const char *dir_name)
{
  size_t nlen = strlen (name);
  if (len > nlen && strncmp (args, name, nlen) == 0 && args[nlen] == '\0')
    return true;
  if (dir_name)
    {
      size_t dlen = strlen (dir_name);
      if (len > dlen && strncmp (args, dir_name, dlen) == 0
	  && args[dlen] == '\0')
	return true;
    }
  return false;
}

/* First pid in CHILD_PROC whose argv0 exactly matches one of
   NAMES[0..NNAMES) (or NAMES[i] with a "/" basename form via
   argv0_is's dir_name arm), or -1.  One scan loop for the kernel,
   startup and exec discoveries below: each used to hand-roll the
   proc_getprocargs + vm_deallocate dance, and a missed deallocate
   leaked the args buffer per pid per retry.  Empty pids answer
   ESRCH and are skipped. */
static pid_t
find_pid_by_argv0_from (mach_port_t child_proc,
			const char *const *names, size_t nnames,
			pid_t start_pid)
{
  pid_t pid;
  for (pid = start_pid; pid <= CHILD_PROC_SCAN_MAX_PID; pid++)
    {
      char *args = NULL;
      mach_msg_type_number_t len = 0;
      bool match = false;
      size_t i;
      if (proc_getprocargs (child_proc, pid, &args, &len) == 0 && args)
	{
	  for (i = 0; i < nnames; i++)
	    if (argv0_is (args, len, names[i], NULL))
	      { match = true; break; }
	}
      if (args)
	vm_deallocate (mach_task_self (), (vm_address_t) args, len);
      if (match)
	return pid;
    }
  return -1;
}

static pid_t
find_pid_by_argv0 (mach_port_t child_proc,
		   const char *const *names, size_t nnames)
{
  return find_pid_by_argv0_from (child_proc, names, nnames, 1);
}

/* Register this task as a member of the child's task namespace in
   the TOP proc server: proc_make_task_namespace on our own proc
   entry, with the child proc server's kernel-proc port as the
   notification target.  The top proc server then relays
   mach_notify_new_task for tasks this task creates (autostarted
   translators) directly to the child proc server, which creates
   their proc records -- without this, the child's proc server
   cannot discover tasks created by this (top-level) task: its
   pseudo host-priv pset enumeration only reaches tasks boot has
   relayed, and proc_task2proc there fails ESRCH.  Best-effort and
   idempotent (EBUSY on re-registration): on any failure autostart
   simply keeps the top-level proc/auth behaviour.  Runs on a
   detached thread; borrows child_proc_handle via the getter
   (dropped on every exit path below). */
static void *
register_namespace_thread (void *arg)
{
  mach_port_t child_proc = reauth_child_proc ();
  int attempt;

  (void) arg;
  if (child_proc == MACH_PORT_NULL)
    return NULL;
  /* The kernel task's pid in the child proc server is not fixed
     (the header value is for the main Hurd): find it by scanning
     proc args for the canonical "gnumach" argv that
     frob_kernel_process installs, retrying briefly because
     registration races startup's frob step. */
  for (attempt = 0; attempt < 60; attempt++)
    {
      mach_port_t ktask = MACH_PORT_NULL, kproc = MACH_PORT_NULL;
      error_t err = 0;
      pid_t pid;

      {
	const char *const kernel_names[] = { "gnumach" };
	pid = find_pid_by_argv0 (child_proc, kernel_names, 1);
	if (pid > 0)
	  {
	    err = proc_pid2task (child_proc, pid, &ktask);
	    if (!err)
	      err = proc_task2proc (child_proc, ktask, &kproc);
	  }
      }
      if (kproc)
	{
	  mach_port_t myproc = getproc ();
	  /* First teach the child proc server about THIS task: relay
	     a new-task notification for ourselves with the child's
	     startup task as parent (known to the child proc server).
	     Without a record here, the child proc server drops the
	     top-level relay for tasks we create (its handler looks
	     the parent up by task and fails ESRCH).  The notification
	     port must be the child proc server's kernel proc port. */
	  mach_port_t startup_task = MACH_PORT_NULL;
	  {
	    const char *const startup_names[] = { "/hurd/startup" };
	    pid_t spid = find_pid_by_argv0 (child_proc, startup_names, 1);
	    if (spid > 0)
	      proc_pid2task (child_proc, spid, &startup_task);
	  }
	  if (startup_task != MACH_PORT_NULL)
	    {
	      mach_port_mod_refs (mach_task_self (), mach_task_self (),
				  MACH_PORT_RIGHT_SEND, 1);
	      mach_port_mod_refs (mach_task_self (), startup_task,
				  MACH_PORT_RIGHT_SEND, 1);
	      err = mach_notify_new_task (kproc, mach_task_self (),
					  startup_task);
	      if (err)
	fprintf (stderr, "overlayfs: namespace: self-notify err=%d\n",
		 err);
	      mach_port_deallocate (mach_task_self (), startup_task);
	    }
	  else
	    fprintf (stderr, "overlayfs: namespace: startup task not found\n");
	  /* kproc is a send right obtained from task2proc (not a
	     receive right like boot's notification port), so it must
	     travel as COPY_SEND, not MAKE_SEND. */
	  err = proc_make_task_namespace (myproc, kproc,
					  MACH_MSG_TYPE_COPY_SEND);
	  if (err)
	    fprintf (stderr, "overlayfs: namespace: make err=%d (%s)\n",
		     err, strerror (err));
	  mach_port_deallocate (mach_task_self (), kproc);
	  if (MACH_PORT_VALID (ktask))
	    mach_port_deallocate (mach_task_self (), ktask);
	  /* Discover the child's exec server for exec.c: forwarding
	     file_exec_paths to a /servers/exec lookup from this task's
	     root reaches the TOP exec server, whose handlers then
	     reauthenticate the child's ports against the top auth and
	     wedge (observed: top exec threads parked in mach_msg send
	     on the child's file protid, child exec idle).  The child's
	     exec task is in the child proc table.  Its bootstrap port
	     is the bootstrap fs's execboot port, whose only RPC is
	     fsys_startup: that returns the underlying /servers/exec
	     node on the bootstrap root (libdiskfs
	     diskfs_execboot_fsys_startup), which is exactly the node
	     file_get_translator_cntl needs to reach the exec server's
	     control port, and fsys_getroot on that control yields the
	     exec root protid -- the same handoff libdiskfs boot-start.c
	     performs at bootstrap.  Best-effort: on any failure exec.c
	     falls back to the top lookup. */
	  {
	    /* Exact argv0 candidates: "/hurd/exec.static"
	       (bootstrap-started), "/hurd/exec", and bare "exec"
	       (via the /servers/exec node).  A prefix match on
	       "exec" also caught unrelated procs whose argv0 merely
	       starts with those letters.  The from-scan preserves
	       the try-each-candidate semantics: a pid whose
	       bootstrap handoff fails falls through to the next. */
	    static const char *const exec_names[] = {
	      "/hurd/exec.static", "/hurd/exec", "exec"
	    };
	    pid_t epid;
	    for (epid = find_pid_by_argv0_from (child_proc, exec_names, 3, 1);
		 epid > 0;
		 epid = find_pid_by_argv0_from (child_proc, exec_names, 3,
					       epid + 1))
	      {
		{
		  task_t etask = MACH_PORT_NULL;
		  mach_port_t eboot = MACH_PORT_NULL, enode = MACH_PORT_NULL;
		  mach_port_t ectl = MACH_PORT_NULL, eroot = MACH_PORT_NULL;
		  mach_port_t dummy = MACH_PORT_NULL;
		  uid_t idlist[3] = { 0, 0, 0 };
		  retry_type eretry;
		  string_t ename;
		  err = proc_pid2task (child_proc, epid, &etask);
		  if (err)
		    continue;
		  err = task_get_special_port (etask, TASK_BOOTSTRAP_PORT,
					       &eboot);
		  mach_port_deallocate (mach_task_self (), etask);
		  if (err || !MACH_PORT_VALID (eboot))
		    continue;
		  /* fsys_startup stores the ctl we hand it in a now-dead
		     libdiskfs static; give it a real (unused) port. */
		  mach_port_allocate (mach_task_self (),
				      MACH_PORT_RIGHT_RECEIVE, &dummy);
		  mach_port_insert_right (mach_task_self (), dummy, dummy,
					  MACH_MSG_TYPE_MAKE_SEND);
		  err = fsys_startup (eboot, 0, dummy, MACH_MSG_TYPE_COPY_SEND,
				      &enode);
		  mach_port_deallocate (mach_task_self (), dummy);
		  mach_port_deallocate (mach_task_self (), eboot);
		  if (err || !MACH_PORT_VALID (enode))
		    continue;
		  err = file_get_translator_cntl (enode, &ectl);
		  if (err || !MACH_PORT_VALID (ectl))
		    {
		      mach_port_deallocate (mach_task_self (), enode);
		      continue;
		    }
		  err = fsys_getroot (ectl, enode, MACH_MSG_TYPE_COPY_SEND,
				      idlist, 3, idlist, 3, 0,
				      &eretry, ename, &eroot);
		  mach_port_deallocate (mach_task_self (), ectl);
		  mach_port_deallocate (mach_task_self (), enode);
		  if (!err && MACH_PORT_VALID (eroot)
		      && eretry == FS_RETRY_NORMAL && ename[0] == '\0')
		    {
		      reauth_set_child_exec (eroot);
		    }
		  else if (MACH_PORT_VALID (eroot))
		    mach_port_deallocate (mach_task_self (), eroot);
		  break;
		}
	      }
	  }
	  mach_port_deallocate (mach_task_self (), child_proc);
	  return NULL;
	}
      {
	struct timespec ts = { 0, 500 * 1000 * 1000 };
	nanosleep (&ts, NULL);
      }
    }
  fprintf (stderr, "overlayfs: namespace: kernel pid not found\n");
  mach_port_deallocate (mach_task_self (), child_proc);
  return NULL;
}

struct child_reauth_args
{
  auth_t child_auth;		/* child auth server handle */
  mach_port_t rend_port;	/* rendezvous port (COPY_SEND ref) */
  mach_port_t newright;		/* new protid send right (COPY_SEND ref) */
  /* The ids the child auth returned, for the calling thread to adopt
     when the client authenticated on the child auth only (see
     netfs_S_io_reauthenticate).  Guarded by lock; done broadcast. */
  pthread_mutex_t lock;
  pthread_cond_t done_cond;
  bool done;
  int refs;			/* thread + caller each drop theirs */
  uid_t *uids, *gids;
  mach_msg_type_number_t nuids, ngids;
};

/* Drop one ref on A (relay thread or caller); frees A and its id
   copies at zero.  Caller must NOT hold a->lock.  Returns true when
   A was freed (the pointer is then dangling). */
static bool
child_reauth_release (struct child_reauth_args *a)
{
  bool freed = false;
  pthread_mutex_lock (&a->lock);
  if (--a->refs == 0)
    {
      pthread_mutex_unlock (&a->lock);
      free (a->uids);
      free (a->gids);
      pthread_mutex_destroy (&a->lock);
      pthread_cond_destroy (&a->done_cond);
      free (a);
      freed = true;
    }
  else
    pthread_mutex_unlock (&a->lock);
  return freed;
}

/* Complete the rendezvous against the child auth.  Blocks until a
   client authenticates on the child auth (or the rendezvous dies).
   The ids returned are the child's view of the user (its own root
   handle); they are discarded -- the protid's iouser comes from the
   top-side completion, which is authoritative for this translator.
   (Superseded: child-auth clients complete ONLY here, so the ids are
   kept for the caller to adopt -- see the adoption in
   netfs_S_io_reauthenticate.) */
static void *
child_reauth_thread (void *arg)
{
  struct child_reauth_args *a = arg;
  uid_t *euids = NULL, *auids = NULL, *egids = NULL, *agids = NULL;
  mach_msg_type_number_t neuids = 0, nauids = 0, negids = 0, nagids = 0;
  error_t err;

  do
    err = auth_server_authenticate (a->child_auth, a->rend_port,
				    MACH_MSG_TYPE_COPY_SEND,
				    a->newright, MACH_MSG_TYPE_COPY_SEND,
				    &euids, &neuids, &auids, &nauids,
				    &egids, &negids, &agids, &nagids);
  while (err == EINTR);

  /* Keep the ids for adoption (see the header): merge effective and
     auxiliary exactly as iohelp_reauth does.  Copies, because the
     caller may outlive this thread's stack buffers below. */
  pthread_mutex_lock (&a->lock);
  if (!err)
    {
      a->nuids = neuids + nauids;
      a->ngids = negids + nagids;
      a->uids = malloc ((a->nuids ?: 1) * sizeof (uid_t));
      a->gids = malloc ((a->ngids ?: 1) * sizeof (uid_t));
      if (a->uids)
	{
	  memcpy (a->uids, euids, neuids * sizeof (uid_t));
	  memcpy (a->uids + neuids, auids, nauids * sizeof (uid_t));
	}
      else
	a->nuids = 0;
      if (a->gids)
	{
	  memcpy (a->gids, egids, negids * sizeof (uid_t));
	  memcpy (a->gids + negids, agids, nagids * sizeof (uid_t));
	}
      else
	a->ngids = 0;
    }
  a->done = true;
  pthread_cond_broadcast (&a->done_cond);
  pthread_mutex_unlock (&a->lock);

  if (euids) vm_deallocate (mach_task_self (), (vm_address_t) euids,
			    neuids * sizeof (uid_t));
  if (auids) vm_deallocate (mach_task_self (), (vm_address_t) auids,
			    nauids * sizeof (uid_t));
  if (egids) vm_deallocate (mach_task_self (), (vm_address_t) egids,
			    negids * sizeof (uid_t));
  if (agids) vm_deallocate (mach_task_self (), (vm_address_t) agids,
			    nagids * sizeof (uid_t));
  mach_port_deallocate (mach_task_self (), a->rend_port);
  mach_port_deallocate (mach_task_self (), a->newright);
  /* The thread held its own +1 ref on the child auth handle (taken
     at spawn, like rend/newright) so a concurrent fsys_init
     re-registration deallocating the global cannot strand it. */
  mach_port_deallocate (mach_task_self (), a->child_auth);
  /* Drop the thread's ref; the caller drops its own when done
     adopting (see netfs_S_io_reauthenticate). */
  child_reauth_release (a);
  return NULL;
}

kern_return_t
netfs_S_io_reauthenticate (struct protid *user, mach_port_t rend_port)
{
  error_t err;
  struct protid *newpi;
  mach_port_t newright;

  if (!user)
    return EOPNOTSUPP;

  /* This routine must carefully ignore EINTR because we
     are a simpleroutine, so callers won't know to restart. */
  refcount_ref (&user->po->refcnt);
  pthread_mutex_lock (&user->po->np->lock);
  do
    newpi = netfs_make_protid (user->po, 0);
  while (! newpi && errno == EINTR);
  if (! newpi)
    {
      refcount_deref (&user->po->refcnt);
      pthread_mutex_unlock (&user->po->np->lock);
      return errno;
    }

  newright = ports_get_send_right (newpi);
  if (newright == MACH_PORT_NULL)
    {
      /* OOM/resource exhaustion: fail this reauth, do not abort the
	 translator (upstream asserts here).  newpi was made under
	 the node lock above; release it and the peropen ref. */
      error_t nerr = errno ? errno : ENOMEM;
      ports_port_deref (newpi);
      refcount_deref (&user->po->refcnt);
      pthread_mutex_unlock (&user->po->np->lock);
      return nerr;
    }

  /* Release the node lock while blocking on the auth servers and
     the client. */
  pthread_mutex_unlock (&user->po->np->lock);

  /* Child-side relay first (threaded): if a child auth handle is
     registered, a client authenticating there must also wake.  The
     thread blocks until that client arrives (or the rendezvous
     dies); it owns its own COPY_SEND refs.  Spawned BEFORE the
     top-side completion below so both rendezvous registrations race
     the client's auth_user_authenticate wherever it lands. */
  struct child_reauth_args *a = NULL;
  auth_t borrowed_auth = reauth_child_auth ();
  if (borrowed_auth != MACH_PORT_NULL)
    {
      a = malloc (sizeof *a);
      if (a)
	{
	  pthread_t th;
	  memset (a, 0, sizeof *a);
	  pthread_mutex_init (&a->lock, NULL);
	  pthread_cond_init (&a->done_cond, NULL);
	  a->refs = 2;		/* relay thread + this caller */
	  /* The getter's +1 is the thread's own reference (dropped
	     by child_reauth_release); no extra mod_refs needed. */
	  a->child_auth = borrowed_auth;
	  borrowed_auth = MACH_PORT_NULL;
	  /* The thread owns its own references: rend_port arrives as a
	     MOVE_SEND-style message right that the top-side completion
	     below also consumes, and newright is deallocated below
	     after iohelp_reauth.  Without +1 refs the thread races
	     those deallocations (observed: "deallocating a bogus port"
	     in the kernel log, then dead rights). */
	  mach_port_mod_refs (mach_task_self (), rend_port,
			      MACH_PORT_RIGHT_SEND, 1);
	  mach_port_mod_refs (mach_task_self (), newright,
			      MACH_PORT_RIGHT_SEND, 1);
	  a->rend_port = rend_port;
	  a->newright = newright;
	  if (pthread_create (&th, NULL, child_reauth_thread, a) == 0)
	    pthread_detach (th);
	  else
	    {
	      mach_port_deallocate (mach_task_self (), rend_port);
	      mach_port_deallocate (mach_task_self (), newright);
	      mach_port_deallocate (mach_task_self (), a->child_auth);
	      pthread_mutex_destroy (&a->lock);
	      pthread_cond_destroy (&a->done_cond);
	      free (a);
	      a = NULL;
	      /* Fall through to top-only: a client on the child auth
		 will time out as before, never worse. */
	    }
	}
    }

  if (borrowed_auth != MACH_PORT_NULL)
    mach_port_deallocate (mach_task_self (), borrowed_auth);

  err = iohelp_reauth (&newpi->user, netfs_auth_server_port, rend_port,
		       newright, 1);

  /* If the client authenticated on the CHILD auth only, the top-side
     completion above timed the rendezvous out and permit_failure left
     an empty iouser.  Adopt the child side's ids instead (short grace
     wait: the relay thread returns at the same rendezvous the top
     side just lost). */
  if (a && newpi->user && newpi->user->uids->num == 0
      && newpi->user->gids->num == 0)
    {
      struct timespec ts;

      clock_gettime (CLOCK_REALTIME, &ts);
      ts.tv_sec += 2;
      pthread_mutex_lock (&a->lock);
      while (!a->done)
	if (pthread_cond_timedwait (&a->done_cond, &a->lock, &ts) != 0)
	  break;
      if (a->nuids || a->ngids)
	{
	  idvec_clear (newpi->user->uids);
	  idvec_clear (newpi->user->gids);
	  idvec_set_ids (newpi->user->uids, a->uids, a->nuids);
	  idvec_set_ids (newpi->user->gids, a->gids, a->ngids);
	}
      /* The adoption copied the ids into newpi->user; drop the
	 relay's copies (still lock-held for nuids stability). */
      free (a->uids);
      free (a->gids);
      a->uids = a->gids = NULL;
      a->nuids = a->ngids = 0;
      pthread_mutex_unlock (&a->lock);
      if (child_reauth_release (a))
	a = NULL;
    }
  else if (a)
    {
      if (child_reauth_release (a))
	a = NULL;
    }

  pthread_mutex_lock (&user->po->np->lock);
  /* rend_port: consumed by iohelp_reauth's auth_server_authenticate
     (COPY_SEND) and by the relay thread's own +1 ref.  Deallocate our
     message right unconditionally (libnetfs does so on success; on
     failure the rights are already gone, and the thread's ref keeps
     its copy valid until it exits). */
  mach_port_deallocate (mach_task_self (), rend_port);
  mach_port_deallocate (mach_task_self (), newright);
  mach_port_move_member (mach_task_self (), newpi->pi.port_right,
			 netfs_port_bucket->portset);
  pthread_mutex_unlock (&user->po->np->lock);
  ports_port_deref (newpi);
  return err;
}

/* fsys_init override (libnetfs's is weak): called by the child's
   /hurd/startup (via the bootstrap fs's fsys_init chain -- see the
   subhurd plan's cross-auth fix design) with the child's proc and
   auth handles.  The auth handle is the relay's rendezvous target
   above; the proc handle is kept for autostart.c (translators
   autostarted through this overlay must be children of the child's
   proc server, or they inherit the top level's privileged ports).
   Each call REPLACES both handles (a subhurd reboot re-registers);
   the old handles' refs are dropped. */
kern_return_t
netfs_S_fsys_init (struct netfs_control *cntl,
		   mach_port_t reply,
		   mach_msg_type_name_t reply_type,
		   mach_port_t proc, auth_t auth)
{
  (void) cntl;
  /* Publish-then-drop via the setters (each drops the old handle
     under lock discipline): no window where the globals hold a
     freed name, and no leak of the replaced references. */
  reauth_set_child_proc (proc);
  /* Reply first (startup is single-threaded and blocks on this):
     the handler itself is just the store below.  Namespace
     registration runs on a detached thread for the same reason:
     proc_make_task_namespace blocks on the top proc server, which
     must not delay startup's fsys_init reply. */
  fsys_init_reply (reply, reply_type, 0);
  reauth_set_child_auth (auth);
  if (proc != MACH_PORT_NULL)
    {
      pthread_t th;
      if (pthread_create (&th, NULL, register_namespace_thread, NULL) == 0)
	pthread_detach (th);
    }
  return MIG_NO_REPLY;
}

/* Dead-name sweep (formerly dead-name.c, folded here: both are
   original-code weak-symbol overrides with no upstream twin to
   diff against, unlike the three near-copy overrides).

   libnetfs's ports_dead_name removes only the fshelp translator-list
   entry; transbox->active is never cleared there, so a node whose
   translator died keeps serving the dead control port ("Translator
   died" on every lookup) and, in the overlay, stays indexed forever
   because netfs_try_dropping_softrefs retains translated nodes.
   This override (libports' ports_dead_name is weak) additionally
   walks the node index by identity once per dead name, clearing any
   matching node's active port via node_translator_died_by_active so
   the next lookup restarts the translator.  libdiskfs nodes survive
   a stale active port because they are inode-backed; overlay nodes
   are ephemeral, so they must be pruned here (see node.c).  The
   netfs_node_norefs KEY_NONE assert is preserved: unindexing happens
   only under cache_lock with a hard-ref recheck, exactly as in
   netfs_try_dropping_softrefs. */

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
