/* layer_model.c - layer.h in memory, with fault injection and the two
   crash models.  See layer_model.h.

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

#include "layer_model.h"
#include "../merge.h"           /* merge_wh_target, as in layer_hurd.c */

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

struct model model;
struct mop model_log[MLOG_MAX];
unsigned model_nlog;
jmp_buf model_crash_jmp;
bool model_torn_renames;
bool model_upper_died;

static enum model_fault fault_mode;
static unsigned fault_at, mutations;

void
model_arm (enum model_fault mode, unsigned at)
{
  fault_mode = mode;
  fault_at = at;
  mutations = 0;
}

unsigned
model_mutations (void)
{
  return mutations;
}

/* The armed check is a single predicted branch in the disarmed
   case (MF_NONE, the overwhelming majority: every replay mount
   runs unarmed), so the 4e7+ gate calls per slice stay a counter
   increment.  Sampling attributed ~20% to the three-way compare
   chain under -pg, which is instrumentation overhead on an
   inlined-nowhere hot leaf, not real work. */
static error_t
gate (void)
{
  mutations++;
  if (__glibc_unlikely (fault_mode != MF_NONE))
    {
      if (fault_mode == MF_CRASH && mutations == fault_at)
	longjmp (model_crash_jmp, 1);
      if ((fault_mode == MF_FAIL && mutations == fault_at)
	  || (fault_mode == MF_FAIL_FROM && mutations >= fault_at))
	return EIO;
    }
  return 0;
}

/* ---- objects ---- */

#define OBJ(handle) ((int) (handle) - 1)

static struct mobj *
obj_of (const struct layer_obj *o)
{
  int i = OBJ (o->handle);
  if (i < 0 || i >= MOBJ_MAX || model.obj[i].kind == MK_FREE)
    {
      fprintf (stderr, "layer model: bad handle %d\n", i);
      abort ();
    }
  return &model.obj[i];
}

struct layer_obj
model_handle (int obj)
{
  return (struct layer_obj) { obj + 1, model.obj[obj].layer };
}

static int
new_obj (int forced, enum mkind kind, uint8_t layer)
{
  int i = forced;
  if (i < 0)
    for (i = 0; i < MOBJ_MAX && model.obj[i].kind != MK_FREE; i++)
      ;
  if (i >= MOBJ_MAX)
    {
      fprintf (stderr, "layer model: out of objects\n");
      abort ();
    }
  memset (&model.obj[i], 0, sizeof model.obj[i]);
  model.obj[i].kind = kind;
  model.obj[i].layer = layer;
  return i;
}

static int
find_ent (const struct mobj *dir, const char *name)
{
  for (int i = 0; i < dir->nent; i++)
    if (strcmp (dir->ent[i].name, name) == 0)
      return i;
  return -1;
}

static void
del_ent (struct mobj *dir, int at)
{
  model.obj[dir->ent[at].obj].nlink--;
  dir->ent[at] = dir->ent[--dir->nent];
}

static error_t
add_ent (struct mobj *dir, const char *name, int obj)
{
  if (dir->nent == MENT_MAX || strlen (name) >= MNAME_MAX)
    {
      fprintf (stderr, "layer model: directory or name too big (%s)\n", name);
      abort ();
    }
  snprintf (dir->ent[dir->nent].name, MNAME_MAX, "%s", name);
  dir->ent[dir->nent++].obj = obj;
  model.obj[obj].nlink++;
  return 0;
}

/* ---- applying one mutation ---- */

/* A rename is two directory writes: the name enters DIR2 and leaves
   DIR.  A machine crash may keep either one alone when the directories
   differ.  */
enum rename_half { RH_WHOLE, RH_ENTER, RH_LEAVE };

