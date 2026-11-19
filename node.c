/* node.c - The node cache, inode numbers, and node lifetime.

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

#include "node.h"
#include "ino.h"

#include <assert-backtrace.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct ovl_config ovl_config;

/* Leaf lock: the index, the intern table, the retain ring.  */
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

static struct node **buckets;
static size_t nbuckets;         /* 0 or a power of two */
static size_t nhashed;

static struct ino_intern intern;

static struct node *ring[NODE_RETAIN];
static unsigned ring_next;

/* Mixed into the name hash, so that a layer cannot choose names that
   share a chain.  Set once before the server loop.  */
uint64_t node_hash_seed;

/* ---- lock rank ---- */

static __thread unsigned node_locks_held;

void
node_lock (struct node *np)
{
  assert_backtrace (node_locks_held == 0);
  pthread_mutex_lock (&np->lock);
  node_locks_held = 1;
}

void
node_unlock (struct node *np)
{
  assert_backtrace (node_locks_held == 1);
  node_locks_held = 0;
  pthread_mutex_unlock (&np->lock);
}

void
node_lock_adopt (void)
{
  assert_backtrace (node_locks_held == 0);
  node_locks_held = 1;
}

void
node_lock_disown (void)
{
  assert_backtrace (node_locks_held == 1);
  node_locks_held = 0;
}

void
node_rele (struct node *np)
{
  assert_backtrace (node_locks_held == 0);
  netfs_nrele (np);
}

/* ---- accessors ---- */

static bool
state_has_upper (enum node_state state)
{
  return state == F_UPPER || state == D_MERGED || state == D_UPPER;
}

struct upper_obj *
node_upper (struct node *np)
{
  return state_has_upper (np->nn->state) ? &np->nn->upper : NULL;
}

const struct layer_obj *
node_real (struct node *np)
{
  struct upper_obj *up = node_upper (np);
  return up ? &up->o : &np->nn->lowers[0];
}

unsigned
node_nlayers (struct node *dir)
{
  return dir->nn->nlower + (node_upper (dir) ? 1 : 0);
}

const struct layer_obj *
node_layer_dir (struct node *dir, unsigned i)
{
  struct upper_obj *up = node_upper (dir);
  if (!up)
    return &dir->nn->lowers[i];
  return i == 0 ? &up->o : &dir->nn->lowers[i - 1];
}

/* ---- inode numbers ---- */

error_t
ino_of (uint8_t layer, uint64_t real_ino, ovl_ino_t *ino)
{
  error_t err;

  if (ino_pack (ovl_config.ino_shift, layer, real_ino, ino))
    return 0;
  pthread_mutex_lock (&cache_lock);
  err = ino_intern_get (&intern, ovl_config.ino_shift, layer, real_ino, ino);
  pthread_mutex_unlock (&cache_lock);
  return err;
}

/* ---- stat ---- */

void
node_set_stat (struct node *np, const struct ovl_stat *st)
{
  struct stat *s = &np->nn_stat;

  memset (s, 0, sizeof *s);
  s->st_fstype = FSTYPE_MISC;
  s->st_fsid = getpid ();
  s->st_ino = np->nn->ino.v;
  s->st_gen = st->gen;
  s->st_rdev = st->rdev;
  s->st_mode = st->mode | (st->passive_trans ? S_IPTRANS : 0);
  /* A directory merged from several layers has no link count that
     means anything; Linux reports 1 too.  */
  s->st_nlink = node_is_dir (np) && node_nlayers (np) > 1 ? 1 : st->nlink;
  s->st_uid = st->uid;
  s->st_gid = st->gid;
  s->st_author = st->author;
  s->st_size = st->size;
  s->st_atim.tv_sec = st->atime_s;
  s->st_atim.tv_nsec = st->atime_ns;
  s->st_mtim.tv_sec = st->mtime_s;
  s->st_mtim.tv_nsec = st->mtime_ns;
  s->st_ctim.tv_sec = st->ctime_s;
  s->st_ctim.tv_nsec = st->ctime_ns;
  s->st_blksize = st->blksize;
  s->st_blocks = st->blocks;
  s->st_flags = st->flags;

  /* What libnetfs acts on by itself: it follows a symlink, starts the
     passive translator the layer recorded, and short-circuits fifos
     and devices the way libdiskfs does.  A socket stays a plain node.  */
  mode_t type = st->mode & S_IFMT;
  np->nn_translated = st->passive_trans ? S_IPTRANS : 0;
  if (type == S_IFLNK || type == S_IFIFO || type == S_IFCHR
      || type == S_IFBLK)
    np->nn_translated |= type;
}

