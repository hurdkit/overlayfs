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
#include <hurd/fshelp.h>
#include <limits.h>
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
static struct ino_origin origins;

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

/* Caller holds cache_lock.  */
static error_t
ino_of_locked (uint8_t layer, uint64_t real_ino, ovl_ino_t *ino)
{
  uint32_t gen;

  if (layer == OVL_UPPER && ino_origin_get (&origins, real_ino, ino, &gen))
    return 0;
  if (ino_pack (ovl_config.ino_shift, layer, real_ino, ino))
    return 0;
  return ino_intern_get (&intern, ovl_config.ino_shift, layer, real_ino, ino);
}

error_t
ino_of (uint8_t layer, uint64_t real_ino, ovl_ino_t *ino)
{
  error_t err;

  /* Only a writable overlay has origins, and only numbers too big to
     pack are interned, so the common case takes no lock.  */
  if (!(layer == OVL_UPPER && ovl_config.writable)
      && ino_pack (ovl_config.ino_shift, layer, real_ino, ino))
    return 0;
  pthread_mutex_lock (&cache_lock);
  err = ino_of_locked (layer, real_ino, ino);
  pthread_mutex_unlock (&cache_lock);
  return err;
}

void
node_origin_forget (uint64_t real_ino)
{
  pthread_mutex_lock (&cache_lock);
  ino_origin_del (&origins, real_ino);
  pthread_mutex_unlock (&cache_lock);
}

