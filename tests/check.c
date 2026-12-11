/* check.c - Host tests of the pure modules: merge.c, wire.c, ino.c.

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

#include "../ino.h"
#include "../merge.h"
#include "../quota.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond, ...)						\
  do									\
    if (!(cond))							\
      {									\
	failures++;							\
	fprintf (stderr, "FAIL %s:%d: ", __FILE__, __LINE__);		\
	fprintf (stderr, __VA_ARGS__);					\
	fputc ('\n', stderr);						\
      }									\
  while (0)

/* The layer boundary of the test: objects are counted, so a leak or a
   double release in merge.c shows as a wrong count.  */
static int live_objs;

void
layer_put (struct layer_obj *obj)
{
  CHECK (obj->handle != 0, "release of an empty object");
  live_objs--;
  obj->handle = 0;
}

static struct probe
probe (enum probe_kind kind, uint8_t layer)
{
  struct probe p = { .kind = kind };
  if (kind == PR_ERROR)
    p.err = EIO;
  if (kind == PR_NONDIR || kind == PR_DIR || kind == PR_DIR_OPAQUE)
    {
      p.obj.handle = 100 + layer;
      p.obj.layer = layer;
      p.st.real_ino = 1000 + layer;
      live_objs++;
    }
  return p;
}

/* One row of the rule table: the probes fed top layer first, the
   verdict, how many directory layers it keeps, and after how many
   probes the machine says to stop (0: it never does).  */
struct merge_case
{
  const char *name;
  enum probe_kind in[4];
  unsigned nin;
  enum verdict_kind kind;
  unsigned ndirs;
  unsigned stops_after;
  uint8_t top_layer;
};

#define A PR_ABSENT
#define W PR_WHITEOUT
#define F PR_NONDIR
#define D PR_DIR
#define O PR_DIR_OPAQUE
#define E PR_ERROR

static const struct merge_case merge_cases[] =
{
  { "absent everywhere", { A, A, A }, 3, V_NEGATIVE, 0, 0, 0 },
  { "whiteout on top hides a lower file", { W, F }, 2, V_NEGATIVE, 0, 1, 0 },
  { "whiteout in a middle layer", { A, W, F }, 3, V_NEGATIVE, 0, 2, 0 },
  { "whiteout in the lowest layer", { A, A, W }, 3, V_NEGATIVE, 0, 3, 0 },
  { "file on top hides a lower file", { F, F }, 2, V_NONDIR, 0, 1, 0 },
  { "file on top hides a lower directory", { F, D }, 2, V_NONDIR, 0, 1, 0 },
  { "file only in the lowest layer", { A, A, F }, 3, V_NONDIR, 0, 3, 2 },
  { "directories merge", { D, D, D }, 3, V_DIR, 3, 0, 0 },
  { "directory with a gap", { D, A, D }, 3, V_DIR, 2, 0, 0 },
  { "opaque directory stops the merge", { O, D }, 2, V_DIR, 1, 1, 0 },
  { "opaque in a middle layer", { D, O, D }, 3, V_DIR, 2, 2, 0 },
  { "whiteout under a directory", { D, W, D }, 3, V_DIR, 1, 2, 0 },
  { "file under a directory is hidden", { D, F, D }, 3, V_DIR, 1, 2, 0 },
  { "lower directory only", { A, D }, 2, V_DIR, 1, 0, 1 },
  { "error on top", { E, F }, 2, V_ERROR, 0, 1, 0 },
  { "error is never read as absent", { A, E, F }, 3, V_ERROR, 0, 2, 0 },
  { "error under a directory: no partial merge", { D, E, D }, 3,
    V_ERROR, 0, 2, 0 },
};

