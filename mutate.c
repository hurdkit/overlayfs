/* mutate.c - The callbacks that change names: create, link, unlink,
   mkdir, rmdir, rename.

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

/* Every mutator has one shape:

     take mut_lock (dropping the node lock libnetfs handed over);
     open the slots: probe the layers, find the live child node;
     check the caller against the overlay's view;
     plan (pure; fails here with the operation's errno);
     copy up what the plan needs: the file a link or a rename names,
     then the directory chain;
     lock the nodes, run the plan, apply the node transitions exactly
     when the commit step succeeded, unlock;
     leave mut_lock.

   Nothing here sends an RPC that changes a layer: txn_run does.  A
   copy-up changes a layer too, so it comes after every check: a call
   that is refused leaves the layers as they were.  */

#include "copyup.h"
#include "open.h"

#include <fcntl.h>
#include <hurd/fshelp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* ---- one name in one directory, with its node ---- */

struct mslot
{
  struct node *dir;
  const char *name;
  struct slot s;
  struct node *child;         /* the live node of the visible object, with
				 a reference, or NULL */
  char *path;                 /* DIR below the upper root, for a guard */
  /* An OCI ".wh.<name>" marker in upper stands in for this slot's
     whiteout (see mslot_open).  Converted to a chrdev whiteout by
     mslot_convert only once the operation will plan over the slot,
     so a refused operation changes no layer. */
  bool marker_in_upper;
  char marker_name[OVL_NAME_MAX + 1];
};

static void
mslot_close (struct mslot *ms)
{
  slot_release (&ms->s);
  if (ms->child)
    node_rele (ms->child);
  free (ms->path);
  memset (ms, 0, sizeof *ms);
}

/* A name as a client sent it, checked and copied.  libnetfs hands the
   names of dir_mkdir, dir_rmdir, dir_unlink, dir_link and dir_rename
   over as they came, and a libc leaves the trailing slashes of
   "mkdir d/" on.  Those are taken off here; a '/' anywhere else is
   refused, so every name below this point is one component.  */
struct cname
{
  char s[OVL_NAME_MAX + 1];
  bool dir_only;              /* it ended in '/': it names a directory or
				 nothing */
};

static error_t
name_take (const char *in, struct cname *out)
{
  size_t len = strlen (in);

  out->dir_only = len > 0 && in[len - 1] == '/';
  while (len > 0 && in[len - 1] == '/')
    len--;
  if (len == 0 || memchr (in, '/', len)
      || (in[0] == '.' && (len == 1 || (len == 2 && in[1] == '.'))))
    return EINVAL;
  if (len > OVL_NAME_MAX)
    return ENAMETOOLONG;
  /* The marker's name is the overlay's own, and so is any OCI
     whiteout name: creating ".wh.<target>" would silently whiteout
     <target> in every layer below.  */
  if (merge_name_reserved (in, len))
    return EPERM;
  {
    size_t tl;
    if (merge_wh_target (in, len, &tl))
      return EPERM;
  }
  memcpy (out->s, in, len);
  out->s[len] = '\0';
  return 0;
}

/* Caller holds mut_lock and no node lock.  The layer state of DIR
   changes only under mut_lock, so it is read without DIR's lock.  */
static error_t
mslot_open (struct mut *m, struct node *dir, const char *name,
	    struct mslot *ms)
{
  unsigned n = node_nlayers (dir);
  struct layer_obj *layers = calloc (n, sizeof *layers);
  error_t err;

  memset (ms, 0, sizeof *ms);
  if (!layers)
    return ENOMEM;
  for (unsigned i = 0; i < n; i++)
    layers[i] = *node_layer_dir (dir, i);
  err = slot_probe (layers, n, node_upper (dir) != NULL, name, &ms->s);
  free (layers);
  if (err)
    return err;