static atomic_uint_fast64_t change_seq = 1;

uint64_t
node_change_seq (void)
{
  return atomic_load (&change_seq);
}

void
node_changed (struct node *np)
{
  np->nn->stat_seq = atomic_fetch_add (&change_seq, 1) + 1;
}

error_t
node_apply_probe_stat (struct node *np, const struct ovl_stat *st,
		       uint64_t seq)
{
  if (np->nn->stat_seq >= seq || (st->mode & S_IFMT) != np->nn->ifmt)
    return node_refresh_stat (np);
  node_set_stat (np, st);
  return 0;
}

void
node_set_detached (struct node *np)
{
  np->nn->detached = true;
}

void
node_drop_stale (struct node *stale)
{
  if (!stale)
    return;
  node_lock (stale);
  node_set_detached (stale);
  node_unlock (stale);
  netfs_nrele_light (stale);
}

error_t
node_refresh_stat (struct node *np)
{
  struct ovl_stat st;
  error_t err = layer_stat (node_real (np), &st);
  if (err)
    return err;
  /* The object behind a node never changes type; a layer that says
     otherwise was changed underneath.  */
  if ((st.mode & S_IFMT) != np->nn->ifmt)
    return ESTALE;
  node_set_stat (np, &st);
  return 0;
}

error_t
node_io (struct node *np, int modes, const struct layer_io **io)
{
  struct netnode *nn = np->nn;

  if (modes & O_WRITE)
    return EROFS;
  if (nn->io_rd.handle == 0)
    {
      error_t err = layer_io_open (node_real (np), O_READ, &nn->io_rd);
      if (err)
	return err;
    }
  *io = &nn->io_rd;
  return 0;
}

/* ---- the index ---- */

static uint32_t
mix64 (uint64_t x)
{
  x *= 0x9e3779b97f4a7c15ull;
  return x >> 32;
}

static uint32_t
hash_upper (uint64_t upper_ino)
{
  return mix64 (upper_ino);
}

static uint32_t
hash_lower (struct node *parent, const char *name)
{
  uint32_t h = mix64 ((uintptr_t) parent ^ node_hash_seed);
  for (; *name; name++)
    h = (h ^ (unsigned char) *name) * 16777619u;
  return h;
}

static struct node *
find_upper (uint32_t hash, uint64_t upper_ino)
{
  if (nbuckets == 0)
    return NULL;
  for (struct node *np = buckets[hash & (nbuckets - 1)]; np;
       np = np->nn->hash_next)
    if (np->nn->key == KEY_UPPER && np->nn->upper_ino == upper_ino)
      return np;
  return NULL;
}

static struct node *
find_lower (uint32_t hash, struct node *parent, const char *name)
{
  if (nbuckets == 0)
    return NULL;
  for (struct node *np = buckets[hash & (nbuckets - 1)]; np;
       np = np->nn->hash_next)
    if (np->nn->key == KEY_LOWER && np->nn->parent == parent
	&& strcmp (np->nn->name, name) == 0)
      return np;
  return NULL;
}

static void
grow_index (void)
{
  size_t n = nbuckets ? nbuckets * 2 : 1024;
  struct node **b = calloc (n, sizeof *b);
  if (!b)
    return;                     /* Longer chains, same answers.  */
  for (size_t i = 0; i < nbuckets; i++)
    for (struct node *np = buckets[i], *next; np; np = next)
      {
	next = np->nn->hash_next;
	np->nn->hash_next = b[np->nn->hash & (n - 1)];
	b[np->nn->hash & (n - 1)] = np;
      }
  free (buckets);
  buckets = b;
  nbuckets = n;
}