static error_t
apply_rename (const struct mop *op, enum rename_half half)
{
  struct mobj *dir = &model.obj[op->dir], *to = &model.obj[op->dir2];
  int from_at = find_ent (dir, op->name), to_at;

  if (to->kind != MK_DIR)
    return ENOTDIR;
  if (from_at < 0)
    return ENOENT;
  if (half == RH_LEAVE)
    {
      del_ent (dir, from_at);
      return 0;
    }
  int moved = dir->ent[from_at].obj;
  to_at = find_ent (to, op->name2);
  if (to_at >= 0)
    {
      struct mobj *old = &model.obj[to->ent[to_at].obj];
      if (op->flag)
	return EEXIST;
      if (to->ent[to_at].obj == moved)
	return 0;
      if (model.obj[moved].kind == MK_DIR)
	{
	  if (old->kind != MK_DIR)
	    return ENOTDIR;
	  if (old->nent != 0)
	    return ENOTEMPTY;
	}
      else if (old->kind == MK_DIR)
	return EISDIR;
      del_ent (to, to_at);
      from_at = find_ent (dir, op->name);
    }
  model.obj[moved].nlink++;
  if (half == RH_WHOLE)
    del_ent (dir, from_at);
  model.obj[moved].nlink--;
  if (model.obj[moved].kind == MK_DIR)
    model.obj[moved].parent = op->dir2;
  return add_ent (to, op->name2, moved);
}

static int
names_of (int obj)
{
  int n = 0;
  for (int i = 0; i < MOBJ_MAX; i++)
    if (model.obj[i].kind == MK_DIR)
      for (int k = 0; k < model.obj[i].nent; k++)
	n += model.obj[i].ent[k].obj == obj;
  return n;
}

static error_t
apply (const struct mop *op)
{
  struct mobj *dir = op->dir >= 0 ? &model.obj[op->dir] : NULL;
  struct mobj *obj = op->obj >= 0 ? &model.obj[op->obj] : NULL;
  int at;

  if (dir && dir->kind != MK_DIR)
    return dir->kind == MK_FREE ? ENOENT : ENOTDIR;

  switch (op->type)
    {
    case MO_MKFILE:
      new_obj (op->obj, MK_FILE, OVL_UPPER);
      model.obj[op->obj].mode = op->val;
      return 0;

    case MO_MKDIR:
      if (find_ent (dir, op->name) >= 0)
	return EEXIST;
      new_obj (op->obj, MK_DIR, dir->layer);
      model.obj[op->obj].mode = op->val;
      model.obj[op->obj].parent = op->dir;
      return add_ent (dir, op->name, op->obj);

    case MO_LINK:
      if (obj->kind == MK_FREE)
	return ENOENT;
      if (obj->kind == MK_DIR)
	return EPERM;
      at = find_ent (dir, op->name);
      if (at >= 0)
	{
	  if (op->flag == LINK_EXCL)
	    return EEXIST;
	  if (model.obj[dir->ent[at].obj].kind == MK_DIR)
	    return EISDIR;
	  if (dir->ent[at].obj == op->obj)
	    return 0;
	  del_ent (dir, at);
	}
      return add_ent (dir, op->name, op->obj);

    case MO_RENAME:
      return apply_rename (op, RH_WHOLE);

    case MO_UNLINK:
      at = find_ent (dir, op->name);
      if (at < 0)
	return ENOENT;
      if (model.obj[dir->ent[at].obj].kind == MK_DIR)
	return EPERM;
      del_ent (dir, at);
      return 0;

    case MO_RMDIR:
      at = find_ent (dir, op->name);
      if (at < 0)
	return ENOENT;
      if (model.obj[dir->ent[at].obj].kind != MK_DIR)
	return ENOTDIR;
      if (model.obj[dir->ent[at].obj].nent != 0)
	return ENOTEMPTY;
      if (names_of (dir->ent[at].obj) > 1
	  && model.obj[dir->ent[at].obj].parent != op->dir)
	{
	  model_upper_died = true;
	  return EIO;
	}
      del_ent (dir, at);
      return 0;

    case MO_SETTRANS:
      if (obj->kind == MK_FREE)
	return ENOENT;
      if (strcmp (op->bytes, OVL_REC_CHRDEV) == 0
	  && memcmp (op->bytes + sizeof OVL_REC_CHRDEV, "0\0" "0", 4) == 0)
	obj->kind = MK_WHITEOUT;
      else if (strcmp (op->bytes, OVL_REC_SYMLINK) == 0)
	obj->kind = MK_SYMLINK;
      obj->kind_volatile = true;
      return 0;

    case MO_WRITE:
      if (obj->kind == MK_FREE)
	return ENOENT;
      if (op->val + op->nbytes > MBYTES_MAX)
	return EFBIG;
      memcpy (obj->bytes + op->val, op->bytes, op->nbytes);
      if (obj->nbytes < op->val + op->nbytes)
	obj->nbytes = op->val + op->nbytes;
      obj->data = 1000 + obj->nbytes;
      obj->data_durable = false;
      return 0;

    case MO_COPY:
      if (obj->kind == MK_FREE)
	return ENOENT;
      obj->data = op->val;
      obj->data_durable = false;
      return 0;

    case MO_SETSIZE:
      if (obj->kind == MK_FREE)
	return ENOENT;
      obj->data = 0;
      obj->nbytes = 0;
      obj->data_durable = false;
      return 0;

    case MO_CHMOD:
    case MO_CHOWN:
    case MO_TOUCH:
      if (obj->kind == MK_FREE)
	return ENOENT;
      /* Times and the author are not in the view, so losing a change
	 to them cannot be told from keeping it.  */
      if (op->type == MO_TOUCH)
	return 0;
      if (op->type == MO_CHMOD)
	obj->mode = op->val;
      else
	obj->uid = op->val;
      obj->attr_durable = false;
      return 0;
    }
  return EINVAL;
}