  /* An OCI ".wh.<name>" marker in upper is read as a whiteout, but
     the planners assume a whiteout slot holds a chrdev whiteout in
     upper (LINK_REPLACE over it, LINK_EXCL, rename-over rules).
     Convert it here, only when the operation will actually plan
     over this slot as a whiteout: the discriminator is whether
     the planner for the caller's operation treats US_WHITEOUT as
     "a whiteout to replace/unlink/link over" (create/link/mkdir/
     rename-over/unlink-over) versus merely "not visible" (a
     lookup-only or refused operation must change no layer).  The
     conversion is therefore requested by the caller via
     CONVERT_OK, set only after the operation's checks that can
     refuse without planning have passed (see one_slot and
     netfs_attempt_rename).  Until then this function only probes. */
  if (ms->s.upper == US_WHITEOUT)
    {
      struct upper_obj *updir = node_upper (dir);
      if (updir)
        {
          char whname[OVL_NAME_MAX + 1];
          size_t len = strlen (name);
          if (len + 4 <= OVL_NAME_MAX)
            {
              struct probe wp;
              memcpy (whname, ".wh.", 4);
              memcpy (whname + 4, name, len);
              whname[len + 4] = '\0';
              layer_probe (&updir->o, whname, false, &wp);
              /* Only the marker form needs conversion; a real
                 chrdev whiteout at NAME probes PR_ABSENT here. */
              if (wp.kind == PR_WHITEOUT)
                {
                  /* len+4 <= OVL_NAME_MAX was checked above, so
                     the full marker name fits. */
                  ms->marker_in_upper = true;
                  memcpy (ms->marker_name, whname, len + 5);
                }
              else if (wp.kind == PR_ERROR)
                {
                  slot_release (&ms->s);
                  return wp.err;
                }
              else if (wp.kind != PR_ABSENT)
                layer_put (&wp.obj);
            }
        }
    }
  ms->dir = dir;
  ms->name = name;
  if (ms->s.visible != V_NEGATIVE)
    ms->child = node_find_child (m, dir, name, ms->s.top_is_upper,
				 &ms->s.st);
  return 0;
}

/* Convert MS's upper OCI marker to a chrdev whiteout at NAME.
   Called only after the operation's refusing checks have passed
   and it is about to plan/run over this slot (see one_slot,
   netfs_attempt_rename), so a refused call changes no layer.
   The slot result is unchanged.  Caller holds mut_lock.

   Order matters: link the whiteout at NAME first, then unlink
   the marker.  The reverse leaves a window where neither name
   exists and the lower file resurrects.  LINK_REPLACE over NAME
   is safe here (NAME is absent by slot_probe, or holds the
   chrdev whiteout slot_probe already classified): it cannot
   displace a visible file.  If the unlink then fails, the slot
   holds both names: the whiteout wins in lookup (upper name
   probes PR_WHITEOUT before the marker is consulted), and the
   leftover marker is reported rather than hidden. */
static error_t
mslot_convert (struct mut *m, struct mslot *ms)
{
  struct upper_obj *updir;
  error_t err;

  if (!ms->marker_in_upper)
    return 0;
  updir = node_upper (ms->dir);
  if (!updir)
    return 0;
  err = txn_link_whiteout (m, &ovl_env, updir, ms->name, LINK_REPLACE);
  if (err == EISDIR)
    err = EIO;
  if (err)
    return err;
  err = layer_unlink (m, updir, ms->marker_name);
  if (!err)
    {
      ms->marker_in_upper = false;
      /* The slot still describes the marker form; production plans
	 must now take the chrdev-whiteout forms.  Without this the
	 plan tries to unlink the marker again (ENOENT -> ESTALE)
	 after conversion already removed it. */
      ms->s.marker_whiteout = false;
      ms->s.marker_hidden_file = false;
    }
  return err;
}

static error_t
count_entry (void *ctx, const struct layer_dirent *ent)
{
  (void) ctx, (void) ent;
  return EEXIST;
}

