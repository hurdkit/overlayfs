/* main.c - Options, layer resolution, mount checks, startup.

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

#include "copyup.h"
#include "ino.h"
#include "node.h"
#include "open.h"
#include "stats.h"

#include <argp.h>
#include <argz.h>
#include <errno.h>
#include <error.h>
#include <fcntl.h>
#include <hurd.h>
#include <limits.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/statfs.h>
#include <time.h>
#include <unistd.h>

char *netfs_server_name = "overlayfs";
char *netfs_server_version = "0.1";
int netfs_maxsymlinks = 12;

const char *argp_program_version = "overlayfs 0.1";

static const char doc[] =
  "Show DIR over the directories below it as one tree, as Linux "
  "overlayfs does.  The leftmost --lowerdir is on top.  With --upperdir "
  "and --workdir the upper directory is on top of them all and takes every "
  "change; the lower directories are never written.  Without them the "
  "overlay is read-only.";

/* Keys for the by-port layer options (subhurd plan §6/§7).  Values
   above the argp user range ('u','w','l' are the paths) are unused. */
#define OPT_UPPERDIR_PORT   0x100
#define OPT_WORKDIR_PORT    0x101
#define OPT_UPPERDIR_UNDER  0x102
#define OPT_WORKDIR_UNDER   0x103
#define OPT_UPPER_QUOTA     0x104
#define OPT_WORK_QUOTA      0x105
#define OPT_LAYER_TIMEOUT   0x106

static const struct argp_option options[] =
{
  { "lowerdir", 'l', "DIR[:DIR...]", 0,
    "Lower directories, top first; a ':' in a name is written '\\:'", 0 },
  { "upperdir", 'u', "DIR", 0, "Upper directory (needs --workdir)", 0 },
  { "workdir", 'w', "DIR", 0,
    "Work directory on the filesystem of --upperdir", 0 },
  { "upperdir-port", OPT_UPPERDIR_PORT, "PORT", 0,
    "Upper directory addressed by port name in this task "
    "(needs --workdir or --workdir-port)", 0 },
  { "workdir-port", OPT_WORKDIR_PORT, "PORT", 0,
    "Work directory addressed by port name in this task", 0 },
  { "upperdir-under", OPT_UPPERDIR_UNDER, "NAME", 0,
    "Upper directory NAME under the CWDIR port (sealed store root)", 0 },
  { "workdir-under", OPT_WORKDIR_UNDER, "NAME", 0,
    "Work directory NAME under the CWDIR port", 0 },
  { "upperdir-quota", OPT_UPPER_QUOTA, "KIB", 0,
    "Upper tree byte quota in KiB (0 = unlimited; needs --upperdir)", 0 },
  { "workdir-quota", OPT_WORK_QUOTA, "KIB", 0,
    "Work tree byte quota in KiB (0 = unlimited; needs --workdir)", 0 },
  { "layer-timeout", OPT_LAYER_TIMEOUT, "SECONDS", 0,
    "Bound each RPC into a layer to SECONDS (0 = no bound)", 0 },
  { 0 }
};

/* Parse a non-negative decimal option value.  Rejects empty,
   signed, overflowing, and trailing-junk input; LIMIT is the
   inclusive maximum the caller needs to keep its later multiply
   exact.  FAILMSG is the full failure text. */
static uint64_t
parse_count (const char *arg, uint64_t limit, const char *failmsg,
	     struct argp_state *state)
{
  char *end;
  unsigned long long v;

  errno = 0;
  v = strtoull (arg, &end, 10);
  if (errno || *arg == '\0' || *arg == '-' || *arg == '+'
      || *end != '\0' || v > limit)
    argp_failure (state, 1, 0, "%s", failmsg);
  return v;
}

/* Parse a numeric option exactly once, storing into *VALUE.
   GIVEN is the already-given flag for the option; on entry it is
   false, and this sets it.  NAME is the bare option name for the
   given-twice diagnostic. */
static void
parse_numeric_option (const char *arg, uint64_t limit, const char *name,
		      const char *failmsg, bool *given,
		      uint64_t *value,
		      struct argp_state *state)
{
  uint64_t v = parse_count (arg, limit, failmsg, state);
  if (*given)
    argp_failure (state, 1, 0, "--%s given twice", name);
  *value = v;
  *given = true;
}

