/* layer_model.h - An in-memory layer for the host crash matrix.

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

/* layer_model.c implements layer.h with the semantics measured on the
   Hurd's ext2fs and tmpfs in an x86_64 guest, by sending each RPC to a
   scratch directory of each:

     link, excl           EEXIST over any existing name
     link, replace        swaps out a file or a whiteout; EISDIR on a
			  directory
     rename               a non-directory replaces a non-directory or a
			  whiteout; a directory replaces only an empty
			  directory, ENOTDIR over a whiteout or a file,
			  ENOTEMPTY over a directory with entries; a
			  non-directory over a directory is EISDIR; excl is
			  EEXIST over anything
     unnamed file         keeps the mode it was made with; gone when the
			  translator dies

   and with the two crash models of txn.h.  A handle is an object index
   plus one.  The whole model is one struct with no pointers, so a
   state is saved and restored by assignment.  */

#ifndef OVL_LAYER_MODEL_H
#define OVL_LAYER_MODEL_H

#include "../layer.h"

#include <setjmp.h>

#define MOBJ_MAX 56
#define MENT_MAX 8
#define MNAME_MAX 28
#define MBYTES_MAX 120
#define MLOG_MAX 96

enum mkind { MK_FREE, MK_FILE, MK_DIR, MK_WHITEOUT, MK_SYMLINK };

struct mobj
{
  enum mkind kind;
  uint8_t layer;
  /* What a file holds, as a tag: equal tags mean equal bytes.  -1 is
     data a machine crash left undefined.  */
  int data;
  int mode, uid;
  bool data_durable, attr_durable;
  /* Set by set_translator and not yet synced: a machine crash leaves
     the plain file the object was made as.  */
  bool kind_volatile;
  int nlink;
  /* Of a directory: the object its ".." names.  A rename between two
     directories sets it together with the new name, so a crash that
     keeps only the new name leaves it at the new parent.  */
  int parent;
  int nent;
  struct { char name[MNAME_MAX]; int obj; } ent[MENT_MAX];
  int nbytes;                 /* real bytes, for the guard record */
  char bytes[MBYTES_MAX];
};

enum mop_type
{
  MO_LINK, MO_RENAME, MO_UNLINK, MO_RMDIR, MO_MKDIR, MO_MKFILE, MO_SETTRANS,
  MO_WRITE, MO_COPY, MO_SETSIZE, MO_CHMOD, MO_CHOWN, MO_TOUCH,
};

/* One layer mutation, complete enough to apply again.  */
struct mop
{
  enum mop_type type;
  int dir, obj, dir2;
  char name[MNAME_MAX], name2[MNAME_MAX];
  int flag, val;
  int nbytes;
  char bytes[MBYTES_MAX];
  /* A name change survives a machine crash once its directory was
     synced after it; of a rename, the part in each directory.  */
  bool dir_synced, dir2_synced;
};

struct model
{
  struct mobj obj[MOBJ_MAX];
  int root[4];                /* object of each layer's root */
  int work;                   /* the --workdir directory, in layer 0 */
  bool locked[MOBJ_MAX];
};

extern struct model model;

/* Set when a directory that has two names was removed with dir_rmdir by
   the name its ".." does not belong to: a call the overlay must never
   make.  The other case, the name its ".." belongs to, takes that name
   away here and no more; a real filesystem frees the directory and
   leaves the other name dangling, and no RPC lets the overlay tell
   that state from a directory with one name.  */
extern bool model_upper_died;

/* The log of mutations since model_log_reset, for model M2.  */
extern struct mop model_log[MLOG_MAX];
extern unsigned model_nlog;

/* Fault injection: at the AT-th mutation or sync after model_arm,
   MF_CRASH jumps to model_crash_jmp, MF_FAIL makes that one call return
   EIO, and MF_FAIL_FROM makes it and every later one return EIO.  */
enum model_fault { MF_NONE, MF_CRASH, MF_FAIL, MF_FAIL_FROM };
extern jmp_buf model_crash_jmp;
void model_arm (enum model_fault mode, unsigned at);
unsigned model_mutations (void);        /* and syncs, since model_arm */

/* An empty model with layers 0..NLOWER, each an empty root, and a work
   directory beside the upper root.  */
void model_reset (unsigned nlower);

/* Make PATH in LAYER.  KIND: 'f' file with data TAG, 'd' directory,
   'w' whiteout.  The parent must exist.  Returns the object.  */
int model_add (unsigned layer, const char *path, char kind, int tag);
/* The object at PATH in LAYER, or -1.  */
int model_find (unsigned layer, const char *path);
struct layer_obj model_handle (int obj);

/* Mark everything durable, forget the log and the locks.  */
void model_settle (void);

/* The translator died: files with no name are gone, locks released.  */
void model_translator_died (void);

/* The machine died.  Rebuild from BASE the state in which the logged
   name changes whose bit is set in DROP (bit i is the i-th change that
   was not durable) never happened, give undefined data and attributes
   to whatever was not synced, and drop the files with no name.
   Returns the number of changes that were not durable.

   A rename between two directories is modelled both ways a filesystem
   may write it.  With model_torn_renames it is two changes, the name
   leaving one directory and entering the other, each durable once its
   own directory was synced; with one of them lost the object has both
   names or neither (ext2fs writes each directory on its own).  Without,
   it is one change, whole or missing, and durable once both
   directories were synced (a filesystem with a journal).  */
extern bool model_torn_renames;
unsigned model_machine_died (const struct model *base, uint32_t drop);

#endif /* OVL_LAYER_MODEL_H */
