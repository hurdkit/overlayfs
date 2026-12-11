/* merge.c - The merge rules: one name across layers, and listings.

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

#include "merge.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

bool
merge_name_reserved (const char *name, size_t len)
{
  return len == sizeof OVL_OPAQUE_NAME - 1
    && memcmp (name, OVL_OPAQUE_NAME, len) == 0;
}

const char *
merge_wh_target (const char *name, size_t len, size_t *tlen)
{
  /* ".wh." is four bytes; the target must be non-empty, and the
     opaque marker (".wh..wh..opq", whose target would be
     ".wh..opq") is claimed by merge_name_reserved, not here.  */
  if (len <= 4 || memcmp (name, ".wh.", 4) != 0
      || merge_name_reserved (name, len))
    return NULL;
  *tlen = len - 4;
  return name + 4;
}

void
merge_init (struct merge *m)
{
  m->kind = V_NEGATIVE;
  m->err = 0;
  m->ndirs = 0;
  m->done = false;
  memset (&m->top, 0, sizeof m->top);
}

static bool
probe_has_obj (const struct probe *p)
{
  return p->kind == PR_NONDIR || p->kind == PR_DIR
    || p->kind == PR_DIR_OPAQUE;
}

static void
merge_fail (struct merge *m, error_t err)
{
  merge_release (m);
  m->kind = V_ERROR;
  m->err = err;
}

bool
merge_feed (struct merge *m, struct probe *p)
{
  bool in_dir = m->kind == V_DIR;

  if (m->done)
    {
      if (probe_has_obj (p))
	layer_put (&p->obj);
      return false;
    }

  switch (p->kind)
    {
    case PR_ABSENT:
      return true;

    case PR_WHITEOUT:
      break;

    case PR_NONDIR:
      if (in_dir)
	layer_put (&p->obj);
      else
	{
	  m->kind = V_NONDIR;
	  m->top = *p;
	}
      break;

    case PR_DIR:
    case PR_DIR_OPAQUE:
      if (m->ndirs == OVL_MAX_LOWER + 1)
	{
	  layer_put (&p->obj);
	  merge_fail (m, EIO);
	  break;
	}
      if (!in_dir)
	{
	  m->kind = V_DIR;
	  m->top.kind = p->kind;
	  m->top.st = p->st;
	}
      m->dirs[m->ndirs++] = p->obj;
      if (p->kind == PR_DIR)
	return true;
      break;

    case PR_ERROR:
      merge_fail (m, p->err);
      break;
    }

  m->done = true;
  return false;
}

void
merge_release (struct merge *m)
{
  if (m->kind == V_NONDIR)
    layer_put (&m->top.obj);
  for (unsigned i = 0; i < m->ndirs; i++)
    layer_put (&m->dirs[i]);
  m->ndirs = 0;
  m->kind = V_NEGATIVE;
}

/* ---- Directory snapshots ---- */

size_t dirsnap_budget_bytes = 256u << 20;
static atomic_size_t dirsnap_charged;

/* Name storage grows from NAME_CHUNK_MIN, doubling, so that a small
   snapshot is charged about what it uses.  */
#define NAME_CHUNK_MIN 256u
#define NAME_CHUNK_MAX (64u << 10)

uint64_t dirsnap_hash_seed;

struct name_chunk
{
  struct name_chunk *next;
  size_t size, used;
  char bytes[];
};

struct dirsnap
{
  struct dirsnap_ent *ents;
  size_t count, cap;
  uint32_t *slots;            /* open addressing; entry index + 1, 0 free */
  size_t nslots;              /* a power of two, more than twice COUNT */
  struct name_chunk *names;
  size_t charged;
  bool sealed;
};

static bool
charge (struct dirsnap *snap, size_t bytes)
{
  size_t now = atomic_fetch_add (&dirsnap_charged, bytes) + bytes;
  if (now > dirsnap_budget_bytes || now < bytes)
    {
      atomic_fetch_sub (&dirsnap_charged, bytes);
      return false;
    }
  snap->charged += bytes;
  return true;
}

static void
uncharge (struct dirsnap *snap, size_t bytes)
{
  atomic_fetch_sub (&dirsnap_charged, bytes);
  snap->charged -= bytes;
}

size_t
dirsnap_charged_bytes (void)
{
  return atomic_load (&dirsnap_charged);
}

error_t
dirsnap_new (struct dirsnap **out)
{
  struct dirsnap *snap = calloc (1, sizeof *snap);
  if (!snap)
    return ENOMEM;
  *out = snap;
  return 0;
}

void
dirsnap_free (struct dirsnap *snap)
{
  if (!snap)
    return;
  while (snap->names)
    {
      struct name_chunk *next = snap->names->next;
      free (snap->names);
      snap->names = next;
    }
  free (snap->ents);
  free (snap->slots);
  uncharge (snap, snap->charged);
  free (snap);
}