/* The options as given, for fsysopts.  */
static char *opt_lower, *opt_upper, *opt_work;
static int opt_upper_port = -1, opt_work_port = -1;
static char *opt_upper_under, *opt_work_under;
static uint64_t opt_upper_quota, opt_work_quota;
static bool opt_upper_quota_given, opt_work_quota_given;
static bool opt_layer_timeout_given;
static uint64_t opt_layer_timeout;

static char *lower_paths[OVL_MAX_LOWER];
static unsigned n_lower_paths;

/* One directory the mount uses, for the overlap checks.  */
struct mount_dir
{
  const char *what, *path;
  struct layer_obj obj;
  struct layer_id *ids;
  size_t nids;
};

/* Split "a:b\:c:d" into lower_paths.  */
static void
split_lowerdir (const char *arg, struct argp_state *state)
{
  char *copy = strdup (arg), *out = copy, *start = copy;
  if (!copy)
    argp_failure (state, 1, ENOMEM, "--lowerdir");

  for (const char *in = arg;; in++)
    {
      if (in[0] == '\\' && in[1] != '\0')
	*out++ = *++in;
      else if (*in == ':' || *in == '\0')
	{
	  *out++ = '\0';
	  if (*start == '\0')
	    argp_failure (state, 1, 0, "--lowerdir has an empty directory name");
	  if (n_lower_paths == OVL_MAX_LOWER)
	    argp_failure (state, 1, 0, "more than %d lower directories",
			  OVL_MAX_LOWER);
	  lower_paths[n_lower_paths++] = start;
	  start = out;
	  if (*in == '\0')
	    break;
	}
      else
	*out++ = *in;
    }
}