/* Returns false only if there is no table at all.  */
static bool
index_insert (struct node *np, enum key_kind key, uint32_t hash)
{
  if (nhashed >= nbuckets)
    grow_index ();
  if (nbuckets == 0)
    return false;
  np->nn->key = key;
  np->nn->hash = hash;
  np->nn->hash_next = buckets[hash & (nbuckets - 1)];
  buckets[hash & (nbuckets - 1)] = np;
  nhashed++;
  return true;
}

static void
index_remove (struct node *np)
{
  struct node **link = &buckets[np->nn->hash & (nbuckets - 1)];
  while (*link != np)
    link = &(*link)->nn->hash_next;
  *link = np->nn->hash_next;
  np->nn->key = KEY_NONE;
  nhashed--;
}

/* ---- making nodes ---- */

static struct node *
node_alloc (unsigned nlower)
{
  struct netnode *nn = calloc (1, sizeof *nn + nlower * sizeof nn->lowers[0]);
  if (!nn)
    return NULL;
  struct node *np = netfs_make_node (nn);
  if (!np)
    free (nn);
  return np;
}

/* Move the directory layers of a V_DIR merge, or of the root, into NP.  */
static void
adopt_dirs (struct node *np, struct layer_obj *dirs, unsigned n)
{
  struct netnode *nn = np->nn;
  bool upper = ovl_config.have_upper && dirs[0].layer == OVL_UPPER;

  nn->state = !upper ? D_LOWER : n > 1 ? D_MERGED : D_UPPER;
  if (upper)
    nn->upper.o = dirs[0];
  nn->nlower = upper ? n - 1 : n;
  memcpy (nn->lowers, dirs + (upper ? 1 : 0), nn->nlower * sizeof *dirs);
}

error_t
node_make_root (struct layer_obj *layers, unsigned n,
		const struct ovl_stat *st, struct node **root)
{
  struct node *np = node_alloc (n);
  if (!np)
    return ENOMEM;
  error_t err = ino_of (layers[0].layer, st->real_ino, &np->nn->ino);
  assert_backtrace (!err);
  adopt_dirs (np, layers, n);
  np->nn->ifmt = S_IFDIR;
  node_set_stat (np, st);
  *root = np;
  return 0;
}

error_t
node_get (struct node *dir, const char *name, struct merge *m,
	  struct node **out, struct node **stale)
{
  const struct ovl_stat *st = &m->top.st;
  bool is_dir = m->kind == V_DIR;
  uint8_t top_layer = is_dir ? m->dirs[0].layer : m->top.obj.layer;
  bool upper = ovl_config.have_upper && top_layer == OVL_UPPER;
  bool has_parent = is_dir || !upper;
  uint32_t ifmt = st->mode & S_IFMT;
  uint32_t hash = upper ? hash_upper (st->real_ino) : hash_lower (dir, name);
  char *name_copy = NULL;
  struct node *np;
  ovl_ino_t ino;
  error_t err;

  *stale = NULL;
  err = ino_of (top_layer, st->real_ino, &ino);
  if (!err && has_parent && !(name_copy = strdup (name)))
    err = ENOMEM;
  if (err)
    {
      merge_release (m);
      return err;
    }

  pthread_mutex_lock (&cache_lock);
  np = upper ? find_upper (hash, st->real_ino) : find_lower (hash, dir, name);
  if (np && (np->nn->ifmt != ifmt || np->nn->ino.v != ino.v
	     || (upper && np->nn->upper_gen != st->gen)))
    {
      /* The layers show another object under this key than the node
	 was made for: a layer was changed underneath.  The old node
	 keeps serving whoever holds it and leaves the index.  */
      index_remove (np);
      *stale = np;
      np = NULL;
    }