/* For a visible directory: is its merged listing empty, and does its
   upper directory hold nothing at all.  This runs under mut_lock, so it
   must not read more of a large directory than the answer needs.  */
static error_t
mslot_dir_facts (struct mslot *ms)
{
  struct layer_io io;
  error_t err;

  if (ms->s.visible != V_DIR)
    return 0;
  err = open_dir_empty (ms->s.objs, ms->s.nobjs, &ms->s.dir_empty);
  if (err)
    return err;

  if (!ms->s.top_is_upper)
    return 0;
  err = layer_io_open (&ms->s.objs[0], O_READ, &io);
  if (err)
    return err;
  err = layer_readdir (&io, count_entry, NULL);
  layer_io_close (&io);
  ms->s.upper_bare = err == 0;
  return err == EEXIST ? 0 : err;
}

/* ---- the caller against the overlay's view ---- */

static void
stat_of (const struct ovl_stat *st, struct stat *out)
{
  memset (out, 0, sizeof *out);
  out->st_mode = st->mode;
  out->st_uid = st->uid;
  out->st_gid = st->gid;
  out->st_author = st->author;
}

/* May USER look a name up in DIR, which is locked?  */
static error_t
dir_search_locked (struct iouser *user, struct node *dir)
{
  error_t err = dir->nn->detached ? ENOENT : node_refresh_stat (dir);
  if (!err)
    err = fshelp_access (&dir->nn_stat, S_IEXEC, user);
  return err;
}

/* The same with no node lock held.  A caller who may not search DIR
   must learn nothing about a name in it, so this comes before any
   answer that depends on the name.  */
static error_t
dir_search (struct iouser *user, struct node *dir)
{
  error_t err;

  node_lock (dir);
  err = dir_search_locked (user, dir);
  node_unlock (dir);
  return err;
}

/* May USER change the names in DIR, and remove or replace the object
   VICTIM in it (NULL when the name is free)?  Also fills *AT for an
   object USER creates in DIR.  No node lock held.  */
static error_t
dir_modify (struct iouser *user, struct node *dir,
	    const struct ovl_stat *victim, mode_t mode, struct new_attrs *at)
{
  struct stat vst;
  error_t err;

  node_lock (dir);
  err = dir_search_locked (user, dir);
  if (!err)
    {
      if (victim)
	stat_of (victim, &vst);
      err = fshelp_checkdirmod (&dir->nn_stat, victim ? &vst : NULL, user);
    }
  if (!err && at)
    {
      /* A new object is the caller's.  Its group is the caller's too,
	 unless the directory is setgid: then it is the directory's, and
	 a new directory is setgid as well.  This is Linux's rule and
	 libdiskfs's with --no-inherit-dir-group, which the Debian
	 filesystems run with.  No setuid or setgid bit is given that the
	 caller could not have set by chmod.  */
      memset (at, 0, sizeof *at);
      at->mode = mode & 07777;
      if (user->uids->num)
	at->uid = user->uids->ids[0];
      else
	{
	  at->uid = dir->nn_stat.st_uid;
	  at->mode &= ~S_ISUID;
	}
      if (dir->nn_stat.st_mode & S_ISGID)
	{
	  at->gid = dir->nn_stat.st_gid;
	  if (S_ISDIR (mode))
	    at->mode |= S_ISGID;
	  else if (!idvec_contains (user->gids, at->gid))
	    at->mode &= ~S_ISGID;
	}
      else if (user->gids->num)
	at->gid = user->gids->ids[0];
      else
	{
	  at->gid = dir->nn_stat.st_gid;
	  at->mode &= ~S_ISGID;
	}
      at->author = at->uid;
    }
  node_unlock (dir);
  return err;
}

static bool
plan_has_guard (const struct plan *p)
{
  for (unsigned i = 0; i < p->nsteps; i++)
    if (p->steps[i].op == ST_GUARD_SET)
      return true;
  return false;
}

