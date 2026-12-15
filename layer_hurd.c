/* layer_hurd.c - Every RPC the overlay sends to a layer.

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

#include "layer.h"
#include "merge.h"              /* merge_wh_target: OCI .wh. whiteouts */
#include "stats.h"

#include <dirent.h>
#include <fcntl.h>
#include <hurd.h>
#include <hurd/auth.h>
#include <hurd/fs.h>
#include <hurd/ifsock.h>
#include <hurd/interrupt.h>
#include <hurd/io.h>
#include <hurd/paths.h>
#include <hurd/signal.h>
#include <limits.h>
#include <mach.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/statfs.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

static error_t layer_err (kern_return_t err);
static void port_drop (mach_port_t port);
static void port_retain (mach_port_t port);

/* Layer-RPC deadlines (--layer-timeout=SECONDS).

   A layer is another server: a hung one must not wedge the overlay
   forever while holding a node lock (or mut_lock, stalling every
   mutation).  Each MIG call into a layer is bracketed by
   rpc_begin (port) / rpc_end, which record a per-thread deadline in
   a table keyed by thread, remembering the TARGET port of the call
   in flight.  A watchdog thread that finds a deadline passed sends
   interrupt_operation to that port: libports-based servers (ext2fs,
   libnetfs, libdiskfs) then cancel the serving thread for the
   wedged request and reply EINTR, which our stub returns and
   rpc_end maps to ETIMEDOUT.  Our own thread is never touched.

   Why not hurd_thread_cancel (the obvious mechanism, and the one
   _hurd_intr_rpc_mach_msg honours)?  Measured live: cancelling a
   thread inside a client stub aborts it -- glibc's thread-cancel.c
   hurd_check_cancel asserts when cancellation is delivered inside a
   critical section, and stub setup/teardown (malloc, mutex fast
   paths) holds one at arbitrary points; the whole overlay task died
   with SIGABRT on the first timed-out call.  libports cancelling its
   own demuxer threads is safe because those threads block in plain
   mach_msg with no critical section held.  Server-side interrupt
   has none of these hazards; its cost is collateral: interrupt hits
   every in-flight RPC on that one port object, so a sibling thread
   sharing the object fails transiently with EINTR.  A port wedged
   on a hung layer leaves its siblings wedged anyway.

   rpc_end takes the RAW stub return and returns the mapped error_t:
   call sites write "err = rpc_end (mig (...))" and never layer_err
   the result themselves.  (layer_err cannot run first: it maps the
   plain EINTR of a cancelled stub to EIO, losing the timeout.)

   The deadline is per RPC, not per operation: only the single call
   in flight is bounded, so a long copy-up of many chunks is bounded
   chunk by chunk.  0 (the default when the option is absent)
   leaves layer_set_timeout a no-op, so rpc_begin never opens a
   bracket and rpc_end is just layer_err: behaviour is exactly as
   before this option.  Mount-time name resolution
   (file_name_lookup in open_dir_path, file_name_lookup_under in
   layer_ancestry) is not bracketed: those calls run before or
   outside the bracketed paths by construction.

   Slots are claimed once per thread (TLS) and never recycled: the
   table holds RPC_WATCHDOG_MAX threads, far above libnetfs's pool,
   and a thread that somehow cannot claim one runs unbounded rather
   than blocking.  Threads are long-lived in the pool, so the claim
   count tracks pool size, not operations. */

#define RPC_WATCHDOG_MAX 1024

/* Bracket nesting actually occurring today is at most 1 (every
   nested-looking sequence in layer_hurd.c closes its bracket before
   the next opens), but depth is tracked correctly regardless: each
   level keeps its own port and deadline, and the slot holds a send
   right on every port in flight so a recycled port name can never
   be interrupted by mistake after the layer object is dropped.
   Brackets past RPC_MAX_DEPTH are counted (overflow) so ends stay
   paired, but are not watchdog-tracked: their calls run unbounded
   and report layer_err only.  That is safe today (depth never
   exceeds 1) and keeps a future nesting bug from corrupting the
   tracked levels. */
#define RPC_MAX_DEPTH 8

struct rpc_slot
{
  mach_port_t ports[RPC_MAX_DEPTH];   /* target of each call in flight */
  uint64_t deadlines[RPC_MAX_DEPTH];  /* CLOCK_MONOTONIC ms; 0 = idle */
  bool signalled[RPC_MAX_DEPTH];      /* watchdog already interrupted it */
  uint64_t seq[RPC_MAX_DEPTH];        /* per-bracket generation (ABA guard) */
  unsigned depth;
  unsigned overflow;        /* begins past RPC_MAX_DEPTH (unreachable
			       in practice; counted so ends stay paired) */
};

/* Largest usable timeout: seconds*1000 must leave now_ms() headroom
   in a uint64 (a wrapped deadline reads as instantly overdue and
   every RPC would fail ETIMEDOUT).  2^62 ms is ~146M years; any
   value above needs no finer bound. */
#define RPC_TIMEOUT_MAX_MS ((UINT64_C (1) << 62))

static struct rpc_slot rpc_slots[RPC_WATCHDOG_MAX];
static pthread_mutex_t rpc_slots_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local struct rpc_slot *rpc_my_slot;
static atomic_ulong rpc_next_slot;
static atomic_ullong rpc_next_seq;
static atomic_bool rpc_watchdog_failed;
static atomic_bool rpc_watchdog_started;

/* Configured timeout in milliseconds (0 = disabled).  Written once
   by layer_set_timeout from main.c before layer_open_* run.  The
   long type asserts the millisecond clamp in layer_set_timeout
   fits: RPC_TIMEOUT_MAX_MS needs 64 bits on a 32-bit port. */
static atomic_ulong rpc_timeout_ms;
_Static_assert (RPC_TIMEOUT_MAX_MS <= (uint64_t) ULONG_MAX,
		"rpc_timeout_ms cannot hold the clamped timeout");

static uint64_t
now_ms (void)
{
  struct timespec ts;
  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (uint64_t) ts.tv_sec * 1000 + (uint64_t) ts.tv_nsec / 1000000;
}