static void
test_merge (void)
{
  for (size_t c = 0; c < sizeof merge_cases / sizeof *merge_cases; c++)
    {
      const struct merge_case *mc = &merge_cases[c];
      struct merge m;
      unsigned stopped = 0;

      live_objs = 0;
      merge_init (&m);
      for (unsigned i = 0; i < mc->nin; i++)
	{
	  struct probe p = probe (mc->in[i], i);
	  bool more = merge_feed (&m, &p);
	  if (!more && stopped == 0)
	    stopped = i + 1;
	  CHECK (more == (stopped == 0), "%s: probe %u: continue after stop",
		 mc->name, i);
	}
      CHECK (m.kind == mc->kind, "%s: verdict %d, want %d", mc->name,
	     m.kind, mc->kind);
      CHECK (stopped == mc->stops_after, "%s: stopped after %u, want %u",
	     mc->name, stopped, mc->stops_after);
      if (m.kind == V_DIR)
	{
	  CHECK (m.ndirs == mc->ndirs, "%s: %u dirs, want %u", mc->name,
		 m.ndirs, mc->ndirs);
	  CHECK (m.top.st.real_ino == 1000u + m.dirs[0].layer,
		 "%s: stat is not the top directory's", mc->name);
	  for (unsigned i = 1; i < m.ndirs; i++)
	    CHECK (m.dirs[i - 1].layer < m.dirs[i].layer,
		   "%s: layers out of order", mc->name);
	}
      if (m.kind == V_NONDIR)
	CHECK (m.top.obj.layer == mc->top_layer, "%s: object from layer %u",
	       mc->name, m.top.obj.layer);
      if (m.kind == V_ERROR)
	CHECK (m.err == EIO, "%s: error %d", mc->name, m.err);

      int held = m.kind == V_NONDIR ? 1 : m.kind == V_DIR ? (int) m.ndirs : 0;
      CHECK (live_objs == held, "%s: %d objects alive, the verdict holds %d",
	     mc->name, live_objs, held);
      merge_release (&m);
      CHECK (live_objs == 0, "%s: %d objects leaked", mc->name, live_objs);
    }

  CHECK (merge_name_reserved (OVL_OPAQUE_NAME, strlen (OVL_OPAQUE_NAME)),
	 "marker is not reserved");
  CHECK (!merge_name_reserved (".wh.foo", 7), ".wh.foo is reserved");
  CHECK (!merge_name_reserved (OVL_OPAQUE_NAME "x",
			       strlen (OVL_OPAQUE_NAME) + 1),
	 "a longer name is reserved");

  /* OCI ".wh.<target>" whiteouts: the name test only. */
  {
    size_t tl;
    const char *t;
    t = merge_wh_target (".wh.foo", 7, &tl);
    CHECK (t && tl == 3 && memcmp (t, "foo", 3) == 0, ".wh.foo target");
    CHECK (merge_wh_target (".wh.", 4, &tl) == NULL,
	   "empty target is a whiteout");
    CHECK (merge_wh_target (OVL_OPAQUE_NAME, strlen (OVL_OPAQUE_NAME),
			    &tl) == NULL,
	   "opaque marker is a .wh. whiteout");
    CHECK (merge_wh_target ("foo", 3, &tl) == NULL,
	   "plain name is a whiteout");
    CHECK (merge_wh_target (".wh", 3, &tl) == NULL,
	   "short name is a whiteout");
    t = merge_wh_target (".wh..wh..opq" "x",
			 strlen (OVL_OPAQUE_NAME) + 1, &tl);
    CHECK (t && tl == strlen (OVL_OPAQUE_NAME) + 1 - 4,
	   "longer marker name target");
    t = merge_wh_target (".wh..wh..opq", strlen (OVL_OPAQUE_NAME) - 1,
			 &tl);
    CHECK (t && tl == strlen (OVL_OPAQUE_NAME) - 1 - 4,
	   "marker minus last char target");
    CHECK (merge_wh_target (".wh./x", 6, &tl) != NULL,
	   "slash in target is not a whiteout");
  }

  /* Quota boundaries: pure check, including the exact-fit and
     over-limit edges and the unlimited sentinel. */
  CHECK (quota_check (0, 0, 0) == 0, "quota: unlimited empty");
  CHECK (quota_check (1ULL << 60, 1ULL << 60, 0) == 0,
	 "quota: unlimited huge");
  CHECK (quota_check (0, 1024, 1) == 0, "quota: exactly at limit");
  CHECK (quota_check (0, 1025, 1) == EDQUOT, "quota: one past limit");
  CHECK (quota_check (1024, 0, 1) == 0, "quota: full, no growth");
  CHECK (quota_check (1024, 1, 1) == EDQUOT, "quota: full, grows");
  CHECK (quota_check (2048, 0, 1) == EDQUOT, "quota: already over");
  CHECK (quota_check (0, 1048576, 1024) == 0, "quota: 1MiB fits 1024KiB");
  CHECK (quota_check (0, 1048577, 1024) == EDQUOT,
	 "quota: 1MiB+1 over 1024KiB");
}

static struct layer_dirent
dent (const char *name, uint64_t ino)
{
  return (struct layer_dirent)
    { .name = name, .namlen = strlen (name), .real_ino = ino };
}