static bool
is_name_change (enum mop_type type)
{
  return type == MO_LINK || type == MO_RENAME || type == MO_UNLINK
    || type == MO_RMDIR || type == MO_MKDIR;
}

/* Gate, apply, and log what was applied.  */
static error_t
mutate (struct mop *op)
{
  error_t err = gate ();
  if (!err)
    err = apply (op);
  if (!err)
    {
      if (model_nlog == MLOG_MAX)
	{
	  fprintf (stderr, "layer model: log full\n");
	  abort ();
	}
      model_log[model_nlog++] = *op;
    }
  return err;
}

static struct mop
op_init (enum mop_type type)
{
  struct mop op;
  memset (&op, 0, sizeof op);
  op.type = type;
  op.dir = op.obj = op.dir2 = -1;
  return op;
}

static void
op_name (char *dst, const char *name)
{
  if (strlen (name) >= MNAME_MAX)
    {
      fprintf (stderr, "layer model: name too long: %s\n", name);
      abort ();
    }
  strcpy (dst, name);
}

/* ---- setup and crashes ---- */

void
model_reset (unsigned nlower)
{
  memset (&model, 0, sizeof model);
  for (unsigned l = 0; l <= nlower; l++)
    {
      model.root[l] = new_obj (-1, MK_DIR, l);
      model.obj[model.root[l]].nlink = 1;
    }
  model.work = new_obj (-1, MK_DIR, OVL_UPPER);
  model.obj[model.work].nlink = 1;
  model_settle ();
}

int
model_find (unsigned layer, const char *path)
{
  int cur = model.root[layer];
  char comp[MNAME_MAX];

  while (*path)
    {
      size_t len = strcspn (path, "/");
      memcpy (comp, path, len);
      comp[len] = '\0';
      path += len + (path[len] == '/');
      if (model.obj[cur].kind != MK_DIR)
	return -1;
      int at = find_ent (&model.obj[cur], comp);
      if (at < 0)
	return -1;
      cur = model.obj[cur].ent[at].obj;
    }
  return cur;
}

int
model_add (unsigned layer, const char *path, char kind, int tag)
{
  const char *slash = strrchr (path, '/');
  char parent[128] = "";
  if (slash)
    snprintf (parent, sizeof parent, "%.*s", (int) (slash - path), path);
  int dir = model_find (layer, parent);
  if (dir < 0)
    {
      fprintf (stderr, "layer model: no parent for %s\n", path);
      abort ();
    }
  int obj = new_obj (-1, kind == 'd' ? MK_DIR : kind == 'w' ? MK_WHITEOUT
		     : MK_FILE, layer);
  model.obj[obj].data = tag;
  model.obj[obj].mode = kind == 'd' ? 0755 : 0644;
  model.obj[obj].parent = dir;
  add_ent (&model.obj[dir], slash ? slash + 1 : path, obj);
  return obj;
}

void
model_settle (void)
{
  for (int i = 0; i < MOBJ_MAX; i++)
    {
      model.obj[i].data_durable = model.obj[i].attr_durable = true;
      model.obj[i].kind_volatile = false;
    }
  memset (model.locked, 0, sizeof model.locked);
  model_nlog = 0;
}