static void
rpc_begin (mach_port_t port)
{
  unsigned long t = atomic_load (&rpc_timeout_ms);
  struct rpc_slot *s;
  if (!t)
    return;
  s = rpc_my_slot;
  if (!s)
    {
      unsigned idx = atomic_fetch_add (&rpc_next_slot, 1);
      if (idx >= RPC_WATCHDOG_MAX)
	return;
      s = &rpc_slots[idx];
      rpc_my_slot = s;
    }
  pthread_mutex_lock (&rpc_slots_lock);
  if (s->depth < RPC_MAX_DEPTH)
    {
      s->ports[s->depth] = port;
      s->deadlines[s->depth] = now_ms () + t;
      s->signalled[s->depth] = false;
      /* Fresh generation per bracket: distinguishes a reused
	 level (same slot, same depth, same port) from the bracket
	 a watchdog job was collected for, so a stale job cannot
	 interrupt, or un-mark, a younger bracket. */
      s->seq[s->depth] = atomic_fetch_add (&rpc_next_seq, 1) + 1;
      s->depth++;
      /* Hold a send right on PORT for the bracket's lifetime: the
	 watchdog interrupts s->ports[depth] by name, and a name
	 whose object was dropped mid-call could already name a
	 different port.  The caller holds its own right across the
	 call, so taking ours here cannot race a recycle. */
      port_retain (port);
    }
  else
    s->overflow++;
  pthread_mutex_unlock (&rpc_slots_lock);
}

/* Close one bracket on the RAW stub return ERR: drop one nesting
   level, report ETIMEDOUT when the watchdog interrupted this
   bracket (signalled, and the layer cancelled server-side so our
   stub returned EINTR), and map everything else through layer_err.
   Two raw codes keep their identity through the mapping because a
   caller keys on them: plain EINTR (above) and MIG_BAD_ID, which
   layer_utimens' pre-file_utimens fallback depends on.  Callers
   must not apply layer_err to the result again (it would fold
   ETIMEDOUT and MIG_BAD_ID back to EIO). */
static error_t
rpc_end (error_t err)
{
  struct rpc_slot *s = rpc_my_slot;
  bool timed_out = false;
  mach_port_t done_port = MACH_PORT_NULL;
  /* Unwind whenever a bracket was opened, even if the timeout has
     since been disarmed (watchdog-start failure stores 0 after
     arming): skipping the pop here would leak the send right taken
     in rpc_begin and strand the level open for this thread. */
  if (s)
    {
      pthread_mutex_lock (&rpc_slots_lock);
      if (s->overflow > 0)
	s->overflow--;
      else if (s->depth > 0)
	{
	  unsigned lvl = s->depth - 1;
	  /* Attribution reads the signalled flag, not the clock: an
	     EINTR arriving after the deadline but not caused by our
	     interrupt is the client's, not a timeout. */
	  timed_out = err == EINTR && s->signalled[lvl];
	  done_port = s->ports[lvl];
	  s->ports[lvl] = MACH_PORT_NULL;
	  s->deadlines[lvl] = 0;
	  s->signalled[lvl] = false;
	  s->depth--;
	}
      pthread_mutex_unlock (&rpc_slots_lock);
      port_drop (done_port);
    }
  /* MIG_BAD_ID must pass through unmapped: layer_utimens'
     fallback for pre-file_utimens filesystems keys on it, and
     layer_err would fold it to EIO, silently killing the fallback
     (a regression from making rpc_end the mapping point). */
  if (err == MIG_BAD_ID)
    return err;
  return timed_out ? ETIMEDOUT : layer_err (err);
}

/* One detached thread per overdue deadline: sends a single
   interrupt_operation and exits.  The RPC to a wedged server may
   itself block (a libports server queues the cancels before
   replying, and its cancel batch can wait on its own threads), so
   it must not run on the watchdog thread: one unresponsive server
   would otherwise stop every other slot from being signalled.
   The thread arrives holding its own send right on the target
   (taken under rpc_slots_lock at spawn, dropped at exit), so the
   name stays valid however the caller's layer object fares.
   The spawn path in rpc_watchdog rechecks under rpc_slots_lock
   that the collected bracket is still open (same slot and level,
   same port, same generation, still signalled) before creating
   the thread, and drops the job instead when it has closed: a
   call that returned between collection and spawn must not take
   an interrupt meant for its finished bracket, and the same port
   may meanwhile carry a fresh call whose own deadline has not
   passed.  The thread itself does no lock of its own. */
struct rpc_signal_arg { mach_port_t port; unsigned slot; unsigned lvl; uint64_t seq; };

static void *
rpc_signaller (void *arg)
{
  struct rpc_signal_arg *a = arg;
  mach_port_t port = a->port;
  free (a);
  /* The timeout arg is unused by libports servers (all current
     RPCs on the object are cancelled); pass 0.  The return is
     ignored.  Known limit (measured): a server whose demuxer
     thread is itself blocked in the wedged handler may not
     process the interrupt either (libnetfs dispatch); the bound
     is best-effort against servers that dispatch interrupt on a
     free thread, which is the common libdiskfs/ext2fs shape. */
  interrupt_operation (port, 0);
  port_drop (port);
  return NULL;
}