static const struct dirsnap_ent *
snap_find (const struct dirsnap *snap, const char *name)
{
  for (size_t i = 0; i < dirsnap_count (snap); i++)
    if (strcmp (dirsnap_at (snap, i)->name, name) == 0)
      return dirsnap_at (snap, i);
  return NULL;
}

static void
test_dirsnap (void)
{
  struct dirsnap *snap;
  struct layer_dirent e;

  CHECK (dirsnap_new (&snap) == 0, "dirsnap_new");
  e = dent ("both", 10);
  CHECK (!dirsnap_has (snap, &e), "empty snapshot has a name");
  dirsnap_add (snap, 0, &e, false, DT_REG);
  CHECK (dirsnap_has (snap, &e), "added name not found");
  e = dent ("gone", 11);
  dirsnap_add (snap, 0, &e, true, DT_CHR);
  e = dent (OVL_OPAQUE_NAME, 12);
  dirsnap_add (snap, 0, &e, false, DT_REG);
  CHECK (!dirsnap_has (snap, &e), "the marker was stored");

  e = dent ("both", 20);
  dirsnap_add (snap, 1, &e, false, DT_DIR);
  e = dent ("gone", 21);
  dirsnap_add (snap, 1, &e, false, DT_REG);
  e = dent ("lower-only", 22);
  dirsnap_add (snap, 1, &e, false, DT_LNK);
  dirsnap_seal (snap);

  CHECK (dirsnap_count (snap) == 2, "%zu entries, want 2",
	 dirsnap_count (snap));
  const struct dirsnap_ent *both = snap_find (snap, "both");
  CHECK (both && both->layer == 0 && both->real_ino == 10
	 && both->d_type == DT_REG, "the top layer does not own 'both'");
  CHECK (!snap_find (snap, "gone"), "a whiteout or the name under it shows");
  const struct dirsnap_ent *lo = snap_find (snap, "lower-only");
  CHECK (lo && lo->layer == 1 && lo->d_type == DT_LNK, "lower-only entry");
  CHECK (dirsnap_at (snap, 2) == NULL, "index past the end");
  dirsnap_free (snap);

  /* Many names: every one is kept once, in the order fed.  */
  CHECK (dirsnap_new (&snap) == 0, "dirsnap_new");
  char name[32];
  for (int pass = 0; pass < 2; pass++)
    for (int i = 0; i < 20000; i++)
      {
	snprintf (name, sizeof name, "file-%d", i);
	e = dent (name, i + 1);
	CHECK (dirsnap_add (snap, pass, &e, false, DT_REG) == 0, "add %d", i);
      }
  dirsnap_seal (snap);
  CHECK (dirsnap_count (snap) == 20000, "%zu entries, want 20000",
	 dirsnap_count (snap));
  for (int i = 0; i < 20000; i += 1999)
    {
      snprintf (name, sizeof name, "file-%d", i);
      const struct dirsnap_ent *d = dirsnap_at (snap, i);
      CHECK (strcmp (d->name, name) == 0 && d->layer == 0, "entry %d", i);
    }
  dirsnap_free (snap);

  /* The budget is global, bounds a hostile listing, and is given back.  */
  size_t saved = dirsnap_budget_bytes;
  dirsnap_budget_bytes = 1u << 20;
  for (int round = 0; round < 2; round++)
    {
      error_t err = 0;
      int added = 0;
      CHECK (dirsnap_new (&snap) == 0, "dirsnap_new");
      for (int i = 0; i < 1000000 && !err; i++, added++)
	{
	  snprintf (name, sizeof name, "n%d", i);
	  e = dent (name, i + 1);
	  err = dirsnap_add (snap, 0, &e, false, DT_REG);
	}
      CHECK (err == ENOMEM, "round %d: budget not enforced (%d)", round, err);
      CHECK (added > 1000, "round %d: only %d names fit", round, added);
      dirsnap_free (snap);
    }
  dirsnap_budget_bytes = saved;
  CHECK (dirsnap_charged_bytes () == 0, "%zu bytes still charged",
	 dirsnap_charged_bytes ());

  /* A snapshot is charged what it uses: many open one-entry listings
     must not exhaust the budget (it took 4,001 when each was charged a
     64 KiB chunk).  */
  enum { MANY = 50000 };
  struct dirsnap **many = calloc (MANY, sizeof *many);
  int made = 0;
  for (; made < MANY; made++)
    {
      e = dent ("one", 7);
      if (dirsnap_new (&many[made]) != 0)
	break;
      if (dirsnap_add (many[made], 0, &e, false, DT_REG) != 0)
	{
	  dirsnap_free (many[made]);
	  break;
	}
      dirsnap_seal (many[made]);
    }
  CHECK (made == MANY, "only %d one-entry snapshots fit the budget", made);
  CHECK (dirsnap_charged_bytes () < (size_t) MANY * 1024,
	 "%zu bytes charged for %d one-entry snapshots",
	 dirsnap_charged_bytes (), made);
  for (int i = 0; i < made; i++)
    dirsnap_free (many[i]);
  free (many);

  /* The slot of a name depends on the seed.  */
  uint64_t saved_seed = dirsnap_hash_seed;
  for (int round = 0; round < 2; round++)
    {
      dirsnap_hash_seed = round ? 0x1234567890abcdefull : 0;
      CHECK (dirsnap_new (&snap) == 0, "dirsnap_new");
      for (int i = 0; i < 3000; i++)
	{
	  snprintf (name, sizeof name, "seeded-%d", i);
	  e = dent (name, i + 1);
	  CHECK (dirsnap_add (snap, 0, &e, false, DT_REG) == 0, "add");
	  CHECK (dirsnap_has (snap, &e), "name %d not found after add", i);
	}
      dirsnap_seal (snap);
      CHECK (dirsnap_count (snap) == 3000, "seed round %d", round);
      dirsnap_free (snap);
    }
  dirsnap_hash_seed = saved_seed;
}