  if (np)
    {
      if (upper && is_dir && (np->nn->parent != dir
			      || strcmp (np->nn->name, name) != 0))
	err = EIO;
      else
	netfs_nref (np);
    }
  else if (!(np = node_alloc (is_dir ? m->ndirs : upper ? 0 : 1)))
    err = ENOMEM;
  else
    {
      struct netnode *nn = np->nn;

      if (is_dir)
	adopt_dirs (np, m->dirs, m->ndirs);
      else if (upper)
	{
	  nn->state = F_UPPER;
	  nn->upper.o = m->top.obj;
	}
      else
	{
	  nn->state = F_LOWER;
	  nn->nlower = 1;
	  nn->lowers[0] = m->top.obj;
	}
      /* The node owns the objects now.  */
      m->ndirs = 0;
      m->kind = V_NEGATIVE;

      nn->ino = ino;
      nn->ifmt = ifmt;
      if (upper)
	{
	  nn->upper_ino = st->real_ino;
	  nn->upper_gen = st->gen;
	}
      if (has_parent)
	{
	  netfs_nref (dir);
	  nn->parent = dir;
	  nn->name = name_copy;
	  name_copy = NULL;
	}
      /* The index holds a light reference, which
	 netfs_try_dropping_softrefs gives back.  */
      if (index_insert (np, upper ? KEY_UPPER : KEY_LOWER, hash))
	netfs_nref_light (np);
    }
  pthread_mutex_unlock (&cache_lock);

  free (name_copy);
  merge_release (m);
  if (!err)
    *out = np;
  return err;
}

void
node_retain (struct node *np)
{
  struct node *evicted;

  if (!node_is_dir (np) || np == netfs_root_node)
    return;
  pthread_mutex_lock (&cache_lock);
  if (np->nn->retained)
    {
      pthread_mutex_unlock (&cache_lock);
      return;
    }
  netfs_nref (np);
  np->nn->retained = true;
  evicted = ring[ring_next];
  ring[ring_next] = np;
  ring_next = (ring_next + 1) % NODE_RETAIN;
  if (evicted)
    evicted->nn->retained = false;
  pthread_mutex_unlock (&cache_lock);

  if (evicted)
    node_rele (evicted);
}

/* ---- lifetime (libnetfs callbacks) ---- */

void
netfs_try_dropping_softrefs (struct node *np)
{
  bool dropped = false;

  pthread_mutex_lock (&cache_lock);
  if (np->nn->key != KEY_NONE)
    {
      /* A lookup may have taken a reference through the index since
	 the count reached zero.  */
      struct references refs;
      refcounts_references (&np->refcounts, &refs);
      if (refs.hard == 0)
	{
	  index_remove (np);
	  dropped = true;
	}
    }
  pthread_mutex_unlock (&cache_lock);

  /* Not the last reference: the caller in libnetfs holds one.  */
  if (dropped)
    netfs_nrele_light (np);
}

/* Dropping a node drops its parent, which may drop the grandparent.
   The chain is walked in a loop, because a layer decides how deep a
   tree is and the stack must not.  */
static __thread bool dropping_chain;
static __thread struct node *drop_next;

void
netfs_node_norefs (struct node *np)
{
  struct netnode *nn = np->nn;
  struct node *parent = nn->parent;

  assert_backtrace (nn->key == KEY_NONE);
  pthread_mutex_unlock (&np->lock);

  if (state_has_upper (nn->state))
    layer_put (&nn->upper.o);
  for (unsigned i = 0; i < nn->nlower; i++)
    layer_put (&nn->lowers[i]);
  layer_io_close (&nn->io_rd);
  layer_io_close (&nn->io_rw);
  if (MACH_PORT_VALID (np->sockaddr))
    mach_port_deallocate (mach_task_self (), np->sockaddr);
  free (nn->name);
  free (nn);
  free (np);

  if (!parent)
    return;
  if (dropping_chain)
    {
      drop_next = parent;
      return;
    }
  dropping_chain = true;
  while (parent)
    {
      drop_next = NULL;
      netfs_nrele (parent);
      parent = drop_next;
    }
  dropping_chain = false;
}