static void *
rpc_watchdog (void *arg)
{
  (void) arg;
  /* Jobs are watchdog-thread scratch only; keep the 1024-entry
     array off the (small, default-stack) thread stack. */
  static struct rpc_signal_arg jobs[RPC_WATCHDOG_MAX];
  for (;;)
    {
      struct timespec pause = { 0, 50 * 1000 * 1000 }; /* 50 ms */
      unsigned njobs = 0;
      uint64_t now;
      nanosleep (&pause, NULL);
      now = now_ms ();
      /* Collect under the lock (no allocation, no thread creation);
	 spawn outside it below. */
      pthread_mutex_lock (&rpc_slots_lock);
      for (unsigned i = 0; i < RPC_WATCHDOG_MAX; i++)
	{
	  struct rpc_slot *s = &rpc_slots[i];
	  if (s->depth > 0)
	    {
	      unsigned lvl = s->depth - 1;
	      if (s->deadlines[lvl] && !s->signalled[lvl]
		  && now >= s->deadlines[lvl]
		  && MACH_PORT_VALID (s->ports[lvl]))
		{
		  /* Mark before spawning: exactly one interrupt per
		     bracket, however long the call then takes to
		     return to rpc_end.  A wedged layer therefore
		     sees one interrupt per timed-out call, not one
		     every 50 ms. */
		  s->signalled[lvl] = true;
		  jobs[njobs].port = s->ports[lvl];
		  jobs[njobs].slot = i;
		  jobs[njobs].lvl = lvl;
		  jobs[njobs].seq = s->seq[lvl];
		  njobs++;
		  /* Hold a send right for the signaller thread. */
		  port_retain (jobs[njobs - 1].port);
		}
	    }
	}
      pthread_mutex_unlock (&rpc_slots_lock);
      for (unsigned i = 0; i < njobs; i++)
	{
	  struct rpc_signal_arg *a = malloc (sizeof *a);
	  pthread_t th;
	  bool spawned = false, live;
	  /* The bracket may have closed while the previous jobs
	     were spawned (its call returned just past the
	     deadline).  Recheck under the lock: only interrupt
	     the exact bracket collected (slot, level, port and
	     generation all match, still marked signalled).  The
	     generation check matters: a level closed and reused
	     by a fresh bracket at the same depth with the same
	     port, which has itself since been marked signalled,
	     would otherwise pass a port+flag recheck and take
	     the stale job's interrupt (or lose its own to the
	     stale job's spawn-failure un-mark). */
	  pthread_mutex_lock (&rpc_slots_lock);
	  {
	    struct rpc_slot *s = &rpc_slots[jobs[i].slot];
	    live = atomic_load (&rpc_timeout_ms) != 0
	      && s->depth > jobs[i].lvl
	      && s->ports[jobs[i].lvl] == jobs[i].port
	      && s->seq[jobs[i].lvl] == jobs[i].seq
	      && s->signalled[jobs[i].lvl];
	  }
	  pthread_mutex_unlock (&rpc_slots_lock);
	  if (!live)
	    {
	      free (a);
	      port_drop (jobs[i].port);
	      continue;
	    }
	  if (a)
	    {
	      *a = jobs[i];
	      spawned = pthread_create (&th, NULL, rpc_signaller, a) == 0;
	    }
	  if (spawned)
	    pthread_detach (th);
	  else
	    {
	      /* Spawn failed: un-mark so the next tick retries
		 instead of losing this bracket's one interrupt.
		 Only un-mark the exact bracket collected (same
		 generation); the level may have closed and been
		 reused meanwhile. */
	      free (a);
	      port_drop (jobs[i].port);
	      pthread_mutex_lock (&rpc_slots_lock);
	      struct rpc_slot *s = &rpc_slots[jobs[i].slot];
	      if (s->depth > jobs[i].lvl
		  && s->ports[jobs[i].lvl] == jobs[i].port
		  && s->seq[jobs[i].lvl] == jobs[i].seq)
		s->signalled[jobs[i].lvl] = false;
	      pthread_mutex_unlock (&rpc_slots_lock);
	    }
	}
    }
  return NULL;
}

void
layer_set_timeout (unsigned long long seconds)
{
  if (!seconds)
    return;
  if (atomic_exchange (&rpc_watchdog_started, true))
    return;                 /* already armed; ignore later calls */
  {
    uint64_t ms = seconds > RPC_TIMEOUT_MAX_MS / 1000ULL
      ? RPC_TIMEOUT_MAX_MS : (uint64_t) seconds * 1000;
    atomic_store (&rpc_timeout_ms, (unsigned long) ms);
  }
  pthread_t th;
  if (pthread_create (&th, NULL, rpc_watchdog, NULL) == 0)
    pthread_detach (th);
  else
    {
      /* No enforcer: disarm rather than leave deadlines that are
	 recorded but never enforced. */
      atomic_store (&rpc_timeout_ms, 0);
      atomic_store (&rpc_watchdog_failed, true);
    }
}

bool
layer_timeout_failed (void)
{
  return atomic_load (&rpc_watchdog_failed);
}

/* st_fsid of each layer root.  Written by layer_open_root before the
   server loop starts.  */
static dev_t layer_fsid[OVL_MAX_LOWER + 1];

#define OBJ_FLAGS (O_NOTRANS | O_NOLINK)
#define READDIR_CHUNK (128u << 10)
#define TRANSLATOR_MAX (64u << 10)
#define WITHIN_MAX_STEPS 4096

/* A layer is another server and may be dead or lying.  Only a Hurd
   errno passes; a Mach or MIG code means the conversation failed.  */
static error_t
layer_err (kern_return_t err)
{
  if (err == 0 || ((unsigned int) err >> 26) == 0x10)
    return err;
  return EIO;
}

static void
port_drop (mach_port_t port)
{
  if (MACH_PORT_VALID (port))
    mach_port_deallocate (mach_task_self (), port);
}

/* Take one more send right on PORT (no-op for NULL).  The watchdog
   code retains ports it names across threads and brackets; pair
   with port_drop. */
static void
port_retain (mach_port_t port)
{
  if (MACH_PORT_VALID (port))
    mach_port_mod_refs (mach_task_self (), port,
			MACH_PORT_RIGHT_SEND, 1);
}

static error_t
reauthenticate (mach_port_t *obj)
{
  mach_port_t ref = mach_reply_port ();
  mach_port_t fresh = MACH_PORT_NULL;
  error_t err;

  OVL_COUNT (rpc_reauth);
  rpc_begin (*obj);
  err = io_reauthenticate (*obj, ref, MACH_MSG_TYPE_MAKE_SEND);
  err = rpc_end (err);
  if (!err)
    {
      rpc_begin (getauth ());
      err = rpc_end (__USEPORT (AUTH, auth_user_authenticate (port, ref,
						   MACH_MSG_TYPE_MAKE_SEND,
						   &fresh)));
    }
  mach_port_destroy (mach_task_self (), ref);
  port_drop (*obj);
  *obj = fresh;
  if (!err && !MACH_PORT_VALID (fresh))
    err = EIO;
  return err;
}

/* One dir_lookup of at most one component.  A reply that would send us
   anywhere else is refused.  */
static error_t
lookup_one (mach_port_t dir, const char *name, int flags, mach_port_t *out)
{
  retry_type do_retry = FS_RETRY_NORMAL;
  string_t retry_name = "";
  mach_port_t port = MACH_PORT_NULL;
  error_t err;

  OVL_COUNT (rpc_dir_lookup);
  rpc_begin (dir);
  err = dir_lookup (dir, (char *) name, flags, 0, &do_retry, retry_name,
		    &port);
  err = rpc_end (err);
  if (err)
    return err;
  if (retry_name[0] != '\0' || !MACH_PORT_VALID (port)
      || (do_retry != FS_RETRY_NORMAL && do_retry != FS_RETRY_REAUTH))
    {
      port_drop (port);
      return EIO;
    }
  if (do_retry == FS_RETRY_REAUTH)
    {
      err = reauthenticate (&port);
      if (err)
	return err;
    }
  *out = port;
  return 0;
}