/* ---- wire parser ---- */

static size_t
put_record (unsigned char *buf, uint64_t ino, uint16_t reclen, uint8_t type,
	    uint8_t namlen, const char *name, size_t name_bytes)
{
  memcpy (buf, &ino, 8);
  memcpy (buf + 8, &reclen, 2);
  buf[10] = type;
  buf[11] = namlen;
  memcpy (buf + 12, name, name_bytes);
  return reclen;
}

/* Parse a copy of BUF that ends exactly at the end of an allocation, so
   that the address sanitizer sees any read past LEN.  Every entry the
   parser accepts must lie inside the buffer.  Returns the final
   status: ENOENT at a clean end, EIO at a bad record.  */
static error_t
parse_all (const unsigned char *buf, size_t len, unsigned *count)
{
  unsigned char *copy = malloc (len ? len : 1);
  size_t pos = 0;
  struct layer_dirent ent;
  error_t err;

  memcpy (copy, buf, len);
  *count = 0;
  for (;;)
    {
      size_t before = pos;
      err = wire_dirent_next (copy, len, &pos, &ent);
      if (err)
	break;
      (*count)++;
      CHECK (pos > before && pos <= len, "position %zu -> %zu of %zu",
	     before, pos, len);
      const unsigned char *n = (const unsigned char *) ent.name;
      CHECK (n >= copy + before + 12 && n + ent.namlen < copy + pos,
	     "name outside its record");
      CHECK (ent.namlen > 0 && ent.name[ent.namlen] == '\0'
	     && strlen (ent.name) == ent.namlen, "name not terminated");
      CHECK (!memchr (ent.name, '/', ent.namlen), "name with a slash");
    }
  CHECK (err == ENOENT || err == EIO, "status %d", err);
  free (copy);
  return err;
}

