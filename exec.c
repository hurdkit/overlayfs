/*
   Copyright (C) 1996, 1997, 2000, 2001, 2002, 2010 Free Software Foundation, Inc.
   Written by Michael I. Bushnell, p/BSG.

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

/* exec.c - file_exec_paths override: child-auth exec reauth relay.
 *
 * libnetfs's netfs_S_file_exec_paths calls fshelp_exec_reauth with
 * netfs_auth_server_port (this translator's own auth handle: while
 * the overlay runs in the top level that is a TOP auth handle).
 * For a child citizen the portarray/fds it hands over were
 * authenticated on the CHILD auth server, so exec_reauth's
 * auth_user_authenticate rendezvous waits in the top auth server's
 * pending_users while the fd servers' io_reauthenticate handlers
 * wait in the child auth server's pending_servers (or the reverse
 * for top citizens).  Neither half ever wakes and the exec hangs
 * forever inside the overlay, before the exec server is even
 * contacted (observed: sshd-session blocked in file_exec_paths,
 * overlay thread blocked in auth_user_authenticate on the top auth,
 * no exec-server handler thread anywhere).
 *
 * The io_reauthenticate relay in reauth.c cannot help here: that
 * handler only runs when a server completes a rendezvous against
 * THIS translator's auth handle, but exec_reauth rendezvouses
 * against the client's ports directly, bypassing the overlay.
 *
 * Fix: when a child auth handle is registered (fsys_init), run the
 * same pre-exec reauthentication libnetfs would, but with the CHILD
 * auth handle.  Child citizens then rendezvous coherently on the
 * child auth (their fd servers complete there via the relay), and
 * the newauth handle installed into portarray is a child handle.
 * Non-suid files never reach fshelp_exec_reauth in libnetfs either,
 * so the common case is unchanged -- which is also why plain execs
 * of non-suid binaries from shells worked while sshd's suid-aware
 * path wedged.  Without a registered child auth this file is not
 * linked into the handler path differently: the override below is
 * a verbatim copy of libnetfs's file-exec.c with the auth handle
 * substituted, so plain top-level mounts behave identically.
 */

#include <errno.h>
#include <fcntl.h>
#include <idvec.h>
#include <pthread.h>
#include <string.h>
#include <sys/stat.h>

#include <hurd/exec.h>
#include <hurd/fshelp.h>
#include <hurd/iohelp.h>
#include <hurd/netfs.h>
#include <hurd/paths.h>

#include "fs_S.h"
#include "reauth.h"

/* libnetfs's exec-server port.  libnetfs defines it in file-exec.o
   via execserver.h's tentative definition; defining it here keeps
   the linker from pulling that object (whose strong
   netfs_S_file_exec_paths would collide with this override).
   Lazily resolved below exactly as libnetfs does. */
file_t _netfs_exec;

/* Cached TOP exec-server handle (see the selection block in
   netfs_S_file_exec_paths).  Invalidated when a forward fails with
   a dead-destination error: the top exec server restarted
   underneath us, and without invalidation every later exec would
   wedge on the dead port until this translator restarts.  The
   child handle needs no such logic: reauth.c replaces it on
   re-registration and the old child's exec fails cleanly.

   Synchronised with a dedicated mutex (not _netfs_exec's own
   cell): readers take a +1 reference under the lock and hand it
   back to the caller, who drops it after the forward.  The bare
   name is never used unlocked, so a concurrent invalidation
   cannot deallocate (and Mach cannot reuse) a name another
   thread is about to send on, and concurrent first resolvers
   cannot leak the overwritten right.  The lock is uncontended
   in practice (one brief hold per exec). */
static pthread_mutex_t top_exec_lock = PTHREAD_MUTEX_INITIALIZER;

static file_t
top_exec_cached (void)
{
  file_t srv;
  pthread_mutex_lock (&top_exec_lock);
  if (_netfs_exec == MACH_PORT_NULL)
    _netfs_exec = file_name_lookup (_SERVERS_EXEC, 0, 0);
  srv = _netfs_exec;
  if (srv != MACH_PORT_NULL)
    mach_port_mod_refs (mach_task_self (), srv,
			MACH_PORT_RIGHT_SEND, 1);
  pthread_mutex_unlock (&top_exec_lock);
  return srv;
}

static void
top_exec_release (file_t srv)
{
  if (srv != MACH_PORT_NULL)
    mach_port_deallocate (mach_task_self (), srv);
}