static error_t
parse_opt (int key, char *arg, struct argp_state *state)
{
  char **slot;

  switch (key)
    {
    case 'l': slot = &opt_lower; break;
    case 'u': slot = &opt_upper; break;
    case 'w': slot = &opt_work; break;
    case OPT_UPPERDIR_PORT:
      if (opt_upper || opt_upper_port >= 0 || opt_upper_under)
	argp_failure (state, 1, 0, "--upperdir-port conflicts with --upperdir/--upperdir-under");
      opt_upper_port = atoi (arg);
      return 0;
    case OPT_WORKDIR_PORT:
      if (opt_work || opt_work_port >= 0 || opt_work_under)
	argp_failure (state, 1, 0, "--workdir-port conflicts with --workdir/--workdir-under");
      opt_work_port = atoi (arg);
      return 0;
    case OPT_UPPERDIR_UNDER:
      /* NAME or KIND/NAME (e.g. upper/<NAME> under the sealed store
	 root): components are walked one by one in layer_open_under,
	 never resolved as one path. */
      if (*arg == '\0' || arg[0] == '/' || strstr (arg, "//")
	  || !strcmp (arg, ".") || !strcmp (arg, "..")
	  || (strchr (arg, '/') && (!strcmp (strchr (arg, '/') + 1, ".")
				    || !strcmp (strchr (arg, '/') + 1, ".."))))
	argp_failure (state, 1, 0, "--upperdir-under has an empty or dot component");
      if (opt_upper || opt_upper_port >= 0 || opt_upper_under)
	argp_failure (state, 1, 0, "--upperdir-under conflicts with --upperdir/--upperdir-port");
      opt_upper_under = arg;
      return 0;
    case OPT_WORKDIR_UNDER:
      if (*arg == '\0' || arg[0] == '/' || strstr (arg, "//")
	  || !strcmp (arg, ".") || !strcmp (arg, "..")
	  || (strchr (arg, '/') && (!strcmp (strchr (arg, '/') + 1, ".")
				    || !strcmp (strchr (arg, '/') + 1, ".."))))
	argp_failure (state, 1, 0, "--workdir-under has an empty or dot component");
      if (opt_work || opt_work_port >= 0 || opt_work_under)
	argp_failure (state, 1, 0, "--workdir-under conflicts with --workdir/--workdir-port");
      opt_work_under = arg;
      return 0;
    case OPT_UPPER_QUOTA:
      /* The limit keeps the KiB-to-bytes multiply exact. */
      parse_numeric_option (arg, UINT64_MAX / 1024, "upperdir-quota",
			    "--upperdir-quota must be a KiB count",
			    &opt_upper_quota_given, &opt_upper_quota, state);
      return 0;
    case OPT_WORK_QUOTA:
      parse_numeric_option (arg, UINT64_MAX / 1024, "workdir-quota",
			    "--workdir-quota must be a KiB count",
			    &opt_work_quota_given, &opt_work_quota, state);
      return 0;
    case OPT_LAYER_TIMEOUT:
      /* The limit keeps seconds*1000 in layer_hurd.c exact; the
	 value is also stored in ovl_config (uint64) and applied at
	 layer_set_timeout, which clamps to 2^62 ms for the deadline
	 arithmetic regardless. */
      parse_numeric_option (arg, ULONG_MAX / 1000ULL, "layer-timeout",
			    "--layer-timeout must be a seconds count",
			    &opt_layer_timeout_given, &opt_layer_timeout, state);
      ovl_config.layer_timeout_sec = opt_layer_timeout;
      return 0;
    case ARGP_KEY_ARG:
      argp_failure (state, 1, 0, "unexpected argument '%s'", arg);
      return EINVAL;
    case ARGP_KEY_END:
      if (!opt_lower)
	argp_failure (state, 1, 0, "no --lowerdir given");
      {
	bool have_upper = opt_upper || opt_upper_port >= 0 || opt_upper_under;
	bool have_work = opt_work || opt_work_port >= 0 || opt_work_under;
	if (have_upper && !have_work)
	  argp_failure (state, 1, 0, "an upper directory needs a work directory");
	if (have_work && !have_upper)
	  argp_failure (state, 1, 0, "a work directory needs an upper directory");
	if ((opt_upper_under && !opt_work_under && opt_work_port < 0 && !opt_work)
	    || (opt_work_under && !opt_upper_under && opt_upper_port < 0 && !opt_upper))
	  argp_failure (state, 1, 0, "--upperdir-under/--workdir-under must be given as a pair "
			"(or not at all)");
	if (opt_upper_quota_given && !have_upper)
	  argp_failure (state, 1, 0, "--upperdir-quota needs an upper directory");
	if (opt_work_quota_given && !have_work)
	  argp_failure (state, 1, 0, "--workdir-quota needs a work directory");
      }
      return 0;
    default:
      return ARGP_ERR_UNKNOWN;
    }

  if (*slot)
    argp_failure (state, 1, 0, "--%s given twice",
		  options[slot == &opt_lower ? 0
			  : slot == &opt_upper ? 1 : 2].name);
  *slot = arg;
  if (key == 'l')
    split_lowerdir (arg, state);
  return 0;
}

static const struct argp argp = { options, parse_opt, 0, doc, 0, 0, 0 };

/* Append "--NAME=VALUE" to ARGV.  */
static error_t
append_opt (char **argz, size_t *argz_len, const char *name, const char *value)
{
  char *opt;
  if (asprintf (&opt, "--%s=%s", name, value) < 0)
    return ENOMEM;
  error_t err = argz_add (argz, argz_len, opt);
  free (opt);
  return err;
}

/* Append "--NAME=VALUE" for a numeric option, when GIVEN. */
static error_t
append_numeric_opt (char **argz, size_t *argz_len, const char *name,
		    bool given, uint64_t value)
{
  if (!given)
    return 0;
  char buf[32];
  snprintf (buf, sizeof buf, "%llu", (unsigned long long) value);
  return append_opt (argz, argz_len, name, buf);
}