static error_t
mslot_path (struct mut *m, struct mslot *ms)
{
  ms->path = malloc (TXN_PATH_MAX);
  if (!ms->path)
    return ENOMEM;
  return node_path (m, ms->dir, ms->path, TXN_PATH_MAX);
}

/* The visible object of MS was removed or replaced on disk.  Called
   with the child and the directory locked.  */
static void
child_gone (struct mut *m, struct mslot *ms)
{
  /* An upper file with another name left stays what it is.  */
  bool last_name = ms->s.visible == V_DIR || !ms->s.top_is_upper
    || ms->s.st.nlink <= 1;

  if (ms->s.top_is_upper && last_name)
    node_origin_forget (ms->s.st.real_ino);
  if (!ms->child)
    return;
  if (last_name)
    node_detach (m, ms->child);
  else
    node_changed (ms->child);
}

/* ---- operations on one slot ---- */

enum one_op { ONE_UNLINK, ONE_RMDIR, ONE_MKDIR, ONE_CREATE, ONE_LINK };

/* Linux's rule for hard links with fs.protected_hardlinks set, which
   the distributions set: the owner of a file, and root, may link it;
   anyone else only a regular file that he may read and write and that
   is neither setuid nor setgid with group execute.  Without it a user
   could pin another user's file under a name of his own, and here
   could make the overlay copy up a file he cannot read.  */
static error_t
link_allowed (struct iouser *user, struct stat *st)
{
  if (fshelp_isowner (st, user) == 0)
    return 0;
  if (!S_ISREG (st->st_mode) || (st->st_mode & S_ISUID)
      || (st->st_mode & (S_ISGID | S_IXGRP)) == (S_ISGID | S_IXGRP)
      || fshelp_access (st, S_IREAD, user)
      || fshelp_access (st, S_IWRITE, user))
    return EPERM;
  return 0;
}

/* May USER give FILE another name?  No node lock held.  */
static error_t
link_source_ok (struct iouser *user, struct node *file)
{
  error_t err;

  if (node_is_dir (file))
    return EPERM;
  node_lock (file);
  /* A file that lost its last name cannot get a new one -- unless
     the inode still lives in upper and a port holds it: layer
     clients nested under us rely on resurrecting exactly that
     (a txn replaces a name with a whiteout, then links the held
     file port back over it; raw ext2fs allows the re-link).
     Detached with no upper object there is nothing to link. */
  if (file->nn->detached && !file->nn->fresh && !node_upper (file))
    err = ENOENT;
  else
    err = node_refresh_stat (file);
  /* A caller with no user id at all owns nothing, not even the
     dir_mkfile node he has just made, and must still be able to give
     it its name.  Anyone else is held to the rule for such a node too:
     the port of another user's unnamed file is not a right to name it.  */
  if (!err && !(file->nn->fresh && user->uids->num == 0))
    err = link_allowed (user, &file->nn_stat);
  node_unlock (file);
  return err;
}

/* Every check of a single-slot operation, and its plan.  Changes no
   layer.  Caller holds mut_lock and no node lock.  *NOTHING: the
   operation is done without a change.  */
static error_t
one_check (enum one_op op, struct iouser *user, struct node *dir,
	   const struct cname *cn, mode_t mode, struct node *file,
	   bool replace, struct mslot *ms, struct plan *plan,
	   struct new_attrs *attrs, bool *nothing)
{
  bool removes = op == ONE_UNLINK || op == ONE_RMDIR;
  error_t err = dir_search (user, dir);

  *nothing = false;
  if (err)
    return err;

  /* A link over another name of the same file changes nothing.  */
  *nothing = op == ONE_LINK && replace && ms->child == file;
  if (*nothing)
    return 0;