static void
mark (int obj, bool *seen)
{
  if (seen[obj])
    return;
  seen[obj] = true;
  if (model.obj[obj].kind == MK_DIR)
    for (int i = 0; i < model.obj[obj].nent; i++)
      mark (model.obj[obj].ent[i].obj, seen);
}

void
model_translator_died (void)
{
  bool seen[MOBJ_MAX] = { false };
  for (int l = 0; l < 4; l++)
    if (l == 0 || model.root[l] != 0)
      mark (model.root[l], seen);
  mark (model.work, seen);
  for (int i = 0; i < MOBJ_MAX; i++)
    if (!seen[i])
      model.obj[i].kind = MK_FREE;
  memset (model.locked, 0, sizeof model.locked);
}

unsigned
model_machine_died (const struct model *base, uint32_t drop)
{
  static struct model crashed;
  unsigned volatile_changes = 0;

  crashed = model;
  model = *base;
  for (unsigned i = 0; i < model_nlog; i++)
    {
      const struct mop *op = &model_log[i];
      bool keep = true, keep2 = true;

      if (is_name_change (op->type) && !op->dir_synced)
	keep = !(drop >> volatile_changes++ & 1);
      if (op->type == MO_RENAME && op->dir2 != op->dir && model_torn_renames)
	{
	  if (!op->dir2_synced)
	    keep2 = !(drop >> volatile_changes++ & 1);
	}
      else
	{
	  /* Whole or missing, and durable once both directories are.  */
	  if (op->type == MO_RENAME && op->dir_synced && !op->dir2_synced)
	    keep = !(drop >> volatile_changes++ & 1);
	  keep2 = keep;
	}
      /* A change whose ground an earlier loss took away is lost too.  */
      if (keep && keep2)
	(void) apply (op);
      else if (keep || keep2)
	(void) apply_rename (op, keep2 ? RH_ENTER : RH_LEAVE);
    }
  for (int i = 0; i < MOBJ_MAX; i++)
    {
      struct mobj *o = &model.obj[i];
      if (o->kind == MK_FREE || crashed.obj[i].kind == MK_FREE)
	continue;
      if (!crashed.obj[i].data_durable)
	o->data = -1;
      if (!crashed.obj[i].attr_durable)
	o->mode = o->uid = -1;
      if (crashed.obj[i].kind_volatile)
	{
	  o->kind = MK_FILE;
	  o->mode = o->uid = -1;
	}
    }
  /* What is left is what the disk holds.  */
  for (int i = 0; i < MOBJ_MAX; i++)
    {
      model.obj[i].data_durable = model.obj[i].attr_durable = true;
      model.obj[i].kind_volatile = false;
    }
  model_translator_died ();
  return volatile_changes;
}

/* ---- layer.h: reading ---- */

void
layer_ref (struct layer_obj *obj)
{
  (void) obj;
}

void
layer_put (struct layer_obj *obj)
{
  obj->handle = 0;
}

static void
fill_stat (int i, struct ovl_stat *st)
{
  const struct mobj *o = &model.obj[i];
  memset (st, 0, sizeof *st);
  st->real_ino = i + 1;
  st->mode = (o->kind == MK_DIR ? S_IFDIR : o->kind == MK_WHITEOUT ? S_IFCHR
	      : o->kind == MK_SYMLINK ? S_IFLNK : S_IFREG) | (o->mode & 07777);
  st->nlink = o->nlink;
  st->uid = o->uid;
  st->size = o->nbytes;
  /* Allocated-block accounting for quota walks: one 512-byte block
     per started block of data, like ext2fs.  Directories carry
     their entry bytes so a tree's total is nonzero. */
  st->blocks = o->nbytes ? (o->nbytes + 511) / 512 : 0;
  st->blksize = 4096;
}