static void
test_wire (void)
{
  unsigned char buf[4096];
  unsigned count;
  size_t n;

  n = put_record (buf, 7, 16, DT_REG, 1, "a\0\0\0", 4);
  n += put_record (buf + n, 8, 24, DT_DIR, 5, "hello\0\0\0\0\0\0\0", 12);
  CHECK (parse_all (buf, n, &count) == ENOENT && count == 2,
	 "two good records: %u", count);

  struct layer_dirent ent;
  size_t pos = 0;
  wire_dirent_next (buf, n, &pos, &ent);
  wire_dirent_next (buf, n, &pos, &ent);
  CHECK (ent.real_ino == 8 && ent.d_type == DT_DIR && ent.namlen == 5
	 && memcmp (ent.name, "hello", 6) == 0, "fields of the second record");

  /* A 255-byte name is the longest the wire can carry.  */
  char longname[256];
  memset (longname, 'x', 255);
  longname[255] = '\0';
  n = put_record (buf, 9, 268, DT_REG, 255, longname, 256);
  CHECK (parse_all (buf, n, &count) == ENOENT && count == 1, "255-byte name");

  /* Records aligned to 4, as isofs and fatfs write them.  */
  n = put_record (buf, 7, 20, DT_REG, 5, "hello\0\0\0", 8);
  CHECK (parse_all (buf, n, &count) == ENOENT && count == 1, "reclen 20");

  static const struct
  {
    const char *what;
    uint16_t reclen;
    uint8_t namlen;
    const char *name;
    size_t buflen;
  } bad[] =
    {
      { "reclen 0", 0, 1, "a\0\0\0", 16 },
      { "reclen smaller than the header", 8, 1, "a\0\0\0", 16 },
      { "reclen leaves no room for the NUL", 16, 4, "abcd", 16 },
      { "reclen not aligned", 18, 1, "a\0\0\0\0\0", 18 },
      { "reclen past the buffer", 24, 1, "a\0\0\0", 16 },
      { "truncated header", 16, 1, "a\0\0\0", 11 },
      { "empty name", 16, 0, "\0\0\0\0", 16 },
      { "name with a slash", 16, 3, "a/b\0", 16 },
      { "NUL inside the name", 16, 3, "a\0b\0", 16 },
      { "no NUL after the name", 16, 2, "abcd", 16 },
    };
  for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
    {
      memset (buf, 0, sizeof buf);
      put_record (buf, 7, bad[i].reclen, DT_REG, bad[i].namlen,
		  bad[i].name, 4);
      CHECK (parse_all (buf, bad[i].buflen, &count) == EIO && count == 0,
	     "%s was accepted", bad[i].what);
    }

  /* Seeded fuzz: random bytes, and good buffers with a few bytes
     changed.  parse_all holds the invariants.  */
  srandom (20261118);
  unsigned accepted = 0;
  for (int iter = 0; iter < 100000; iter++)
    {
      size_t len = random () % 200;
      if (iter % 2 == 0)
	for (size_t i = 0; i < len; i++)
	  buf[i] = random ();
      else
	{
	  len = 0;
	  int recs = 1 + random () % 6;
	  for (int r = 0; r < recs; r++)
	    {
	      uint8_t namlen = 1 + random () % 20;
	      uint16_t reclen = (12 + namlen + 1 + 7) & ~7;
	      char nm[32] = { 0 };
	      for (int i = 0; i < namlen; i++)
		nm[i] = 'a' + random () % 26;
	      len += put_record (buf + len, 1 + random () % 1000, reclen,
				 random () % 16, namlen, nm, reclen - 12);
	    }
	  for (int flips = random () % 4; flips > 0; flips--)
	    buf[random () % len] = random ();
	  if (random () % 4 == 0)
	    len -= random () % len;
	}
      parse_all (buf, len, &count);
      accepted += count;
    }
  CHECK (accepted > 50000, "the fuzz reached the accept path only %u times",
	 accepted);
}

/* ---- inode numbers ---- */

static void
test_component (void)
{
  static const char *const good[] = { "a", "...", ".a", "a.", "a b", "\\" };
  static const char *const bad[] = { "", ".", "..", "/", "a/", "/a", "a/b",
				     "../a", "a/..", "a//b" };
  for (size_t i = 0; i < sizeof good / sizeof *good; i++)
    CHECK (wire_component_ok (good[i]), "refused \"%s\"", good[i]);
  for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
    CHECK (!wire_component_ok (bad[i]), "passed \"%s\"", bad[i]);
}

