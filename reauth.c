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

#include "reauth.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <hurd/auth.h>
#include <hurd/fsys.h>
#include <hurd/iohelp.h>
#include "fsys_reply_U.h"	/* fsys_init_reply (libnetfs reply stubs) */
#include <hurd/netfs.h>
#include <mach.h>
#include <refcount.h>

/* Child auth handle registered via fsys_init (--child-auth-handle),
   or MACH_PORT_NULL.  Set once at startup; read on every reauth. */
static auth_t child_auth_handle = MACH_PORT_NULL;

void
reauth_set_child_auth (auth_t handle)
{
  child_auth_handle = handle;
}

auth_t
reauth_child_auth (void)
{
  return child_auth_handle;
}

struct child_reauth_args
{
  auth_t child_auth;		/* child auth server handle */
  mach_port_t rend_port;	/* rendezvous port (COPY_SEND ref) */
  mach_port_t newright;		/* new protid send right (COPY_SEND ref) */
};

/* Complete the rendezvous against the child auth.  Blocks until a
   client authenticates on the child auth (or the rendezvous dies).
   The ids returned are the child's view of the user (its own root
   handle); they are discarded -- the protid's iouser comes from the
   top-side completion, which is authoritative for this translator. */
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
  free (a);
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
  assert_backtrace (newright != MACH_PORT_NULL);

  /* Release the node lock while blocking on the auth servers and
     the client. */
  pthread_mutex_unlock (&user->po->np->lock);

  /* Child-side relay first (threaded): if a child auth handle is
     registered, a client authenticating there must also wake.  The
     thread blocks until that client arrives (or the rendezvous
     dies); it owns its own COPY_SEND refs.  Spawned BEFORE the
     top-side completion below so both rendezvous registrations race
     the client's auth_user_authenticate wherever it lands. */
  if (child_auth_handle != MACH_PORT_NULL)
    {
      struct child_reauth_args *a = malloc (sizeof *a);
      if (a)
	{
	  pthread_t th;
	  a->child_auth = child_auth_handle;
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
	      free (a);
	      /* Fall through to top-only: a client on the child auth
		 will time out as before, never worse. */
	    }
	}
    }

  err = iohelp_reauth (&newpi->user, netfs_auth_server_port, rend_port,
		       newright, 1);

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
   auth handles.  Only the auth handle is kept: it is the rendezvous
   target for the relay above.  Each call REPLACES the handle (a
   subhurd reboot re-registers); the old handle's refs are dropped.
   The proc handle is deliberately not stored: the overlay never
   calls proc. */
kern_return_t
netfs_S_fsys_init (struct netfs_control *cntl,
		   mach_port_t reply,
		   mach_msg_type_name_t reply_type,
		   mach_port_t proc, auth_t auth)
{
  (void) cntl;
  (void) proc;
  if (child_auth_handle != MACH_PORT_NULL)
    mach_port_deallocate (mach_task_self (), child_auth_handle);
  /* Reply first (startup is single-threaded and blocks on this):
     the handler itself is just the store below. */
  fsys_init_reply (reply, reply_type, 0);
  child_auth_handle = auth;
  return MIG_NO_REPLY;
}