static void
top_exec_invalidate (file_t stale)
{
  pthread_mutex_lock (&top_exec_lock);
  if (_netfs_exec == stale)
    {
      mach_port_deallocate (mach_task_self (), _netfs_exec);
      _netfs_exec = MACH_PORT_NULL;
    }
  pthread_mutex_unlock (&top_exec_lock);
}

kern_return_t
netfs_S_file_exec_paths (struct protid *cred,
			 task_t task,
			 int flags,
			 const_string_t path,
			 const_string_t abspath,
			 const char *argv,
			 mach_msg_type_number_t argvlen,
			 const char *envp,
			 mach_msg_type_number_t envplen,
			 const mach_port_t *fds,
			 mach_msg_type_number_t fdslen,
			 const mach_port_t *portarray,
			 mach_msg_type_number_t portarraylen,
			 const int *intarray,
			 mach_msg_type_number_t intarraylen,
			 const mach_port_t *deallocnames,
			 mach_msg_type_number_t deallocnameslen,
			 const mach_port_t *destroynames,
			 mach_msg_type_number_t destroynameslen)
{
  struct node *np;
  error_t err;
  uid_t uid;
  gid_t gid;
  mode_t mode;
  int suid, sgid;
  mach_port_t right, cred_right;
  /* The auth server the pre-exec reauthentication must rendezvous
     on: the registered child auth for child citizens, this
     translator's own handle otherwise (see the file header). */
  auth_t exec_auth;
  /* Exec server chosen above for the forward at the end. */
  file_t execsrv;
  int borrowed_auth = 0;	/* exec_auth is a borrowed child ref */

  if (!cred)
    return EOPNOTSUPP;

  /* The exec server to forward to: the child's own exec server
     when one was discovered at fsys_init registration (reauth.c),
     else a /servers/exec lookup from this task's root -- which is
     the TOP exec server while the overlay runs at the top level.
     Forwarding a child citizen's exec there wedges its handler
     threads on the child's file protid (auth mismatch in the
     loading path), so the child port is preferred whenever a
     child auth handle is registered. */
  file_t child_exec = reauth_child_exec ();
  int from_top_cache = 0;
  execsrv = child_exec;
  if (execsrv == MACH_PORT_NULL)
    {
      execsrv = top_exec_cached ();
      from_top_cache = execsrv != MACH_PORT_NULL;
    }
  if (execsrv == MACH_PORT_NULL)
    return EOPNOTSUPP;

  if ((cred->po->openstat & O_EXEC) == 0)
    return EBADF;

  np = cred->po->np;

  pthread_mutex_lock (&np->lock);
  mode = np->nn_stat.st_mode;
  uid = np->nn_stat.st_uid;
  gid = np->nn_stat.st_gid;
  err = netfs_validate_stat (np, cred->user);
  pthread_mutex_unlock (&np->lock);

  if (err)
    return err;

  if (!((mode & (S_IXUSR|S_IXGRP|S_IXOTH))
	|| ((mode & S_IUSEUNK) && (mode & (S_IEXEC << S_IUNKSHIFT)))))
    return EACCES;

  if ((mode & S_IFMT) == S_IFDIR)
    return EACCES;

  suid = mode & S_ISUID;
  sgid = mode & S_ISGID;
  if (suid || sgid)
    {
      int secure = 0;
      error_t get_file_ids (struct idvec *uidsvec, struct idvec *gidsvec)
	{
	  error_t err;

	  err = idvec_merge (uidsvec, cred->user->uids);
	  if (! err)
	    err = idvec_merge (gidsvec, cred->user->gids);

	  return err;
	}

      exec_auth = reauth_child_auth ();
      if (exec_auth == MACH_PORT_NULL)
	exec_auth = netfs_auth_server_port;
      else
	borrowed_auth = 1;	/* drop after fshelp_exec_reauth */

      err =
	fshelp_exec_reauth (suid, uid, sgid, gid,
			    exec_auth, get_file_ids,
			    (mach_port_t *) portarray, portarraylen,
			    (mach_port_t *) fds, fdslen, &secure);
      if (borrowed_auth)
	mach_port_deallocate (mach_task_self (), exec_auth);
      if (secure)
	flags |= EXEC_SECURE | EXEC_NEWTASK;
    }

  /* If the user can't read the file, then we should use a new task,
     which would be inaccessible to the user.  Actually, this doesn't
     work, because the proc server will still give out the task port
     to the user.  Too many things depend on that that it can't be
     changed.  So this vague attempt isn't even worth trying.  */
#if 0
  if (diskfs_access (np, S_IREAD, cred))
    flags |= EXEC_NEWTASK;
#endif

  if (err)
    return err;

  struct iouser *user;
  struct protid *newpi;
  struct peropen *newpo;

  err = iohelp_dup_iouser (&user, cred->user);
  if (err)
    return err;

  newpo = netfs_make_peropen (np, O_READ, cred->po);
  if (!newpo)
    {
      err = errno;
      goto free_user;
    }

  newpi = netfs_make_protid (newpo, user);
  if (!newpi)
    {
      err = errno;
      goto release_newpo;
    }

  right = ports_get_send_right (newpi);

  /* Add a gratuitous send right on the protid to avoid a no-sender, and thus
     interrupt the exec, just because we are precisely replacing the calling
     process!  */
  cred_right = ports_get_send_right (cred);
#ifdef HAVE_EXEC_EXEC_PATHS
  err = exec_exec_paths (execsrv,
			 right, MACH_MSG_TYPE_COPY_SEND,
			 task, flags, path, abspath,
			 argv, argvlen, envp, envplen,
			 fds, MACH_MSG_TYPE_COPY_SEND, fdslen,
			 portarray, MACH_MSG_TYPE_COPY_SEND,
			 portarraylen,
			 intarray, intarraylen,
			 deallocnames, deallocnameslen,
			 destroynames, destroynameslen);
  /* For backwards compatibility.  Just drop it when we kill exec_exec.  */
  if (err == MIG_BAD_ID)
#endif
    err = exec_exec (execsrv,
		     right, MACH_MSG_TYPE_COPY_SEND,
		     task, flags, argv, argvlen, envp, envplen,
		     fds, MACH_MSG_TYPE_COPY_SEND, fdslen,
		     portarray, MACH_MSG_TYPE_COPY_SEND,
		     portarraylen,
		     intarray, intarraylen,
		     deallocnames, deallocnameslen,
		     destroynames, destroynameslen);

  /* A dead TOP exec server must not poison the cache forever (see
     top_exec_invalidate).  Child-handle failures are not cached
     here: reauth.c owns that handle's lifecycle.  top_exec_cached
     handed us a +1 reference; drop it after the invalidation
     check (which compares names under the cache lock). */
  if ((err == MACH_SEND_INVALID_DEST || err == MIG_SERVER_DIED)
      && from_top_cache)
    top_exec_invalidate (execsrv);
  if (from_top_cache)
    top_exec_release (execsrv);
  else if (child_exec != MACH_PORT_NULL)
    mach_port_deallocate (mach_task_self (), child_exec);

  mach_port_deallocate (mach_task_self (), right);
  mach_port_deallocate (mach_task_self (), cred_right);
  ports_port_deref (newpi);

  if (! err)
    {
      mach_msg_type_number_t i;

      mach_port_deallocate (mach_task_self (), task);
      for (i = 0; i < fdslen; i++)
	mach_port_deallocate (mach_task_self (), fds[i]);
      for (i = 0; i < portarraylen; i++)
	mach_port_deallocate (mach_task_self (), portarray[i]);
    }

  return err;

 release_newpo:
  netfs_release_peropen (newpo);

 free_user:
  iohelp_free_iouser (user);
  return err;
}

kern_return_t
netfs_S_file_exec (struct protid *cred,
		   task_t task,
		   int flags,
		   const_data_t argv,
		   mach_msg_type_number_t argvlen,
		   const_data_t envp,
		   mach_msg_type_number_t envplen,
		   const mach_port_t *fds,
		   mach_msg_type_number_t fdslen,
		   const mach_port_t *portarray,
		   mach_msg_type_number_t portarraylen,
		   const int *intarray,
		   mach_msg_type_number_t intarraylen,
		   const mach_port_t *deallocnames,
		   mach_msg_type_number_t deallocnameslen,
		   const mach_port_t *destroynames,
		   mach_msg_type_number_t destroynameslen)
{
  return netfs_S_file_exec_paths (cred,
				  task,
				  flags,
				  "",
				  "",
				  argv, argvlen,
				  envp, envplen,
				  fds, fdslen,
				  portarray, portarraylen,
				  intarray, intarraylen,
				  deallocnames, deallocnameslen,
				  destroynames, destroynameslen);
}