/* Keyed by dirsnap_hash_seed: a layer that could predict the slot of a
   name could make every insert walk the whole table.  */
static uint32_t
name_hash (const char *name, size_t len)
{
  uint64_t h = dirsnap_hash_seed ^ 0x9e3779b97f4a7c15ull;
  for (size_t i = 0; i < len; i++)
    {
      h = (h ^ (unsigned char) name[i]) * 0xff51afd7ed558ccdull;
      h ^= h >> 29;
    }
  h *= 0xc4ceb9fe1a85ec53ull;
  return h >> 32;
}

/* The slot that holds NAME, or the free slot where it would go.  */
static uint32_t *
find_slot (const struct dirsnap *snap, const char *name, size_t len)
{
  size_t mask = snap->nslots - 1;
  for (size_t i = name_hash (name, len) & mask;; i = (i + 1) & mask)
    {
      uint32_t *slot = &snap->slots[i];
      if (*slot == 0)
	return slot;
      const struct dirsnap_ent *e = &snap->ents[*slot - 1];
      if (e->namlen == len && memcmp (e->name, name, len) == 0)
	return slot;
    }
}

bool
dirsnap_has (const struct dirsnap *snap, const struct layer_dirent *ent)
{
  return snap->nslots != 0 && *find_slot (snap, ent->name, ent->namlen) != 0;
}

static error_t
grow (struct dirsnap *snap)
{
  size_t cap = snap->cap ? snap->cap * 2 : 8;
  size_t nslots = cap * 4;
  size_t bytes = cap * sizeof *snap->ents + nslots * sizeof *snap->slots;
  size_t old = snap->cap * sizeof *snap->ents
    + snap->nslots * sizeof *snap->slots;

  if (cap > UINT32_MAX / 8 || !charge (snap, bytes))
    return ENOMEM;
  struct dirsnap_ent *ents = realloc (snap->ents, cap * sizeof *ents);
  uint32_t *slots = calloc (nslots, sizeof *slots);
  if (ents)
    snap->ents = ents;
  if (!ents || !slots)
    {
      free (slots);
      uncharge (snap, bytes);
      return ENOMEM;
    }
  free (snap->slots);
  snap->slots = slots;
  snap->nslots = nslots;
  snap->cap = cap;
  uncharge (snap, old);
  for (size_t i = 0; i < snap->count; i++)
    *find_slot (snap, snap->ents[i].name, snap->ents[i].namlen) = i + 1;
  return 0;
}

static char *
store_name (struct dirsnap *snap, const char *name, size_t len)
{
  struct name_chunk *c = snap->names;
  if (!c || c->size - c->used < len + 1)
    {
      size_t size = c ? c->size * 2 : NAME_CHUNK_MIN;
      if (size > NAME_CHUNK_MAX)
	size = NAME_CHUNK_MAX;
      if (size < len + 1)
	size = len + 1;
      if (!charge (snap, sizeof *c + size))
	return NULL;
      c = malloc (sizeof *c + size);
      if (!c)
	{
	  uncharge (snap, sizeof *c + size);
	  return NULL;
	}
      c->next = snap->names;
      c->size = size;
      c->used = 0;
      snap->names = c;
    }
  char *p = c->bytes + c->used;
  memcpy (p, name, len);
  p[len] = '\0';
  c->used += len + 1;
  return p;
}

error_t
dirsnap_add (struct dirsnap *snap, uint8_t layer,
	     const struct layer_dirent *ent, bool is_whiteout,
	     uint8_t d_type)
{
  if (merge_name_reserved (ent->name, ent->namlen))
    return 0;
  if (snap->count == snap->cap)
    {
      error_t err = grow (snap);
      if (err)
	return err;
    }
  uint32_t *slot = find_slot (snap, ent->name, ent->namlen);
  if (*slot != 0)
    return 0;

  char *name = store_name (snap, ent->name, ent->namlen);
  if (!name)
    return ENOMEM;
  snap->ents[snap->count] = (struct dirsnap_ent)
    {
      .real_ino = ent->real_ino,
      .name = name,
      .layer = layer,
      .d_type = d_type,
      .namlen = ent->namlen,
      .whiteout = is_whiteout,
    };
  *slot = ++snap->count;
  return 0;
}

void
dirsnap_seal (struct dirsnap *snap)
{
  size_t kept = 0;
  for (size_t i = 0; i < snap->count; i++)
    if (!snap->ents[i].whiteout)
      snap->ents[kept++] = snap->ents[i];
  snap->count = kept;

  uncharge (snap, snap->nslots * sizeof *snap->slots);
  free (snap->slots);
  snap->slots = NULL;
  snap->nslots = 0;
  snap->sealed = true;
}

size_t
dirsnap_count (const struct dirsnap *snap)
{
  return snap->count;
}

const struct dirsnap_ent *
dirsnap_at (const struct dirsnap *snap, size_t index)
{
  return index < snap->count ? &snap->ents[index] : NULL;
}