static error_t
component (const char *name)
{
  return wire_component_ok (name) ? 0 : EINVAL;
}

static error_t
convert_stat (const io_statbuf_t *st, struct ovl_stat *out)
{
  switch (st->st_mode & S_IFMT)
    {
    case S_IFREG: case S_IFDIR: case S_IFCHR: case S_IFBLK:
    case S_IFIFO: case S_IFSOCK:
      break;
    case S_IFLNK:
      if (st->st_size < 0 || st->st_size > OVL_SYMLINK_MAX)
	return EIO;
      break;
    default:
      return EIO;
    }
  if (st->st_ino == 0 || st->st_size < 0)
    return EIO;

  out->real_ino = st->st_ino;
  out->gen = st->st_gen;
  out->mode = st->st_mode & (S_IFMT | S_ISUID | S_ISGID | S_ISVTX
			     | S_IRWXU | S_IRWXG | S_IRWXO
			     | S_IUSEUNK | S_IUNKNOWN);
  out->passive_trans = (st->st_mode & S_IPTRANS) != 0;
  out->nlink = st->st_nlink;
  out->uid = st->st_uid;
  out->gid = st->st_gid;
  out->author = st->st_author;
  out->size = st->st_size;
  out->rdev = st->st_rdev;
  out->atime_s = st->st_atim.tv_sec;
  out->atime_ns = st->st_atim.tv_nsec;
  out->mtime_s = st->st_mtim.tv_sec;
  out->mtime_ns = st->st_mtim.tv_nsec;
  out->ctime_s = st->st_ctim.tv_sec;
  out->ctime_ns = st->st_ctim.tv_nsec;
  out->blocks = st->st_blocks;
  out->blksize = st->st_blksize;
  out->flags = st->st_flags & 0xffff;
  return 0;
}

static error_t
stat_port (mach_port_t port, io_statbuf_t *st)
{
  OVL_COUNT (rpc_io_stat);
  rpc_begin (port);
  return rpc_end (io_stat (port, st));
}

/* Stat an object of LAYER.  An object on another filesystem than its
   layer root got there through a translator or a lying layer.  */
static error_t
stat_in_layer (mach_port_t port, uint8_t layer, struct ovl_stat *out)
{
  io_statbuf_t st;
  error_t err = stat_port (port, &st);
  if (!err && st.st_fsid != layer_fsid[layer])
    err = EIO;
  if (!err)
    err = convert_stat (&st, out);
  return err;
}

static error_t
open_dir_path (const char *path, mach_port_t *port, io_statbuf_t *st)
{
  file_t f = file_name_lookup (path, 0, 0);
  if (!MACH_PORT_VALID (f))
    return errno;
  error_t err = stat_port (f, st);
  if (!err && !S_ISDIR (st->st_mode))
    err = ENOTDIR;
  if (err)
    port_drop (f);
  else
    *port = f;
  return err;
}

error_t
layer_open_root (const char *path, uint8_t layer, struct layer_obj *root,
		 struct ovl_stat *out)
{
  io_statbuf_t st;
  mach_port_t port;
  error_t err = open_dir_path (path, &port, &st);
  if (!err)
    err = convert_stat (&st, out);
  if (err)
    return err;
  layer_fsid[layer] = st.st_fsid;
  root->handle = port;
  root->layer = layer;
  return 0;
}

error_t
layer_open_work (const char *path, const struct layer_obj *upper_root,
		 struct layer_obj *work)
{
  io_statbuf_t st;
  mach_port_t port;
  error_t err = open_dir_path (path, &port, &st);
  if (err)
    return err;
  if (st.st_fsid != layer_fsid[upper_root->layer])
    {
      port_drop (port);
      return EXDEV;
    }
  work->handle = port;
  work->layer = upper_root->layer;
  return 0;
}

/* Take ownership of PORT (one send right), stat it, and require a
   directory.  On error the right is dropped.  */
static error_t
adopt_dir_port (mach_port_t port, io_statbuf_t *st)
{
  error_t err = stat_port (port, st);
  if (!err && !S_ISDIR (st->st_mode))
    err = ENOTDIR;
  if (err)
    port_drop (port);
  return err;
}

error_t
layer_open_root_port (uintptr_t port, uint8_t layer,
		      struct layer_obj *root, struct ovl_stat *out)
{
  io_statbuf_t st;
  error_t err = adopt_dir_port (port, &st);
  if (!err)
    err = convert_stat (&st, out);
  if (err)
    return err;
  layer_fsid[layer] = st.st_fsid;
  root->handle = port;
  root->layer = layer;
  return 0;
}

error_t
layer_open_work_port (uintptr_t port, const struct layer_obj *upper_root,
		      struct layer_obj *work)
{
  io_statbuf_t st;
  error_t err = adopt_dir_port (port, &st);
  if (err)
    return err;
  if (st.st_fsid != layer_fsid[upper_root->layer])
    {
      port_drop (port);
      return EXDEV;
    }
  work->handle = port;
  work->layer = upper_root->layer;
  return 0;
}

/* NAME may be "upper/<NAME>" (two components) when opening under a
   store root: walk component by component, each checked, never a
   multi-component lookup (layer boundary rule, layer.h). */
error_t
layer_open_under (uintptr_t dirport, const char *name, uintptr_t *out)
{
  mach_port_t dir = (mach_port_t) dirport;
  mach_port_t port = MACH_PORT_NULL;
  const char *p = name;
  error_t err = 0;

  for (;;)
    {
      const char *slash = strchr (p, '/');
      size_t len = slash ? (size_t) (slash - p) : strlen (p);
      char comp[256];
      if (len == 0 || len >= sizeof comp)
	return EINVAL;
      memcpy (comp, p, len);
      comp[len] = '\0';
      err = component (comp);
      if (err)
	return err;
      err = lookup_one (dir, comp, OBJ_FLAGS, &port);
      if (err)
	{
	  if (dir != (mach_port_t) dirport)
	    port_drop (dir);
	  return err;
	}
      if (!slash)
	break;
      dir = port;
      p = slash + 1;
    }
  io_statbuf_t st;
  err = adopt_dir_port (port, &st);
  if (err)
    {
      if (dir != (mach_port_t) dirport)
	port_drop (dir);
      return err;
    }
  if (dir != (mach_port_t) dirport)
    port_drop (dir);
  *out = port;
  return 0;
}