void
node_origin_check (uint64_t real_ino, uint32_t gen)
{
  ovl_ino_t ino;
  uint32_t have;

  if (!ovl_config.writable)
    return;
  pthread_mutex_lock (&cache_lock);
  if (ino_origin_get (&origins, real_ino, &ino, &have) && have != gen)
    ino_origin_del (&origins, real_ino);
  pthread_mutex_unlock (&cache_lock);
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
     and devices the way libdiskfs does.  A socket stays a plain node.
     A recorded translator wins over the device type: a MAKEDEV
     devnode (/dev/eth*) is a chrdev inode carrying a /hurd/devnode
     record, and short-circuiting it to /hurd/chrdev 0:0 loses the
     device name the master needs.  libnetfs picks the record
     callback whenever S_IPTRANS is set, so keep both bits there;
     the type bit alone means a short-circuited device with no
     record. */
  mode_t type = st->mode & S_IFMT;
  np->nn_translated = st->passive_trans ? S_IPTRANS : 0;
  if ((type == S_IFLNK || type == S_IFIFO || type == S_IFCHR
       || type == S_IFBLK) && !st->passive_trans)
    np->nn_translated |= type;
  /* A socket whose record is /hurd/ifsock gets no translator of the
     overlay's own: that one would hand out an address nobody is bound
     to.  The address is the layer's (netfs_S_ifsock_getsockaddr).  */
  if (type == S_IFSOCK && st->passive_trans)
    {
      if (np->nn->ifsock_record == 0)
	{
	  char *argz = NULL;
	  size_t len = 0;
	  bool plain = layer_get_translator (node_real (np), &argz, &len) == 0
	    && len == sizeof OVL_REC_IFSOCK
	    && memcmp (argz, OVL_REC_IFSOCK, len) == 0;
	  free (argz);
	  np->nn->ifsock_record = plain ? 1 : 2;
	}
      if (np->nn->ifsock_record == 1)
	np->nn_translated = 0;
    }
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
    {
      struct upper_obj *up = node_upper (np);
      if (!up)
	return ovl_config.writable ? EBADF : EROFS;
      if (nn->io_rw.handle == 0)
	{
	  error_t err = layer_io_open (&up->o, O_READ | O_WRITE, &nn->io_rw);
	  if (err)
	    return err;
	}
      *io = &nn->io_rw;
      return 0;
    }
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
  if (upper)
    node_origin_check (st->real_ino, st->gen);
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

  /* A node carrying a live active translator must stay in the index:
     libnetfs finds the translator through this node's transbox on
     every lookup, and an active-only install (file_set_translator
     with passive_flags=0, as /hurd/startup does for /servers/startup)
     writes no passive record to any layer, so dropping the node
     would orphan the active port and the name would revert to the
     plain underlying file.  libdiskfs gets this for free from its
     inode cache; the overlay's ephemeral nodes need the explicit
     check.  The caller holds np->lock here (netfs_nrele/nput paths),
     which covers transbox->active.  When the translator later dies
     or is gone away, fshelp clears active and the next softref
     drop (or a lookup that finds it dead) unindexes the node. */
  if (fshelp_translated (&np->transbox))
    return;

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

/* Dead-name sweep for a translated node: clear the dead active port
   so the next lookup restarts the translator from its passive record
   (the pruned case in netfs_try_dropping_softrefs above covers the
   path where this sweep never runs -- libnetfs removes only the
   translator-list entry, never transbox->active), and unindex the
   node when nothing references it, so the name resolves to a fresh
   node.  Called unlocked; takes the node lock itself.  The node is
   found through the index by identity; an unindexed node (KEY_NONE)
   needs no sweep because no lookup can reach it. */
void
node_translator_died (struct node *np)
{
  bool unindexed = false;

  node_lock (np);
  if (np->transbox.active != MACH_PORT_NULL)
    fshelp_set_active (&np->transbox, MACH_PORT_NULL, 0);
  pthread_mutex_lock (&cache_lock);
  if (np->nn->key != KEY_NONE)
    {
      struct references refs;
      refcounts_references (&np->refcounts, &refs);
      if (refs.hard == 0)
        {
          index_remove (np);
          unindexed = true;
        }
    }
  pthread_mutex_unlock (&cache_lock);
  node_unlock (np);
  if (unindexed)
    netfs_nrele_light (np);
}

/* Find the indexed node whose transbox active port is ACTIVE and sweep
   it (node_translator_died).  The index walk holds cache_lock only to
   collect candidates; nodes are swept after releasing it, because
   node_translator_died takes cache_lock itself.  A node is referenced
   under cache_lock so it cannot vanish mid-walk. */
void
node_translator_died_by_active (mach_port_t active)
{
  struct node *victims[8];
  unsigned nvictims = 0;

  pthread_mutex_lock (&cache_lock);
  for (size_t i = 0; i < nbuckets; i++)
    for (struct node *np = buckets[i]; np; np = np->nn->hash_next)
      {
        /* transbox is in struct node, not netnode; active is read
           unlocked here only as a filter -- node_translator_died
           rechecks under the node lock before clearing. */
        if (np->transbox.active == active)
          {
            if (nvictims < sizeof victims / sizeof victims[0])
              {
                netfs_nref (np);
                victims[nvictims++] = np;
              }
          }
      }
  pthread_mutex_unlock (&cache_lock);

  for (unsigned i = 0; i < nvictims; i++)
    {
      node_translator_died (victims[i]);
      node_rele (victims[i]);
    }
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

/* ---- the mutation lock ---- */

#define MUT_DEFER 8

struct mut
{
  struct node *rele[MUT_DEFER];
  char *names[MUT_DEFER];
  unsigned nrele, nnames;
};

static pthread_mutex_t mut_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mut the_mut;

struct mut *
mut_enter (struct node *held)
{
  if (held)
    node_unlock (held);
  assert_backtrace (node_locks_held == 0);
  pthread_mutex_lock (&mut_lock);
  return &the_mut;
}

void
mut_exit (struct mut *m, struct node *relock)
{
  struct mut put = *m;

  assert_backtrace (node_locks_held == 0);
  m->nrele = m->nnames = 0;
  pthread_mutex_unlock (&mut_lock);

  for (unsigned i = 0; i < put.nrele; i++)
    node_rele (put.rele[i]);
  for (unsigned i = 0; i < put.nnames; i++)
    free (put.names[i]);
  if (relock)
    node_lock (relock);
}

static void
mut_defer_rele (struct mut *m, struct node *np)
{
  assert_backtrace (m->nrele < MUT_DEFER);
  m->rele[m->nrele++] = np;
}

static void
mut_defer_free (struct mut *m, char *name)
{
  assert_backtrace (m->nnames < MUT_DEFER);
  m->names[m->nnames++] = name;
}

/* A file is nobody's ancestor.  */
static unsigned
lock_rank (struct node *np)
{
  unsigned depth = 0;
  if (!node_is_dir (np))
    return UINT_MAX;
  for (struct node *p = np->nn->parent; p; p = p->nn->parent)
    depth++;
  return depth;
}

static unsigned
mut_order (struct node *nodes[], unsigned n, struct node *order[4])
{
  unsigned rank[4], count = 0;

  assert_backtrace (n <= 4);
  for (unsigned i = 0; i < n; i++)
    {
      struct node *np = nodes[i];
      unsigned r, at;
      if (!np)
	continue;
      for (at = 0; at < count && order[at] != np; at++)
	;
      if (at < count)
	continue;
      r = lock_rank (np);
      for (at = count; at > 0 && (rank[at - 1] < r
				  || (rank[at - 1] == r
				      && order[at - 1] > np)); at--)
	{
	  order[at] = order[at - 1];
	  rank[at] = rank[at - 1];
	}
      order[at] = np;
      rank[at] = r;
      count++;
    }
  return count;
}

void
mut_lock_nodes (struct mut *m, struct node *nodes[], unsigned n)
{
  struct node *order[4];
  unsigned count = mut_order (nodes, n, order);
  unsigned wait_for = 0;

  (void) m;
  assert_backtrace (node_locks_held == 0);
  for (;;)
    {
      unsigned i;
      /* Wait only with nothing held.  */
      pthread_mutex_lock (&order[wait_for]->lock);
      for (i = 0; i < count; i++)
	if (i != wait_for && pthread_mutex_trylock (&order[i]->lock) != 0)
	  break;
      if (i == count)
	break;
      for (unsigned k = 0; k < i; k++)
	if (k != wait_for)
	  pthread_mutex_unlock (&order[k]->lock);
      pthread_mutex_unlock (&order[wait_for]->lock);
      wait_for = i;
    }
  node_locks_held = count;
}

void
mut_unlock_nodes (struct mut *m, struct node *nodes[], unsigned n)
{
  struct node *order[4];
  unsigned count = mut_order (nodes, n, order);

  (void) m;
  assert_backtrace (node_locks_held == count);
  for (unsigned i = 0; i < count; i++)
    pthread_mutex_unlock (&order[i]->lock);
  node_locks_held = 0;
}

/* ---- finding nodes without asking the layers ---- */

struct node *
node_find_child (struct mut *m, struct node *dir, const char *name,
		 bool in_upper, const struct ovl_stat *st)
{
  struct node *np;

  (void) m;
  pthread_mutex_lock (&cache_lock);
  if (in_upper)
    {
      np = find_upper (hash_upper (st->real_ino), st->real_ino);
      if (np && (np->nn->upper_gen != st->gen
		 || np->nn->ifmt != (st->mode & S_IFMT)))
	np = NULL;
    }
  else
    np = find_lower (hash_lower (dir, name), dir, name);
  if (np)
    netfs_nref (np);
  pthread_mutex_unlock (&cache_lock);
  return np;
}

error_t
node_path (struct mut *m, struct node *dir, char *buf, size_t size)
{
  size_t at = size;

  (void) m;
  if (size == 0)
    return ENAMETOOLONG;
  buf[--at] = '\0';
  for (struct node *np = dir; np->nn->parent; np = np->nn->parent)
    {
      size_t len = strlen (np->nn->name);
      bool last = buf[at] == '\0';
      if (at < len + !last)
	return ENAMETOOLONG;
      if (!last)
	buf[--at] = '/';
      at -= len;
      memcpy (buf + at, np->nn->name, len);
    }
  memmove (buf, buf + at, size - at);
  return 0;
}

bool
node_is_within (struct mut *m, struct node *dir, struct node *ancestor)
{
  (void) m;
  for (struct node *np = dir; np; np = np->nn->parent)
    if (np == ancestor)
      return true;
  return false;
}

/* ---- transitions ---- */

void
node_adopt_upper (struct mut *m, struct node *np, struct upper_obj *up,
		  const struct ovl_stat *st, bool keep_ino)
{
  struct netnode *nn = np->nn;
  bool dir = node_is_dir (np);
  struct node *old_parent = NULL;
  char *old_name = NULL;
  bool was_indexed = nn->key != KEY_NONE, now_indexed;
  ovl_ino_t ino;

  assert_backtrace (nn->state == F_LOWER || nn->state == D_LOWER);

  pthread_mutex_lock (&cache_lock);
  if (was_indexed)
    index_remove (np);
  /* Without an origin the node takes the number of its upper object,
     as a later lookup would compute it.  */
  if (!keep_ino || ino_origin_put (&origins, st->real_ino, st->gen, nn->ino))
    {
      ino_origin_del (&origins, st->real_ino);
      if (!ino_of_locked (OVL_UPPER, st->real_ino, &ino))
	nn->ino = ino;
    }
  nn->upper_ino = st->real_ino;
  nn->upper_gen = st->gen;
  if (!dir)
    {
      /* An upper file may have several names and needs no parent.  */
      old_parent = nn->parent;
      old_name = nn->name;
      nn->parent = NULL;
      nn->name = NULL;
    }
  now_indexed = !nn->detached
    && index_insert (np, KEY_UPPER, hash_upper (st->real_ino));
  pthread_mutex_unlock (&cache_lock);
  /* The index's light reference follows the node from one key to the
     other.  The caller holds a hard one, so neither call is the last.  */
  if (now_indexed && !was_indexed)
    netfs_nref_light (np);
  else if (was_indexed && !now_indexed)
    netfs_nrele_light (np);

  nn->upper = *up;
  up->o.handle = 0;
  nn->state = dir ? D_MERGED : F_UPPER;
  nn->gen++;
  layer_io_close (&nn->io_rd);
  layer_io_close (&nn->io_rw);
  nn->ifsock_record = 0;
  node_changed (np);
  node_set_stat (np, st);

  if (old_parent)
    mut_defer_rele (m, old_parent);
  if (old_name)
    mut_defer_free (m, old_name);
}

void
node_detach (struct mut *m, struct node *np)
{
  bool unindexed = false;

  (void) m;
  pthread_mutex_lock (&cache_lock);
  if (np->nn->key != KEY_NONE)
    {
      index_remove (np);
      unindexed = true;
    }
  pthread_mutex_unlock (&cache_lock);
  node_set_detached (np);
  node_changed (np);
  /* The caller holds a reference, so this is not the last one.  */
  if (unindexed)
    netfs_nrele_light (np);
}

void
node_attach (struct mut *m, struct node *np)
{
  struct netnode *nn = np->nn;

  (void) m;
  assert_backtrace (nn->state == F_UPPER && nn->detached && nn->fresh);
  pthread_mutex_lock (&cache_lock);
  if (index_insert (np, KEY_UPPER, hash_upper (nn->upper_ino)))
    netfs_nref_light (np);
  pthread_mutex_unlock (&cache_lock);
  nn->detached = false;
  nn->fresh = false;
  node_changed (np);
}

error_t
node_reparent (struct mut *m, struct node *np, struct node *newparent,
	       const char *newname)
{
  struct netnode *nn = np->nn;
  char *name = strdup (newname);

  if (!name)
    return ENOMEM;
  netfs_nref (newparent);
  pthread_mutex_lock (&cache_lock);
  mut_defer_rele (m, nn->parent);
  mut_defer_free (m, nn->name);
  nn->parent = newparent;
  nn->name = name;
  pthread_mutex_unlock (&cache_lock);
  node_changed (np);
  return 0;
}

error_t
node_new_upper (struct upper_obj *up, const struct ovl_stat *st,
		struct node **out)
{
  struct node *np = node_alloc (0);
  ovl_ino_t ino;
  error_t err;

  if (!np)
    return ENOMEM;
  /* A number that an origin still claims belonged to an object that
     was removed behind the overlay's back.  */
  node_origin_check (st->real_ino, st->gen);
  err = ino_of (OVL_UPPER, st->real_ino, &ino);
  if (err)
    {
      free (np->nn);
      free (np);
      return err;
    }
  np->nn->state = F_UPPER;
  np->nn->upper = *up;
  up->o.handle = 0;
  np->nn->upper_ino = st->real_ino;
  np->nn->upper_gen = st->gen;
  np->nn->ifmt = st->mode & S_IFMT;
  np->nn->ino = ino;
  np->nn->detached = true;
  np->nn->fresh = true;
  node_set_stat (np, st);
  *out = np;
  return 0;
}

void
node_retype (struct node *np, const struct ovl_stat *st)
{
  np->nn->ifmt = st->mode & S_IFMT;
  np->nn->ifsock_record = 0;
  layer_io_close (&np->nn->io_rd);
  layer_io_close (&np->nn->io_rw);
  node_changed (np);
  node_set_stat (np, st);
}