static void
layer_probe_impl (const struct layer_obj *dir, const char *name,
		  bool want_opaque, bool raw, struct probe *out)
{
  const struct mobj *d = obj_of (dir);
  memset (out, 0, sizeof *out);
  int at = d->kind == MK_DIR ? find_ent (d, name) : -1;
  if (at < 0)
    {
      out->kind = PR_ABSENT;
      return;
    }
  int i = d->ent[at].obj;
  fill_stat (i, &out->st);
  /* Merge-wh_target: a non-directory ".wh.<target>" entry probes
     as a whiteout, matching layer_hurd.c; a directory of that name
     is ordinary.  A model whiteout (MK_WHITEOUT, e.g. ".wh.foo"
     made with kind 'w') also probes as one here.  */
  {
    size_t tlen;
    if (!raw && merge_wh_target (name, strlen (name), &tlen) && model.obj[i].kind != MK_DIR)
      {
        out->kind = PR_WHITEOUT;
        out->st = (struct ovl_stat) { 0 };
        return;
      }
  }
  if (model.obj[i].kind == MK_WHITEOUT)
    {
      out->kind = PR_WHITEOUT;
      return;
    }
  out->obj = model_handle (i);
  out->kind = model.obj[i].kind != MK_DIR ? PR_NONDIR
    : want_opaque && find_ent (&model.obj[i], OVL_OPAQUE_NAME) >= 0
    ? PR_DIR_OPAQUE : PR_DIR;
}

void
layer_probe (const struct layer_obj *dir, const char *name, bool want_opaque,
	     struct probe *out)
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
  obj_of (dir);
  fill_stat (model.obj[OBJ (dir->handle)].parent, st);
  return 0;
}

error_t
layer_stat (const struct layer_obj *obj, struct ovl_stat *st)
{
  obj_of (obj);
  fill_stat (OBJ (obj->handle), st);
  return 0;
}

error_t
layer_io_open (const struct layer_obj *obj, int modes, struct layer_io *io)
{
  obj_of (obj);
  io->handle = obj->handle;
  io->modes = modes;
  return 0;
}

void
layer_io_close (struct layer_io *io)
{
  io->handle = 0;
}

error_t
layer_read (const struct layer_io *io, off_t off, size_t *len, void *buf)
{
  const struct mobj *o = &model.obj[OBJ (io->handle)];
  size_t have = off < o->nbytes ? (size_t) (o->nbytes - off) : 0;
  if (*len > have)
    *len = have;
  memcpy (buf, o->bytes + off, *len);
  return 0;
}

error_t
layer_readdir (const struct layer_io *dir,
	       error_t (*fn) (void *ctx, const struct layer_dirent *ent),
	       void *ctx)
{
  /* A copy: the caller may change the directory from FN.  */
  struct mobj d = model.obj[OBJ (dir->handle)];
  for (int i = 0; i < d.nent; i++)
    {
      struct layer_dirent ent =
	{ d.ent[i].name, strlen (d.ent[i].name), d.ent[i].obj + 1,
	  DT_UNKNOWN };
      error_t err = fn (ctx, &ent);
      if (err)
	return err;
    }
  return 0;
}

/* ---- layer.h: changing ---- */

error_t
layer_sync (const struct layer_obj *obj, bool wait)
{
  int i = OBJ (obj->handle);
  /* A sync changes nothing in the layer, but what a machine crash keeps
     differs before and after it, and it can fail.  */
  error_t err = gate ();
  (void) wait;
  obj_of (obj);
  if (err)
    return err;
  model.obj[i].data_durable = model.obj[i].attr_durable = true;
  model.obj[i].kind_volatile = false;
  for (unsigned k = 0; k < model_nlog; k++)
    {
      if (model_log[k].dir == i)
	model_log[k].dir_synced = true;
      if (model_log[k].dir2 == i)
	model_log[k].dir2_synced = true;
    }
  return 0;
}

error_t
layer_lock_exclusive (const struct layer_obj *obj)
{
  int i = OBJ (obj->handle);
  if (model.locked[i])
    return EWOULDBLOCK;
  model.locked[i] = true;
  return 0;
}

error_t
layer_mkfile (struct upper_obj *dir, uint32_t mode, struct upper_obj *out)
{
  struct mop op = op_init (MO_MKFILE);
  obj_of (&dir->o);
  /* The object exists from the moment it is logged, so the number is
     chosen first.  */
  for (op.obj = 0; model.obj[op.obj].kind != MK_FREE; op.obj++)
    ;
  op.val = mode;
  error_t err = mutate (&op);
  if (!err)
    out->o = model_handle (op.obj);
  return err;
}