void
layer_from_port (uintptr_t port, struct layer_obj *obj)
{
  obj->handle = port;
  obj->layer = OVL_UPPER;
}

error_t
layer_ancestry (const struct layer_obj *obj, struct layer_id **out, size_t *n)
{
  struct layer_id *ids = NULL;
  size_t count = 0, cap = 0;
  mach_port_t cur = obj->handle;
  io_statbuf_t st;
  error_t err;

  port_retain (cur);
  for (;;)
    {
      err = stat_port (cur, &st);
      if (err)
	break;
      /* The root is its own parent.  */
      if (count > 0 && ids[count - 1].fs == (uint64_t) st.st_fsid
	  && ids[count - 1].ino == st.st_ino)
	break;
      if (count == WITHIN_MAX_STEPS)
	{
	  err = ELOOP;
	  break;
	}
      if (count == cap)
	{
	  cap = cap ? cap * 2 : 16;
	  struct layer_id *grown = realloc (ids, cap * sizeof *ids);
	  if (!grown)
	    {
	      err = ENOMEM;
	      break;
	    }
	  ids = grown;
	}
      ids[count++] = (struct layer_id) { st.st_fsid, st.st_ino };

      mach_port_t parent = file_name_lookup_under (cur, "..", 0, 0);
      if (!MACH_PORT_VALID (parent))
	{
	  err = errno;
	  break;
	}
      port_drop (cur);
      cur = parent;
    }
  port_drop (cur);

  if (err)
    free (ids);
  else
    {
      *out = ids;
      *n = count;
    }
  return err;
}

void
layer_ref (struct layer_obj *obj)
{
  port_retain (obj->handle);
}

void
layer_put (struct layer_obj *obj)
{
  port_drop (obj->handle);
  obj->handle = MACH_PORT_NULL;
}

static void
layer_probe_impl (const struct layer_obj *dir, const char *name,
		  bool want_opaque, bool raw, struct probe *out)
{
  mach_port_t port, marker;
  error_t err;

  memset (out, 0, sizeof *out);
  err = component (name);
  if (!err)
    err = lookup_one (dir->handle, name, OBJ_FLAGS, &port);
  if (err == ENOENT || err == ENAMETOOLONG)
    {
      out->kind = PR_ABSENT;
      return;
    }
  if (!err)
    {
      err = stat_in_layer (port, dir->layer, &out->st);
      if (err)
	port_drop (port);
    }
  if (err)
    {
      out->kind = PR_ERROR;
      out->err = err;
      return;
    }

  /* A whiteout stats as chrdev 0:0, but so does every translated
     device node (MAKEDEV installs /hurd/devnode records on chrdev
     inodes, which also stat as chrdev 0:0).  Distinguish by the
     record itself: a whiteout is exactly "/hurd/chrdev 0 0"
     (txn_exec.c's whiteout_record, the same inode shared by every
     whiteout), while a devnode carries /hurd/devnode.  Note the
     whiteout inode does NOT carry S_IPTRANS: ext2fs encodes the
     chrdev shortcut in the mode alone (passive=0 in the probe),
     and file_get_translator synthesizes the record from
     major/minor.  A devnode inode carries both S_IFCHR and a real
     passive record, so passive_trans alone cannot separate them;
     the exact record can.  The exact record classifies in ANY
     layer, not just the upper: a nested overlay's lower is its parent overlay,
     whose upper whiteouts surface through that lower (the raw
     probe path hands them up classified, but the parent answers
     merged lookups ENOENT for them, and a lower-layer probe that
     only checks the upper would then miss the entry entirely or,
     worse, synthesize the whiteout inode as a regular chrdev
     file in the child's merged view -- observed live: a depth-1
     child's /var/lib/subhurds/mnt resolved to a chrdev file
     instead of ENOENT, severing sibling-mount traversal for
     depth-2 boots).  A real chrdev 0:0 device in a lower carries
     a devnode (or no) record, never exactly this one, so the
     exact-record test stays safe there. */
  if (S_ISCHR (out->st.mode) && out->st.rdev == 0)
    {
      static const char whiteout_rec[] = OVL_REC_CHRDEV "\0" "0\0" "0";
      char *argz = NULL;
      size_t len = 0;
      struct layer_obj probe_obj = { .handle = port, .layer = dir->layer };
      bool is_whiteout = layer_get_translator (&probe_obj, &argz, &len) == 0
        && len == sizeof whiteout_rec
        && memcmp (argz, whiteout_rec, len) == 0;
      free (argz);
      if (is_whiteout)
	{
	  /* Raw probes keep the object: a layer client nested under
	     this overlay (its upper/dir ports are ours) must be able
	     to hold and stat the whiteout inode itself.  Merged
	     probes drop it (the merge answers negative from the
	     kind alone).  Callers that probe raw must layer_put a
	     retained whiteout exactly like any other object. */
	  if (raw)
	    {
	      out->obj.handle = port;
	      out->obj.layer = dir->layer;
	    }
	  else
	    port_drop (port);
	  out->kind = PR_WHITEOUT;
	  return;
	}
    }

  /* An OCI ".wh.<target>" entry is a whiteout of <target> in any
     layer (see merge_wh_target).  Only the name matters and only a
     non-directory marker counts: a directory named ".wh.<target>"
     is an ordinary directory (it hides nothing, and stays
     listable).  Consume a non-directory marker as the whiteout:
     drop the port without classifying or keeping it.  */
  {
    size_t tlen;
    if (!raw && merge_wh_target (name, strlen (name), &tlen)
	&& !S_ISDIR (out->st.mode))
      {
        port_drop (port);
        out->kind = PR_WHITEOUT;
        out->st = (struct ovl_stat) { 0 };
        out->obj = (struct layer_obj) { 0 };
        return;
      }
  }

  out->kind = S_ISDIR (out->st.mode) ? PR_DIR : PR_NONDIR;
  if (out->kind == PR_DIR && want_opaque)
    {
      err = lookup_one (port, OVL_OPAQUE_NAME, OBJ_FLAGS, &marker);
      if (!err)
	{
	  port_drop (marker);
	  out->kind = PR_DIR_OPAQUE;
	}
      else if (err != ENOENT)
	{
	  /* Unknown opacity must not be read as "merge with what is
	     below".  */
	  port_drop (port);
	  out->kind = PR_ERROR;
	  out->err = err;
	  return;
	}
    }
  out->obj.handle = port;
  out->obj.layer = dir->layer;
}