error_t
netfs_append_args (char **argz, size_t *argz_len)
{
  static const char *const names[] = { "lowerdir", "upperdir", "workdir" };
  char *const values[] = { opt_lower, opt_upper, opt_work };
  error_t err = 0;

  for (int i = 0; !err && i < 3; i++)
    if (values[i])
      err = append_opt (argz, argz_len, names[i], values[i]);

  /* The by-under spellings are reproducible: the caller also needs
     the sealed store root as this translator's CWDIR (see
     subhurd-overlay-mount), which fsysopts does not report.
     The by-port spellings are deliberately not echoed: port names
     are task-local, so printing them would invite a replay that
     silently mounts a different upper.  /proc/self/cmdline of the
     launcher carries the original values.  */
  if (!err && opt_upper_under)
    err = append_opt (argz, argz_len, "upperdir-under", opt_upper_under);
  if (!err && opt_work_under)
    err = append_opt (argz, argz_len, "workdir-under", opt_work_under);
  if (!err)
    err = append_numeric_opt (argz, argz_len, "upperdir-quota",
			      opt_upper_quota_given, opt_upper_quota);
  if (!err)
    err = append_numeric_opt (argz, argz_len, "workdir-quota",
			      opt_work_quota_given, opt_work_quota);
  if (!err)
    err = append_numeric_opt (argz, argz_len, "layer-timeout",
			      opt_layer_timeout_given, opt_layer_timeout);
  (void) opt_upper_port;
  (void) opt_work_port;
  return err;
}

/* Keys for the name hashes.  A layer must not be able to predict them;
   it need not be secret from anyone else.  */
static uint64_t
hash_seed (void)
{
  uint64_t seed = 0;
  struct timespec now;

  if (getrandom (&seed, sizeof seed, GRND_NONBLOCK) == (ssize_t) sizeof seed)
    return seed;
  clock_gettime (CLOCK_REALTIME, &now);
  seed = (uint64_t) now.tv_nsec << 32 ^ now.tv_sec ^ (uintptr_t) &seed;
  return (seed ^ getpid ()) * 0x9e3779b97f4a7c15ull;
}

static bool
is_within (const struct mount_dir *a, const struct mount_dir *b)
{
  for (size_t i = 0; i < a->nids; i++)
    if (a->ids[i].fs == b->ids[0].fs && a->ids[i].ino == b->ids[0].ino)
      return true;
  return false;
}

static void
walk_up (struct mount_dir *d)
{
  error_t err = layer_ancestry (&d->obj, &d->ids, &d->nids);
  if (err)
    error (1, err, "%s: cannot walk to the root", d->path ?: d->what);
}

static void
log_work (const char *msg, const char *name)
{
  fprintf (stderr, "overlayfs: %s/" OVL_STAGING_NAME "/%s: %s\n", opt_work,
	   name, msg);
}

/* Lock upper and work, finish what a crash interrupted, and try the
   upper filesystem's primitives.  A mount that cannot recover is
   refused: it would show names that were deleted.  An upper filesystem
   that fails the self-test is mounted read-only, at once and with the
   reason, not at the first rmdir.  */
static void
prepare_writes (const struct layer_obj *upper, const struct layer_obj *work)
{
  struct mut *m = mut_enter (NULL);
  const char *what = "";
  error_t err;

  err = txn_mount (m, &ovl_env, upper, work, hash_seed (), log_work);
  if (err == EWOULDBLOCK)
    error (1, 0, "--upperdir %s or --workdir %s is in use by another overlay",
	   opt_upper, opt_work);
  if (err)
    error (1, err, "cannot prepare --workdir %s", opt_work);

  /* Recovery found a state it must not touch and has said so.  */
  if (ovl_env.failed)
    {
      mut_exit (m, NULL);
      return;
    }

  err = txn_selftest (m, &ovl_env, &what);
  if (err)
    fprintf (stderr, "overlayfs: mounting read-only: the filesystem of "
	     "--upperdir %s cannot hold an overlay's changes: %s: %s\n",
	     opt_upper, what, strerror (err));
  ovl_config.writable = !err;
  mut_exit (m, NULL);
}

#ifdef OVL_STATS
atomic_ulong ovl_counters[OVL_C_MAX];