  if (op == ONE_RMDIR)
    err = mslot_dir_facts (ms);
  if (!err)
    switch (op)
      {
      case ONE_UNLINK:
	err = plan_unlink (&ms->s, plan);
	break;
      case ONE_RMDIR:
	err = plan_rmdir (&ms->s, plan);
	break;
      case ONE_MKDIR:
	err = plan_mkdir (&ms->s, plan);
	break;
      case ONE_CREATE:
	err = plan_create (&ms->s, false, false, plan);
	break;
      case ONE_LINK:
	err = plan_create (&ms->s, true, replace, plan);
	break;
      }
  /* "name/" where the operation makes or removes a non-directory.  */
  if (!err && cn->dir_only && op != ONE_MKDIR && op != ONE_RMDIR)
    err = ms->s.visible == V_NEGATIVE ? ENOENT : ENOTDIR;
  /* Linux reports a name that exists before it judges the source.  */
  if (!err && op == ONE_LINK)
    err = link_source_ok (user, file);
  /* The caller may search the directory, so he may know which names
     are in it.  ENOENT and EEXIST come before the write permission, as
     on Linux; what the object is does not.  */
  if (!err || err == ENOTEMPTY || err == EISDIR || err == ENOTDIR)
    {
      error_t perr = dir_modify (user, dir,
				 ms->s.visible != V_NEGATIVE
				 && (removes || replace) ? &ms->s.st : NULL,
				 mode, attrs);
      if (perr)
	err = perr;
    }
  return err;
}

/* Run one single-slot operation.  No node lock held on entry or return.
   FILE is the object for ONE_LINK.  For ONE_CREATE, *MADE is the new
   node, referenced.  */
static error_t
one_slot (enum one_op op, struct iouser *user, struct node *dir,
	  const char *client_name, mode_t mode, struct node *file, bool replace,
	  struct node **made)
{
  struct cname cn;
  const char *name = cn.s;
  struct mut *m;
  struct mslot ms;
  struct txn_args args = { 0 };
  struct new_attrs attrs;
  struct plan plan;
  bool committed = false, nothing;
  struct node *held[3];
  error_t err;

  err = copyup_writable ();
  if (!err)
    err = name_take (client_name, &cn);
  if (err)
    return err;

  for (;;)
    {
      m = mut_enter (NULL);
      err = copyup_writable ();
      if (!err)
	err = mslot_open (m, dir, name, &ms);
      if (err)
	{
	  mut_exit (m, NULL);
	  return err;
	}
      err = one_check (op, user, dir, &cn, mode, file, replace, &ms, &plan,
		       &attrs, &nothing);
      if (err || nothing || op != ONE_LINK || node_upper (file))
	break;

      /* A hard link is made in upper, so the file goes there first, with
	 its data.  The copy takes mut_lock itself, and the checks run
	 again on what is there afterwards.  */
      mslot_close (&ms);
      mut_exit (m, NULL);
      node_lock (file);
      err = copyup_ensure (file, COPYUP_DATA);
      node_unlock (file);
      if (err)
	return err;
    }
  if (err || nothing)
    goto out;

  /* Checks have passed and the operation will run over this slot:
     an upper OCI marker, if any, becomes a chrdev whiteout now, so
     the plan below sees the whiteout it assumes.  A refused call
     above changed no layer.  No quota charge here: a fresh create
     starts empty (growth charged by write/truncate as data lands),
     a link adds only a name to an already-upper file, and dir
     copy-ups charge themselves in copyup_one_dir. */
  bool was_marker = ms.s.marker_whiteout;
  err = mslot_convert (m, &ms);
  if (!err && was_marker)
    {
      /* The plan was built for the marker form; rebuild it for the
	 chrdev whiteout conversion just made (see mslot_convert). */
      switch (op)
	{
	case ONE_UNLINK: err = plan_unlink (&ms.s, &plan); break;
	case ONE_RMDIR: err = plan_rmdir (&ms.s, &plan); break;
	case ONE_MKDIR: err = plan_mkdir (&ms.s, &plan); break;
	case ONE_CREATE: err = plan_create (&ms.s, false, false, &plan); break;
	case ONE_LINK: err = plan_create (&ms.s, true, replace, &plan); break;
	}
    }
  if (!err)
    err = copyup_ensure_dir (m, dir);
  if (!err && plan_has_guard (&plan))
    err = mslot_path (m, &ms);
  if (err)
    goto out;