void
layer_probe (const struct layer_obj *dir, const char *name,
	     bool want_opaque, struct probe *out)
{
  layer_probe_impl (dir, name, want_opaque, false, out);
}

void
layer_probe_raw (const struct layer_obj *dir, const char *name,
		 bool want_opaque, struct probe *out)
{
  layer_probe_impl (dir, name, want_opaque, true, out);
}

error_t
layer_parent_stat (const struct layer_obj *dir, struct ovl_stat *st)
{
  mach_port_t port;
  error_t err = lookup_one (dir->handle, "..", OBJ_FLAGS, &port);

  if (err)
    return err;
  err = stat_in_layer (port, dir->layer, st);
  port_drop (port);
  return err;
}

error_t
layer_stat (const struct layer_obj *obj, struct ovl_stat *st)
{
  return stat_in_layer (obj->handle, obj->layer, st);
}

error_t
layer_io_open (const struct layer_obj *obj, int modes, struct layer_io *io)
{
  mach_port_t port;
  error_t err = lookup_one (obj->handle, "", modes | OBJ_FLAGS | O_NOATIME,
			    &port);
  if (err)
    return err;
  io->handle = port;
  io->modes = modes;
  return 0;
}

void
layer_io_close (struct layer_io *io)
{
  port_drop (io->handle);
  io->handle = MACH_PORT_NULL;
  io->modes = 0;
}

error_t
layer_read (const struct layer_io *io, off_t off, size_t *len, void *buf)
{
  mach_msg_type_number_t want = *len > INT_MAX ? INT_MAX : *len;
  mach_msg_type_number_t got = want;
  data_t data = buf;
  error_t err;

  OVL_COUNT (rpc_io_read);
  rpc_begin (io->handle);
  err = io_read (io->handle, &data, &got, off, want);
  err = rpc_end (err);
  if (err)
    return err;
  if (got > want)
    err = EIO;
  else if (data != buf)
    memcpy (buf, data, got);
  if (data != buf && got != 0)
    vm_deallocate (mach_task_self (), (vm_address_t) data, got);
  if (!err)
    *len = got;
  return err;
}

error_t
layer_get_translator (const struct layer_obj *obj, char **argz,
		      size_t *argz_len)
{
  data_t data = NULL;
  mach_msg_type_number_t len = 0;
  error_t err;

  OVL_COUNT (rpc_other);
  rpc_begin (obj->handle);
  err = rpc_end (file_get_translator (obj->handle, &data, &len));
  if (err)
    return err;
  if (len == 0 || len > TRANSLATOR_MAX || data[len - 1] != '\0')
    err = EIO;
  else if (!(*argz = malloc (len)))
    err = ENOMEM;
  else
    {
      memcpy (*argz, data, len);
      *argz_len = len;
    }
  if (len != 0)
    vm_deallocate (mach_task_self (), (vm_address_t) data, len);
  return err;
}

error_t
layer_readdir (const struct layer_io *dir,
	       error_t (*fn) (void *ctx, const struct layer_dirent *ent),
	       void *ctx)
{
  unsigned total = 0;

  for (;;)
    {
      data_t data = NULL;
      mach_msg_type_number_t len = 0;
      int amount = 0;
      struct layer_dirent ent;
      size_t pos = 0;
      unsigned parsed = 0;
      error_t err, end = 0;

      OVL_COUNT (rpc_dir_readdir);
      rpc_begin (dir->handle);
      err = rpc_end (dir_readdir (dir->handle, &data, &len, total, -1,
				    READDIR_CHUNK, &amount));
      if (err)
	return err;

      while (!err && !(end = wire_dirent_next (data, len, &pos, &ent)))
	{
	  parsed++;
	  if (++total > OVL_DIR_MAX_RECORDS)
	    err = EIO;
	  else if (ent.real_ino != 0
		   && !(ent.name[0] == '.'
			&& (ent.namlen == 1
			    || (ent.namlen == 2 && ent.name[1] == '.'))))
	    err = fn (ctx, &ent);
	}
      if (!err && end != ENOENT)
	err = end;
      if (len != 0)
	vm_deallocate (mach_task_self (), (vm_address_t) data, len);
      if (err || parsed == 0)
	return err;
    }
}

error_t
layer_map (const struct layer_io *io, uintptr_t *rdobj, uintptr_t *wrobj)
{
  mach_port_t rd = MACH_PORT_NULL, wr = MACH_PORT_NULL;
  error_t err;

  OVL_COUNT (rpc_other);
  rpc_begin (io->handle);
  err = rpc_end (io_map (io->handle, &rd, &wr));
  if (!err)
    {
      *rdobj = rd;
      *wrobj = wr;
    }
  return err;
}

/* The one place a layer lookup may cross a translator: a socket whose
   layer does not serve ifsock_getsockaddr itself keeps the address in
   the /hurd/ifsock translator on the layer's node, so the node is
   reopened without O_NOTRANS and that translator is asked.  */
error_t
layer_getsockaddr (const struct layer_obj *obj, uintptr_t *addr)
{
  mach_port_t port = MACH_PORT_NULL, sock;
  error_t err;

  err = lookup_one (obj->handle, "", 0, &sock);
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (sock);
  err = rpc_end (ifsock_getsockaddr (sock, &port));
  port_drop (sock);
  if (!err)
    *addr = port;
  return err;
}

error_t
layer_statfs (const struct layer_obj *obj, void *statfs_buf)
{
  OVL_COUNT (rpc_other);
  rpc_begin (obj->handle);
  return rpc_end (file_statfs (obj->handle, statfs_buf));
}

/* ---- changing the upper layer ---- */

_Static_assert (sizeof OVL_REC_SYMLINK == sizeof _HURD_SYMLINK
		&& sizeof OVL_REC_CHRDEV == sizeof _HURD_CHRDEV
		&& sizeof OVL_REC_BLKDEV == sizeof _HURD_BLKDEV
		&& sizeof OVL_REC_FIFO == sizeof _HURD_FIFO
		&& sizeof OVL_REC_IFSOCK == sizeof _HURD_IFSOCK,
		"layer.h names the translators of hurd/paths.h");