static void
test_ino (void)
{
  static const struct { unsigned nlower, shift; } shifts[] =
    { { 1, 2 }, { 2, 2 }, { 3, 3 }, { 6, 3 }, { 7, 4 }, { 250, 8 } };
  for (size_t i = 0; i < sizeof shifts / sizeof *shifts; i++)
    CHECK (ino_shift_for (shifts[i].nlower) == shifts[i].shift,
	   "shift for %u lowers is %u", shifts[i].nlower,
	   ino_shift_for (shifts[i].nlower));

  /* One real number in every layer gives distinct overlay numbers, and
     none collides with an interned one.  */
  for (unsigned nlower = 1; nlower <= OVL_MAX_LOWER; nlower += 83)
    {
      unsigned shift = ino_shift_for (nlower);
      struct ino_intern table = { 0 };
      ovl_ino_t interned, prev = { 0 }, ino;
      CHECK (ino_intern_get (&table, shift, 1, UINT64_MAX, &interned) == 0,
	     "intern");
      for (unsigned layer = 0; layer <= nlower; layer++)
	{
	  CHECK (ino_pack (shift, layer, 12345, &ino), "pack layer %u", layer);
	  CHECK (ino.v != 0 && ino.v != interned.v, "collision, layer %u",
		 layer);
	  CHECK (layer == 0 || ino.v == prev.v + 1, "layer %u not adjacent",
		 layer);
	  CHECK (ino.v >> shift == 12345, "real number lost");
	  prev = ino;
	}
      free (table.slots);
    }

  ovl_ino_t ino;
  CHECK (ino_pack (2, 1, (UINT64_C (1) << 62) - 1, &ino),
	 "largest number that fits");
  CHECK (!ino_pack (2, 1, UINT64_C (1) << 62, &ino),
	 "a number that does not fit was packed");

  /* Interned numbers: stable per (layer, number), distinct otherwise,
     and the table has a hard cap.  */
  struct ino_intern table = { 0 };
  ovl_ino_t a, b, c, again;
  uint64_t big = UINT64_C (1) << 63;
  CHECK (ino_intern_get (&table, 3, 1, big, &a) == 0, "intern a");
  CHECK (ino_intern_get (&table, 3, 2, big, &b) == 0, "intern b");
  CHECK (ino_intern_get (&table, 3, 1, big + 1, &c) == 0, "intern c");
  CHECK (ino_intern_get (&table, 3, 1, big, &again) == 0, "intern again");
  CHECK (a.v == again.v, "interned number changed");
  CHECK (a.v != b.v && a.v != c.v && b.v != c.v, "interned numbers collide");
  CHECK ((a.v & 7) == 7, "interned number lacks the intern tag");

  for (uint64_t i = 0; i < 5000; i++)
    {
      ovl_ino_t l1, l2;
      ino_intern_get (&table, 3, 1, big + 100 + i, &l1);
      ino_intern_get (&table, 3, 2, big + 100 + i, &l2);
      CHECK (l1.v != l2.v, "two layers share interned number %lu",
	     (unsigned long) l1.v);
    }
  CHECK (table.count == 10003, "%u interned, want 10003", table.count);

  error_t err = 0;
  uint32_t n;
  for (n = 10003; n < INO_INTERN_MAX + 10 && !err; n++)
    err = ino_intern_get (&table, 3, 3, big + n, &c);
  CHECK (err == EOVERFLOW && n == INO_INTERN_MAX + 1,
	 "cap: err %d after %u numbers", err, n);
  CHECK (ino_intern_get (&table, 3, 1, big, &again) == 0 && again.v == a.v,
	 "a known number fails once the table is full");
  free (table.slots);
}

static void
test_origin (void)
{
  struct ino_origin t = { 0 };
  ovl_ino_t ino;
  uint32_t gen;

  CHECK (!ino_origin_get (&t, 5, &ino, &gen), "empty map answers");
  for (uint64_t i = 1; i <= 5000; i++)
    CHECK (ino_origin_put (&t, i * 7, i, (ovl_ino_t) { i + 100 }) == 0,
	   "put %llu", (unsigned long long) i);
  CHECK (t.count == 5000, "count %zu", t.count);
  for (uint64_t i = 1; i <= 5000; i++)
    CHECK (ino_origin_get (&t, i * 7, &ino, &gen) && ino.v == i + 100
	   && gen == i, "get %llu", (unsigned long long) i);
  CHECK (!ino_origin_get (&t, 8, &ino, &gen), "a number never put answers");
  CHECK (ino_origin_put (&t, 7, 99, (ovl_ino_t) { 1 }) == 0
	 && t.count == 5000 && ino_origin_get (&t, 7, &ino, &gen)
	 && ino.v == 1 && gen == 99, "a second put replaces the first");
  for (uint64_t i = 1; i <= 5000; i++)
    ino_origin_del (&t, i * 7);
  ino_origin_del (&t, 7);
  CHECK (t.count == 0 && !ino_origin_get (&t, 14, &ino, &gen),
	 "entries left after deleting all");
  free (t.buckets);
}

int
main (void)
{
  test_merge ();
  test_dirsnap ();
  test_wire ();
  test_component ();
  test_ino ();
  test_origin ();
  if (failures)
    {
      fprintf (stderr, "%d checks failed\n", failures);
      return 1;
    }
  puts ("check: merge rules, directory snapshots, dirent parser "
	"(100000 fuzzed buffers), layer name check, inode numbers, origin map: ok");
  return 0;
}