  args.src_dir = node_upper (dir);
  args.src_name = name;
  args.src_path = ms.path;
  args.attrs = &attrs;
  held[0] = dir;
  held[1] = ms.child;
  held[2] = file;
  mut_lock_nodes (m, held, 3);
  if (op == ONE_LINK)
    {
      /* Checked before, and again now that the node is locked.
	 Same rule as link_source_ok: detached is fatal only with
	 no upper object to link. */
      if (file->nn->detached && !file->nn->fresh && !node_upper (file))
	err = ENOENT;
      args.src_obj = node_upper (file);
    }
  if (!err)
    err = txn_run (m, &ovl_env, &plan, 0, plan.nsteps, &args, &committed);
  if (committed)
    {
      if (ms.s.visible != V_NEGATIVE)
	child_gone (m, &ms);
      node_changed (dir);
      if (op == ONE_LINK)
	{
	  if (file->nn->fresh)
	    node_attach (m, file);
	  else
	    node_changed (file);
	}
    }
  if (committed && op == ONE_CREATE)
    {
      /* The node is made and indexed before DIR is unlocked, so a
	 lookup of the new name finds it and makes no second one.  The
	 file is on disk whatever happens here; on a failure the
	 caller's next lookup makes the node.  */
      struct ovl_stat st;
      error_t nerr = layer_stat (&args.tmp0.o, &st);
      if (!nerr)
	nerr = node_new_upper (&args.tmp0, &st, made);
      if (!nerr)
	node_attach (m, *made);
      else if (!err)
	err = nerr;
    }
  mut_unlock_nodes (m, held, 3);

 out:
  if (args.tmp0.o.handle)
    layer_put (&args.tmp0.o);
  mslot_close (&ms);
  mut_exit (m, NULL);
  return err;
}

/* libnetfs enters with DIR locked and wants it unlocked.  */
error_t
netfs_attempt_create_file (struct iouser *user, struct node *dir,
			   const char *name, mode_t mode, struct node **np)
{
  struct node *made = NULL;
  error_t err;

  *np = NULL;
  node_lock_adopt ();
  node_unlock (dir);
  err = one_slot (ONE_CREATE, user, dir, name, mode, NULL, false, &made);
  if (err)
    return err;
  node_lock (made);
  node_lock_disown ();
  *np = made;
  return 0;
}

/* libnetfs enters with DIR locked and wants it locked.  */
static error_t
locked_dir_op (enum one_op op, struct iouser *user, struct node *dir,
	       const char *name, mode_t mode)
{
  error_t err;

  node_lock_adopt ();
  node_unlock (dir);
  err = one_slot (op, user, dir, name, mode, NULL, false, NULL);
  node_lock (dir);
  node_lock_disown ();
  return err;
}

error_t
netfs_attempt_unlink (struct iouser *user, struct node *dir, const char *name)
{
  return locked_dir_op (ONE_UNLINK, user, dir, name, 0);
}

error_t
netfs_attempt_rmdir (struct iouser *user, struct node *dir, const char *name)
{
  return locked_dir_op (ONE_RMDIR, user, dir, name, 0);
}

error_t
netfs_attempt_mkdir (struct iouser *user, struct node *dir, const char *name,
		     mode_t mode)
{
  return locked_dir_op (ONE_MKDIR, user, dir, name, mode);
}

/* libnetfs enters with nothing locked.  */
error_t
netfs_attempt_link (struct iouser *user, struct node *dir, struct node *file,
		    const char *name, int excl)
{
  return one_slot (ONE_LINK, user, dir, name, 0, file, !excl, NULL);
}

