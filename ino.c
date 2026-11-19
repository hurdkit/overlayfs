/* ino.c - Inode number packing and the intern table.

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

#include "ino.h"

#include <stdlib.h>

unsigned
ino_shift_for (unsigned nlower)
{
  unsigned shift = 1;
  while ((1u << shift) < nlower + 2)
    shift++;
  return shift;
}

bool
ino_pack (unsigned shift, uint8_t layer, uint64_t real_ino, ovl_ino_t *ino)
{
  if (real_ino >> (64 - shift) != 0)
    return false;
  ino->v = (real_ino << shift) | layer;
  return true;
}

struct ino_intern_ent
{
  uint64_t real_ino;
  uint32_t id;                /* 0: free slot */
  uint8_t layer;
};

static struct ino_intern_ent *
intern_slot (struct ino_intern_ent *slots, size_t nslots, uint8_t layer,
	     uint64_t real_ino)
{
  size_t mask = nslots - 1;
  uint64_t h = real_ino * 0x9e3779b97f4a7c15ull;
  for (size_t i = (h >> 32) & mask;; i = (i + 1) & mask)
    if (slots[i].id == 0
	|| (slots[i].real_ino == real_ino && slots[i].layer == layer))
      return &slots[i];
}

static error_t
intern_grow (struct ino_intern *t)
{
  size_t nslots = t->nslots ? t->nslots * 2 : 256;
  struct ino_intern_ent *slots = calloc (nslots, sizeof *slots);
  if (!slots)
    return ENOMEM;
  for (size_t i = 0; i < t->nslots; i++)
    if (t->slots[i].id != 0)
      *intern_slot (slots, nslots, t->slots[i].layer, t->slots[i].real_ino)
	= t->slots[i];
  free (t->slots);
  t->slots = slots;
  t->nslots = nslots;
  return 0;
}

error_t
ino_intern_get (struct ino_intern *t, unsigned shift, uint8_t layer,
		uint64_t real_ino, ovl_ino_t *ino)
{
  uint64_t tag = (1u << shift) - 1;

  if (t->nslots != 0)
    {
      struct ino_intern_ent *e
	= intern_slot (t->slots, t->nslots, layer, real_ino);
      if (e->id != 0)
	{
	  ino->v = ((uint64_t) e->id << shift) | tag;
	  return 0;
	}
    }
  if (t->count == INO_INTERN_MAX)
    return EOVERFLOW;
  if (t->count >= t->nslots / 2)
    {
      error_t err = intern_grow (t);
      if (err)
	return err;
    }
  struct ino_intern_ent *e
    = intern_slot (t->slots, t->nslots, layer, real_ino);
  e->real_ino = real_ino;
  e->layer = layer;
  e->id = ++t->count;
  ino->v = ((uint64_t) e->id << shift) | tag;
  return 0;
}

/* ---- the origin map ---- */

struct ino_origin_ent
{
  struct ino_origin_ent *next;
  uint64_t real_ino;
  ovl_ino_t ino;
  uint32_t gen;
};

static size_t
origin_bucket (const struct ino_origin *t, uint64_t real_ino)
{
  return (real_ino * 0x9e3779b97f4a7c15ull >> 32) & (t->nbuckets - 1);
}

static struct ino_origin_ent **
origin_find (const struct ino_origin *t, uint64_t real_ino)
{
  struct ino_origin_ent **link = &t->buckets[origin_bucket (t, real_ino)];
  while (*link && (*link)->real_ino != real_ino)
    link = &(*link)->next;
  return link;
}

bool
ino_origin_get (const struct ino_origin *t, uint64_t real_ino,
		ovl_ino_t *ino, uint32_t *gen)
{
  if (t->count == 0)
    return false;
  struct ino_origin_ent *e = *origin_find (t, real_ino);
  if (!e)
    return false;
  *ino = e->ino;
  *gen = e->gen;
  return true;
}

void
ino_origin_del (struct ino_origin *t, uint64_t real_ino)
{
  if (t->count == 0)
    return;
  struct ino_origin_ent **link = origin_find (t, real_ino), *e = *link;
  if (!e)
    return;
  *link = e->next;
  free (e);
  t->count--;
}

error_t
ino_origin_put (struct ino_origin *t, uint64_t real_ino, uint32_t gen,
		ovl_ino_t ino)
{
  struct ino_origin_ent *e;

  ino_origin_del (t, real_ino);
  if (t->count >= t->nbuckets)
    {
      size_t n = t->nbuckets ? t->nbuckets * 2 : 64;
      struct ino_origin_ent **b = calloc (n, sizeof *b);
      struct ino_origin old = *t;
      if (!b)
	return ENOMEM;
      t->buckets = b;
      t->nbuckets = n;
      for (size_t i = 0; i < old.nbuckets; i++)
	for (struct ino_origin_ent *next; (e = old.buckets[i]); )
	  {
	    next = e->next;
	    old.buckets[i] = next;
	    e->next = b[origin_bucket (t, e->real_ino)];
	    b[origin_bucket (t, e->real_ino)] = e;
	  }
      free (old.buckets);
    }
  if (!(e = malloc (sizeof *e)))
    return ENOMEM;
  e->real_ino = real_ino;
  e->gen = gen;
  e->ino = ino;
  e->next = t->buckets[origin_bucket (t, real_ino)];
  t->buckets[origin_bucket (t, real_ino)] = e;
  t->count++;
  return 0;
}