#ifdef OVL_FAULT
static atomic_bool fault_armed;

void
layer_fault_arm (void)
{
  atomic_store (&fault_armed, true);
}

error_t
layer_fault_gate (const char *step_name)
{
  static atomic_uint count;
  static atomic_int at = -1;
  static bool exits;

  if (!atomic_load (&fault_armed))
    return 0;
  if (atomic_load (&at) < 0)
    {
      const char *spec = getenv ("OVERLAYFS_FAULT");
      int n = 0;
      if (spec && strncmp (spec, "exit:", 5) == 0)
	exits = true;
      if (spec && (exits || strncmp (spec, "fail:", 5) == 0))
	n = atoi (spec + 5);
      atomic_store (&at, n > 0 ? n : 0);
    }
  if ((int) (atomic_fetch_add (&count, 1) + 1) != atomic_load (&at))
    return 0;
  fprintf (stderr, "overlayfs: OVERLAYFS_FAULT fired: %s at layer mutation "
	   "%d (%s)\n", exits ? "exit" : "fail", atomic_load (&at), step_name);
  fflush (stderr);
  if (exits)
    _exit (77);
  return EIO;
}
#endif

static error_t
write_all (mach_port_t port, off_t off, const char *buf, size_t len)
{
  while (len > 0)
    {
      vm_size_t done = 0;
      error_t err = layer_fault_gate ("io_write");
      if (!err)
	{
	  OVL_COUNT (rpc_other);
	  rpc_begin (port);
	  err = rpc_end (io_write (port, (char *) buf, len, off, &done));
	}
      if (err)
	return err;
      if (done == 0 || done > len)
	return EIO;
      buf += done;
      off += done;
      len -= done;
    }
  return 0;
}

error_t
layer_write (const struct layer_io *io, off_t off, size_t *len,
	     const void *buf)
{
  vm_size_t done = 0;
  error_t err = layer_fault_gate ("io_write");
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (io->handle);
  err = rpc_end (io_write (io->handle, (char *) buf, *len, off, &done));
  if (!err && done > *len)
    err = EIO;
  if (!err)
    *len = done;
  return err;
}

error_t
layer_set_size (const struct layer_io *io, off_t size)
{
  error_t err = layer_fault_gate ("file_set_size");
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (io->handle);
  return rpc_end (file_set_size (io->handle, size));
}

error_t
layer_chmod (struct upper_obj *obj, uint32_t mode)
{
  error_t err = layer_fault_gate ("file_chmod");
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (obj->o.handle);
  return rpc_end (file_chmod (obj->o.handle, mode & 07777));
}

error_t
layer_chown (struct upper_obj *obj, uint32_t uid, uint32_t gid)
{
  error_t err = layer_fault_gate ("file_chown");
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (obj->o.handle);
  return rpc_end (file_chown (obj->o.handle, uid, gid));
}

error_t
layer_chauthor (struct upper_obj *obj, uint32_t author)
{
  error_t err = layer_fault_gate ("file_chauthor");
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (obj->o.handle);
  return rpc_end (file_chauthor (obj->o.handle, author));
}

error_t
layer_utimens (struct upper_obj *obj, const struct timespec *atime,
	       const struct timespec *mtime)
{
  static const struct timespec omit = { 0, UTIME_OMIT };
  error_t err = layer_fault_gate ("file_utimens");
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (obj->o.handle);
  err = file_utimens (obj->o.handle, atime ? *atime : omit,
		      mtime ? *mtime : omit);
  err = rpc_end (err);
  if (err == MIG_BAD_ID || err == EOPNOTSUPP)
    {
      /* A filesystem from before file_utimens: microseconds, and -1
	 for a time to leave alone.  */
      time_value_t a = { 0, -1 }, m = { 0, -1 };
      if (atime)
	a = (time_value_t) { atime->tv_sec, atime->tv_nsec / 1000 };
      if (mtime)
	m = (time_value_t) { mtime->tv_sec, mtime->tv_nsec / 1000 };
      if (!atime || !mtime)
	{
	  /* -1 there means "now", so the other time is read back.  */
	  io_statbuf_t st;
	  err = stat_port (obj->o.handle, &st);
	  if (err)
	    return err;
	  if (!atime)
	    a = (time_value_t) { st.st_atim.tv_sec, st.st_atim.tv_nsec / 1000 };
	  if (!mtime)
	    m = (time_value_t) { st.st_mtim.tv_sec, st.st_mtim.tv_nsec / 1000 };
	}
      rpc_begin (obj->o.handle);
      err = rpc_end (file_utimes (obj->o.handle, a, m));
    }
  return err;
}

error_t
layer_chflags (struct upper_obj *obj, uint16_t flags)
{
  error_t err = layer_fault_gate ("file_chflags");
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (obj->o.handle);
  return rpc_end (file_chflags (obj->o.handle, flags));
}

error_t
layer_set_translator (struct upper_obj *obj, const char *argz,
		      size_t argz_len)
{
  error_t err = layer_fault_gate ("file_set_translator");
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (obj->o.handle);
  /* Plain FS_TRANS_SET first: on a libdiskfs layer the shortcut
     installs the record AND sets the chrdev mode, which is how a
     whiteout stats as chrdev 0:0 (measured: FORCE-only leaves the
     mode regular and the selftest's whiteout probe fails).
     Through an overlayfs parent the shortcut instead routes
     chrdev records to netfs_attempt_mkdev, which refuses 0:0
     with EPERM (the whiteout guard) and the mount dies in
     txn_mount -- retry with FS_TRANS_FORCE then, which skips the
     shortcut and lands on the passive-record path (the parent's
     own plain set_record then sets the mode on the real fs). */
  err = rpc_end (file_set_translator (obj->o.handle, FS_TRANS_SET, 0, 0,
				       (char *) argz, argz_len,
				       MACH_PORT_NULL,
				       MACH_MSG_TYPE_COPY_SEND));
  if (err == EPERM)
    {
      rpc_begin (obj->o.handle);
      err = rpc_end (file_set_translator (obj->o.handle,
					  FS_TRANS_SET | FS_TRANS_FORCE, 0, 0,
					  (char *) argz, argz_len,
					  MACH_PORT_NULL,
					  MACH_MSG_TYPE_COPY_SEND));
    }
  return err;
}