/* An unnamed file for symlink, mknod, mkfifo and bind, which set its
   type and then link it.  It needs no name, so no mut_lock.  libnetfs
   enters with DIR locked and wants it unlocked.  */
error_t
netfs_attempt_mkfile (struct iouser *user, struct node *dir, mode_t mode,
		      struct node **np)
{
  struct upper_obj up = { { 0, 0 } };
  struct new_attrs at;
  struct node *made = NULL;
  struct ovl_stat st;
  error_t err;

  *np = NULL;
  node_lock_adopt ();
  node_unlock (dir);
  err = copyup_writable ();
  if (!err)
    err = dir_modify (user, dir, NULL, mode, &at);
  if (!err)
    err = layer_mkfile (&ovl_env.staging, 0, &up);
  if (!err)
    err = layer_chown (&up, at.uid, at.gid);
  if (!err)
    err = layer_chmod (&up, at.mode);
  if (!err)
    err = layer_chauthor (&up, at.author);
  if (!err)
    err = layer_stat (&up.o, &st);
  if (!err)
    err = node_new_upper (&up, &st, &made);
  if (up.o.handle)
    layer_put (&up.o);
  if (err)
    return err;
  node_lock (made);
  node_lock_disown ();
  *np = made;
  return 0;
}

/* ---- rename ---- */

#define RENAME_RETRIES 8

/* Every check of a rename, and its plan.  Changes no layer.  Caller
   holds mut_lock and no node lock.  *NOTHING: the rename is done
   without a change.  */
static error_t
rename_check (struct iouser *user, struct mut *m, struct node *fromdir,
	      struct node *todir, struct node *src, struct mslot *from,
	      struct mslot *to, bool dir_only, bool excl, struct plan *plan,
	      bool *nothing)
{
  error_t err;

  *nothing = false;
  if (from->s.visible == V_NEGATIVE)
    return ENOENT;
  if (from->child != src)
    return ESTALE;
  err = dir_modify (user, fromdir, &from->s.st, 0, NULL);
  if (!err)
    err = dir_modify (user, todir,
		      to->s.visible != V_NEGATIVE ? &to->s.st : NULL, 0, NULL);
  /* "name/" for a file.  */
  if (!err && dir_only && !node_is_dir (src))
    err = ENOTDIR;
  if (err)
    return err;

  /* Onto itself, or onto another name of the same file: nothing to do,
     and nothing is removed.  */
  if (to->child == src)
    {
      *nothing = true;
      return excl ? EEXIST : 0;
    }

  if (node_is_dir (src))
    {
      if (node_is_within (m, todir, src))
	err = EINVAL;
      /* Moving a directory rewrites its "..".  */
      else if (todir != fromdir)
	{
	  node_lock (src);
	  err = fshelp_access (&src->nn_stat, S_IWRITE, user);
	  node_unlock (src);
	}
    }
  if (!err)
    err = mslot_dir_facts (to);
  if (!err)
    err = plan_rename (&from->s, &to->s, excl, plan);
  return err;
}