error_t
layer_mkdir (struct mut *m, struct upper_obj *dir, const char *name,
	     uint32_t mode, struct upper_obj *out)
{
  struct mop op = op_init (MO_MKDIR);
  (void) m;
  op.dir = OBJ (dir->o.handle);
  op_name (op.name, name);
  for (op.obj = 0; model.obj[op.obj].kind != MK_FREE; op.obj++)
    ;
  op.val = mode;
  error_t err = mutate (&op);
  if (!err)
    out->o = model_handle (op.obj);
  return err;
}

error_t
layer_link (struct mut *m, struct upper_obj *dir, const char *name,
	    struct upper_obj *obj, enum link_mode mode)
{
  struct mop op = op_init (MO_LINK);
  (void) m;
  op.dir = OBJ (dir->o.handle);
  op.obj = OBJ (obj->o.handle);
  op_name (op.name, name);
  op.flag = mode;
  return mutate (&op);
}

error_t
layer_rename (struct mut *m, struct upper_obj *fromdir, const char *from,
	      struct upper_obj *todir, const char *to, bool excl)
{
  struct mop op = op_init (MO_RENAME);
  (void) m;
  op.dir = OBJ (fromdir->o.handle);
  op.dir2 = OBJ (todir->o.handle);
  op_name (op.name, from);
  op_name (op.name2, to);
  op.flag = excl;
  return mutate (&op);
}

static error_t
name_op (enum mop_type type, struct upper_obj *dir, const char *name)
{
  struct mop op = op_init (type);
  op.dir = OBJ (dir->o.handle);
  op_name (op.name, name);
  return mutate (&op);
}

error_t
layer_unlink (struct mut *m, struct upper_obj *dir, const char *name)
{
  (void) m;
  return name_op (MO_UNLINK, dir, name);
}

error_t
layer_rmdir (struct mut *m, struct upper_obj *dir, const char *name)
{
  (void) m;
  return name_op (MO_RMDIR, dir, name);
}

static error_t
obj_op (enum mop_type type, int obj, int val)
{
  struct mop op = op_init (type);
  op.obj = obj;
  op.val = val;
  return mutate (&op);
}

error_t
layer_set_translator (struct upper_obj *obj, const char *argz,
		      size_t argz_len)
{
  struct mop op = op_init (MO_SETTRANS);
  op.obj = OBJ (obj->o.handle);
  if (argz_len > MBYTES_MAX)
    return ENAMETOOLONG;
  memcpy (op.bytes, argz, argz_len);
  op.nbytes = argz_len;
  return mutate (&op);
}

error_t
layer_write (const struct layer_io *io, off_t off, size_t *len,
	     const void *buf)
{
  struct mop op = op_init (MO_WRITE);
  op.obj = OBJ (io->handle);
  if (off + *len > MBYTES_MAX)
    return EFBIG;
  op.val = off;
  op.nbytes = *len;
  memcpy (op.bytes, buf, *len);
  return mutate (&op);
}

error_t
layer_copy_data (const struct layer_obj *src, struct upper_obj *dst,
		 uint64_t size)
{
  (void) size;
  return obj_op (MO_COPY, OBJ (dst->o.handle), obj_of (src)->data);
}

error_t
layer_set_size (const struct layer_io *io, off_t size)
{
  (void) size;
  return obj_op (MO_SETSIZE, OBJ (io->handle), 0);
}

error_t
layer_chmod (struct upper_obj *obj, uint32_t mode)
{
  return obj_op (MO_CHMOD, OBJ (obj->o.handle), mode);
}

error_t
layer_chown (struct upper_obj *obj, uint32_t uid, uint32_t gid)
{
  (void) gid;
  return obj_op (MO_CHOWN, OBJ (obj->o.handle), uid);
}

error_t
layer_chauthor (struct upper_obj *obj, uint32_t author)
{
  (void) author;
  return obj_op (MO_TOUCH, OBJ (obj->o.handle), 0);
}

error_t
layer_utimens (struct upper_obj *obj, const struct timespec *atime,
	       const struct timespec *mtime)
{
  (void) atime, (void) mtime;
  return obj_op (MO_TOUCH, OBJ (obj->o.handle), 0);
}