static void
print_counters (void)
{
#define X(name) \
  fprintf (stderr, "overlayfs.stats: " #name " %lu\n", \
	   atomic_load (&ovl_counters[OVL_C_##name]));
  OVL_COUNTERS (X)
#undef X
  /* Memory still allocated: equal after a short and a long run of the
     same work if nothing leaks.  */
  fprintf (stderr, "overlayfs.stats: malloc_in_use_bytes %zu\n",
	   mallinfo2 ().uordblks);
}
#endif

/* libnetfs's demuxer, with one line added.  A thread carries the
   truncate grant from netfs_check_open_permissions to the open libnetfs
   makes next (open.h).  If that open is never made, because libnetfs
   ran out of memory in between, the grant must not wait on the thread
   for the open of a later request: every request starts without one.  */
boolean_t netfs_io_server (mach_msg_header_t *, mach_msg_header_t *);
boolean_t netfs_fs_server (mach_msg_header_t *, mach_msg_header_t *);
boolean_t netfs_fsys_server (mach_msg_header_t *, mach_msg_header_t *);
boolean_t netfs_ifsock_server (mach_msg_header_t *, mach_msg_header_t *);

int
netfs_demuxer (mach_msg_header_t *inp, mach_msg_header_t *outp)
{
  int oldstate, handled;

  /* Cancellation must not kill a handler mid-RPC: libports cancels
     the serving thread when a client's interrupt_operation raises
     the port's cancel_threshold past this request's seqno (fresh
     clients start at seqno 0, so any earlier interrupt on a shared
     port -- the root protid every child process inherits -- cancels
     their first request), or on dead-name notification.  A thread
     cancelled inside a handler never sends its reply, and the
     client blocks in mach_msg forever while every server thread
     sits idle (observed: rc helpers wedging at their first overlay
     RPC, one per boot per helper).  Disabling cancellation for the
     dispatch defers delivery to the next cancellation point after
     the reply is queued, where dying is harmless.  This is the
     same protection fetch-root.c applies around translator
     autostart, generalized to every request. */
  pthread_setcancelstate (PTHREAD_CANCEL_DISABLE, &oldstate);
  open_grant_truncate (NULL);
  handled = netfs_io_server (inp, outp) || netfs_fs_server (inp, outp)
    || ports_notify_server (inp, outp) || netfs_fsys_server (inp, outp)
    || ports_interrupt_server (inp, outp) || netfs_ifsock_server (inp, outp);
  pthread_setcancelstate (oldstate, NULL);
  return handled;
}

int
main (int argc, char **argv)
{
  /* Upper, work, then the lowers.  */
  static struct mount_dir dirs[OVL_MAX_LOWER + 2];
  struct layer_obj layers[OVL_MAX_LOWER + 1];
  struct ovl_stat st, top_st;
  struct mount_dir under = { .what = "the mount point" };
  unsigned ndirs = 0, nlayers = 0;
  mach_port_t bootstrap, underlying;
  error_t err;

  argp_parse (&argp, argc, argv, 0, 0, 0);

  /* Bound layer RPCs before any layer is opened.  0/omitted
     leaves the watchdog off entirely.  Mount-time name
     resolution is not bracketed (see layer_hurd.c). */
  if (ovl_config.layer_timeout_sec)
    {
      layer_set_timeout (ovl_config.layer_timeout_sec);
      if (layer_timeout_failed ())
	fprintf (stderr, "overlayfs: warning: layer-RPC watchdog could "
		 "not start; layer RPCs unbounded\n");
    }

  task_get_bootstrap_port (mach_task_self (), &bootstrap);
  if (bootstrap == MACH_PORT_NULL)
    error (1, 0, "must be started as a translator");

  ovl_config.nlower = n_lower_paths;
  ovl_config.have_upper = opt_upper || opt_upper_port >= 0 || opt_upper_under;
  ovl_config.upper_quota_kib = opt_upper_quota;
  ovl_config.work_quota_kib = opt_work_quota;
  ovl_config.ino_shift = ino_shift_for (n_lower_paths);

  /* Every layer path is resolved before netfs_startup: a path through
     the mount point then reaches the directory under it, not us.  */
  if (ovl_config.have_upper)
    {
      dirs[ndirs] = (struct mount_dir) { .what = "--upperdir", .path = opt_upper };
      if (opt_upper)
	{
	  err = layer_open_root (opt_upper, OVL_UPPER, &dirs[ndirs].obj, &top_st);
	  if (err)
	    error (1, err, "--upperdir %s", opt_upper);
	}
      else if (opt_upper_port >= 0)
	{
	  /* The launcher inserted the right under this name (plan §6). */
	  err = layer_open_root_port ((mach_port_t) opt_upper_port, OVL_UPPER,
				      &dirs[ndirs].obj, &top_st);
	  if (err)
	    error (1, err, "--upperdir-port %d", opt_upper_port);
	}
      else
	{
	  /* NAME under the sealed store root in CWDIR (plan §6 shape 1):
	     no task-handle plumbing, the seal is the confinement. */
	  uintptr_t store = getcwdir ();
	  uintptr_t uport;
	  err = layer_open_under (store, opt_upper_under, &uport);
	  if (err)
	    error (1, err, "--upperdir-under %s", opt_upper_under);
	  err = layer_open_root_port (uport, OVL_UPPER, &dirs[ndirs].obj,
				      &top_st);
	  if (err)
	    error (1, err, "--upperdir-under %s", opt_upper_under);
	}
      layers[nlayers++] = dirs[ndirs++].obj;

      dirs[ndirs] = (struct mount_dir) { .what = "--workdir", .path = opt_work };
      if (opt_work)
	{
	  err = layer_open_work (opt_work, &layers[0], &dirs[ndirs].obj);
	  if (err == EXDEV)
	    error (1, 0, "--workdir %s is not on the filesystem of --upperdir %s",
		   opt_work, opt_upper);
	}
      else if (opt_work_port >= 0)
	{
	  err = layer_open_work_port ((mach_port_t) opt_work_port, &layers[0],
				      &dirs[ndirs].obj);
	  if (err == EXDEV)
	    error (1, 0, "--workdir-port %d is not on the filesystem of the upper",
		   opt_work_port);
	}
      else
	{
	  uintptr_t store = getcwdir ();
	  uintptr_t wport;
	  err = layer_open_under (store, opt_work_under, &wport);
	  if (!err)
	    err = layer_open_work_port (wport, &layers[0], &dirs[ndirs].obj);
	  if (err == EXDEV)
	    error (1, 0, "--workdir-under %s is not on the filesystem of the upper",
		   opt_work_under);
	}
      if (err)
	error (1, err, "--workdir %s", opt_work ? opt_work : "(by port/under)");
      ndirs++;
    }
  for (unsigned i = 0; i < n_lower_paths; i++)
    {
      dirs[ndirs] = (struct mount_dir) { .what = "--lowerdir", .path = lower_paths[i] };
      err = layer_open_root (lower_paths[i], i + 1, &dirs[ndirs].obj,
			     nlayers == 0 ? &top_st : &st);
      if (err)
	error (1, err, "--lowerdir %s", lower_paths[i]);
      layers[nlayers++] = dirs[ndirs++].obj;
    }

  ovl_config.namelen = OVL_NAME_MAX;
  for (unsigned i = 0; i < nlayers; i++)
    {
      struct statfs sfs;
      if (layer_statfs (&layers[i], &sfs) == 0
	  && sfs.f_namelen > ovl_config.namelen)
	ovl_config.namelen = sfs.f_namelen;
    }

  for (unsigned i = 0; i < ndirs; i++)
    walk_up (&dirs[i]);
  for (unsigned a = 0; a < ndirs; a++)
    for (unsigned b = 0; b < ndirs; b++)
      if (a != b && is_within (&dirs[a], &dirs[b]))
	error (1, 0, "%s %s is the same as or inside %s %s; "
	       "the directories of an overlay must not overlap",
	       dirs[a].what, dirs[a].path, dirs[b].what, dirs[b].path);

  dirsnap_hash_seed = hash_seed ();
  node_hash_seed = hash_seed ();

  netfs_init ();
  open_init ();
  underlying = netfs_startup (bootstrap, 0);

  /* An upper or work directory under the mount point would be written
     to through the directory the overlay hides.  The node under the
     mount point is only known now, so the refusal comes after settrans
     was answered; nothing was served yet.  */
  layer_from_port (underlying, &under.obj);
  walk_up (&under);
  for (unsigned i = 0; ovl_config.have_upper && i < 2; i++)
    if (is_within (&dirs[i], &under))
      error (1, 0, "%s %s is inside the mount point",
	     dirs[i].what, dirs[i].path);

  if (ovl_config.have_upper)
    prepare_writes (&layers[0], &dirs[1].obj);

  err = node_make_root (layers, nlayers, &top_st, &netfs_root_node);
  if (err)
    error (1, err, "cannot make the root node");
  layer_fault_arm ();

#ifdef OVL_STATS
  atexit (print_counters);
#endif

  netfs_server_loop ();
  return 0;
}