/* libnetfs enters with nothing locked.  */
error_t
netfs_attempt_rename (struct iouser *user, struct node *fromdir,
		      const char *client_from, struct node *todir,
		      const char *client_to, int excl)
{
  struct cname cfrom, cto;
  const char *fromname = cfrom.s, *toname = cto.s;
  struct node *src = NULL, *held[4];
  struct mslot from, to;
  struct txn_args args = { 0 };
  struct plan plan;
  struct mut *m;
  bool committed = false, nothing, copy;
  error_t err;

  err = copyup_writable ();
  if (!err)
    err = name_take (client_from, &cfrom);
  if (!err)
    err = name_take (client_to, &cto);
  if (err)
    return err;

  for (unsigned try = 0;; try++)
    {
      /* The source needs a node: a directory must be checked against
	 the target's ancestors, and a lower file is copied up outside
	 mut_lock.  The lookup also checks search permission.  */
      pthread_mutex_lock (&fromdir->lock);
      err = netfs_attempt_lookup (user, fromdir, fromname, &src);
      if (err)
	return err;
      node_lock_adopt ();
      node_unlock (src);

      m = mut_enter (NULL);
      err = copyup_writable ();
      if (!err)
	err = mslot_open (m, fromdir, fromname, &from);
      if (!err)
	{
	  err = mslot_open (m, todir, toname, &to);
	  if (err)
	    mslot_close (&from);
	}
      if (err)
	{
	  mut_exit (m, NULL);
	  node_rele (src);
	  return err;
	}
      /* Someone renamed or replaced the source between the lookup and
	 mut_lock: look again.  */
      copy = false;
      if (from.child == src || from.s.visible == V_NEGATIVE
	  || try >= RENAME_RETRIES)
	{
	  err = rename_check (user, m, fromdir, todir, src, &from, &to,
			      cfrom.dir_only || cto.dir_only, excl, &plan,
			      &nothing);
	  if (err || nothing || node_is_dir (src) || node_upper (src))
	    break;
	  copy = true;
	}
      mslot_close (&from);
      mslot_close (&to);
      mut_exit (m, NULL);
      /* A rename is made in upper, so the file goes there first, with
	 its data.  The copy takes mut_lock itself, and the checks run
	 again on what is there afterwards.  */
      if (copy)
	{
	  node_lock (src);
	  err = copyup_ensure (src, COPYUP_DATA);
	  node_unlock (src);
	}
      node_rele (src);
      if (err)
	return err;
    }
  if (err || nothing)
    goto out;

  /* Checks have passed: convert any upper OCI marker on the
     target slot before the plan runs (see one_slot).  The source
     slot needs no conversion: a visible source has no marker in
     upper (slot_probe would have made it a whiteout), and an
     invisible source was refused above. */
  bool was_marker_to = to.s.marker_whiteout;
  err = mslot_convert (m, &to);
  if (!err && was_marker_to)
    {
      /* Rebuild the rename plan for the converted target (see
	 one_slot).  Dir facts for the target were gathered before
	 conversion; the converted slot is still V_NEGATIVE, so they
	 still hold. */
      err = plan_rename (&from.s, &to.s, excl, &plan);
    }
  if (!err)
    err = copyup_ensure_dir (m, fromdir);
  if (!err)
    err = copyup_ensure_dir (m, todir);
  if (!err && plan_has_guard (&plan))
    {
      err = mslot_path (m, &from);
      if (!err)
	err = mslot_path (m, &to);
    }
  if (err)
    goto out;

  args.src_dir = node_upper (fromdir);
  args.dst_dir = node_upper (todir);
  args.src_name = fromname;
  args.dst_name = toname;
  args.src_path = from.path;
  args.dst_path = to.path;
  held[0] = src;
  held[1] = to.child;
  held[2] = fromdir;
  held[3] = todir;
  mut_lock_nodes (m, held, 4);
  args.src_obj = node_upper (src);
  if (!args.src_obj)
    /* A lower directory was refused by the planner, and a file was
       copied up above.  */
    err = EIO;
  else
    err = txn_run (m, &ovl_env, &plan, 0, plan.nsteps, &args, &committed);
  if (committed)
    {
      if (to.s.visible != V_NEGATIVE)
	child_gone (m, &to);
      if (node_is_dir (src))
	{
	  error_t rerr = node_reparent (m, src, todir, toname);
	  if (rerr)
	    /* The node would keep the old parent: take it out of the
	       index so that the next lookup makes a true one.  */
	    node_detach (m, src);
	}
      node_changed (src);
      node_changed (fromdir);
      node_changed (todir);
    }
  mut_unlock_nodes (m, held, 4);

 out:
  if (args.tmp0.o.handle)
    layer_put (&args.tmp0.o);
  mslot_close (&from);
  mslot_close (&to);
  mut_exit (m, NULL);
  node_rele (src);
  return err;
}