error_t
layer_sync (const struct layer_obj *obj, bool wait)
{
  OVL_COUNT (rpc_other);
  rpc_begin (obj->handle);
  return rpc_end (file_sync (obj->handle, wait, 0));
}

error_t
layer_syncfs (const struct layer_obj *root, bool wait)
{
  OVL_COUNT (rpc_other);
  /* Without the children: the overlay is itself a child translator of
     the filesystem that holds upper, and would be asked to sync while
     it waits here.  */
  rpc_begin (root->handle);
  return rpc_end (file_syncfs (root->handle, wait, 0));
}

error_t
layer_mkfile (struct upper_obj *dir, uint32_t mode, struct upper_obj *out)
{
  mach_port_t port = MACH_PORT_NULL;
  error_t err = layer_fault_gate ("dir_mkfile");
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  /* dir_mkfile stores the mode verbatim; callers here pass permission
     bits only, so supply S_IFREG (a missing type made every file the
     overlay created stat as chrdev 0:0). */
  rpc_begin (dir->o.handle);
  err = rpc_end (dir_mkfile (dir->o.handle, O_NOTRANS,
			       S_IFREG | (mode & 07777), &port));
  if (!err && !MACH_PORT_VALID (port))
    err = EIO;
  if (err)
    return err;
  out->o.handle = port;
  out->o.layer = OVL_UPPER;
  return 0;
}

#define COPY_CHUNK (1u << 20)
#define COPY_BLOCK 4096u

static bool
all_zero (const char *buf, size_t len)
{
  return len == 0 || (buf[0] == 0 && memcmp (buf, buf + 1, len - 1) == 0);
}

error_t
layer_copy_data (const struct layer_obj *src, struct upper_obj *dst,
		 uint64_t size)
{
  struct layer_io in = { 0, 0 }, out = { 0, 0 };
  char *buf = malloc (COPY_CHUNK);
  error_t err = buf ? 0 : ENOMEM;
  uint64_t off = 0;

  if (!err)
    err = layer_io_open (src, O_READ, &in);
  if (!err)
    err = layer_io_open (&dst->o, O_WRITE, &out);
  while (!err && off < size)
    {
      size_t got = size - off < COPY_CHUNK ? size - off : COPY_CHUNK;

      if (hurd_check_cancel ())
	{
	  err = EINTR;
	  break;
	}
      err = layer_read (&in, off, &got, buf);
      if (!err && got == 0)
	/* Shorter than its stat said: a lower changed underneath.  */
	err = EIO;
      /* Runs of blocks that hold data are written; a block of zeros is
	 left as a hole.  */
      for (size_t at = 0, run; !err && at < got; at += run)
	{
	  bool hole = true;
	  for (run = 0; at + run < got; run += COPY_BLOCK)
	    {
	      size_t n = got - at - run < COPY_BLOCK ? got - at - run
		: COPY_BLOCK;
	      bool zero = all_zero (buf + at + run, n);
	      if (run == 0)
		hole = zero;
	      else if (zero != hole)
		break;
	    }
	  if (run > got - at)
	    run = got - at;
	  if (!hole)
	    err = write_all (out.handle, off + at, buf + at, run);
	}
      off += got;
    }
  /* The size also covers a hole at the end.  */
  if (!err)
    err = layer_set_size (&out, size);
  layer_io_close (&in);
  layer_io_close (&out);
  free (buf);
  return err;
}

error_t
layer_lock_exclusive (const struct layer_obj *obj)
{
  mach_port_t port;
  /* The lock belongs to the open, and file_lock wants an open with an
     access mode.  The port is kept for the life of the translator.  */
  error_t err = lookup_one (obj->handle, "", O_READ | O_NOTRANS, &port);
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (port);
  err = rpc_end (file_lock (port, LOCK_EX | LOCK_NB));
  if (err)
    port_drop (port);
  return err;
}

error_t
layer_link (struct mut *m, struct upper_obj *dir, const char *name,
	    struct upper_obj *obj, enum link_mode mode)
{
  error_t err = layer_fault_gate ("dir_link");
  (void) m;
  if (!err)
    err = component (name);
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (dir->o.handle);
  return rpc_end (dir_link (dir->o.handle, obj->o.handle, (char *) name,
			      mode == LINK_EXCL));
}

error_t
layer_rename (struct mut *m, struct upper_obj *fromdir, const char *from,
	      struct upper_obj *todir, const char *to, bool excl)
{
  error_t err = layer_fault_gate ("dir_rename");
  (void) m;
  if (!err)
    err = component (from);
  if (!err)
    err = component (to);
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (fromdir->o.handle);
  return rpc_end (dir_rename (fromdir->o.handle, (char *) from,
				todir->o.handle, (char *) to, excl));
}

error_t
layer_unlink (struct mut *m, struct upper_obj *dir, const char *name)
{
  error_t err = layer_fault_gate ("dir_unlink");
  (void) m;
  if (!err)
    err = component (name);
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (dir->o.handle);
  return rpc_end (dir_unlink (dir->o.handle, (char *) name));
}

error_t
layer_rmdir (struct mut *m, struct upper_obj *dir, const char *name)
{
  error_t err = layer_fault_gate ("dir_rmdir");
  (void) m;
  if (!err)
    err = component (name);
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (dir->o.handle);
  return rpc_end (dir_rmdir (dir->o.handle, (char *) name));
}

error_t
layer_mkdir (struct mut *m, struct upper_obj *dir, const char *name,
	     uint32_t mode, struct upper_obj *out)
{
  mach_port_t port;
  struct ovl_stat st;
  error_t err = layer_fault_gate ("dir_mkdir");
  (void) m;
  if (!err)
    err = component (name);
  if (err)
    return err;
  OVL_COUNT (rpc_other);
  rpc_begin (dir->o.handle);
  err = rpc_end (dir_mkdir (dir->o.handle, (char *) name, mode & 07777));
  if (!err)
    err = lookup_one (dir->o.handle, name, OBJ_FLAGS, &port);
  if (err)
    return err;
  err = stat_in_layer (port, OVL_UPPER, &st);
  if (!err && !S_ISDIR (st.mode))
    err = EIO;
  if (err)
    {
      port_drop (port);
      return err;
    }
  out->o.handle = port;
  out->o.layer = OVL_UPPER;
  return 0;
}
