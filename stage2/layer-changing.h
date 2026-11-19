/* layer-changing.h -- the part of the layer boundary that changes a
   layer.  Design sketch for stage 2, taken from the sketch of layer.h;
   no bodies yet.  When stage 2 implements a group it moves into
   layer.h.  */

/* ---- Changing one upper object (stage 2) ---- */

/* Each is one RPC and is atomic on its own.  None changes a name, so
   none needs mut_lock.  The caller holds the node lock.  */
error_t layer_write (const struct layer_io *io, off_t off, size_t *len,
		     const void *buf);
error_t layer_set_size (struct upper_obj *obj, off_t size);
error_t layer_chmod (struct upper_obj *obj, mode_t mode);
error_t layer_chown (struct upper_obj *obj, uid_t uid, gid_t gid);
error_t layer_chauthor (struct upper_obj *obj, uid_t author);
error_t layer_utimens (struct upper_obj *obj, const struct ovl_stat *times);
/* Low 16 flag bits only.  High bits are refused by the caller and never
   sent: libdiskfs leaks the node lock on them (guest capabilities,
   defect A).  */
error_t layer_chflags (struct upper_obj *obj, uint16_t flags);
error_t layer_set_translator (struct upper_obj *obj, const char *argz,
			      size_t argz_len, bool excl);
error_t layer_sync (const struct layer_obj *obj, bool wait);
error_t layer_syncfs (const struct layer_obj *root, bool wait);

/* ---- Changing names in upper and work (stage 2) ---- */

/* Proof that the caller holds mut_lock.  Made by mut_enter () in node.c.
   Every function below takes it, so a namespace change outside the
   mutation lock does not compile.  */
struct mut;

enum link_mode { LINK_EXCL, LINK_REPLACE };

/* Create a file with no name in the filesystem of DIR (dir_mkfile,
   hurd/hurd/fs.defs:287-297).  Mode 0.  Vanishes when the last port
   goes, also after a crash (libdiskfs keeps it on the orphan list,
   hurd/libdiskfs/dir-link.c:113-116).  */
error_t layer_mkfile (struct mut *m, struct upper_obj *dir,
		      struct upper_obj *out);

/* Give OBJ the name NAME in DIR.  One atomic RPC.  LINK_REPLACE swaps
   out an existing non-directory in the same step (libdiskfs calls
   diskfs_dirrewrite, hurd/libdiskfs/dir-link.c:60-66, 120-133) and
   fails with EISDIR on a directory (same file, 87-93).  */
error_t layer_link (struct mut *m, struct upper_obj *dir, const char *name,
		    struct upper_obj *obj, enum link_mode mode);

/* dir_rename.  EXCL fails with EEXIST if TO exists.  Atomic.  */
error_t layer_rename (struct mut *m, struct upper_obj *fromdir,
		      const char *from, struct upper_obj *todir,
		      const char *to, bool excl);

error_t layer_unlink (struct mut *m, struct upper_obj *dir,
		      const char *name);
error_t layer_rmdir (struct mut *m, struct upper_obj *dir,
		     const char *name);
/* mkdir with mode 0, then return the new directory.  Used only inside
   the work directory; a directory reaches upper by layer_rename.  */
error_t layer_mkdir (struct mut *m, struct upper_obj *dir, const char *name,
		     struct upper_obj *out);

/* Copy SRC to DST from offset 0 to SRC's size.  Runs of zero bytes that
   cover a whole block are skipped, because SEEK_HOLE fails on every
   filesystem here (guest capabilities, section 7).  Checks for
   cancellation between chunks and returns EINTR.  DST has no name yet,
   so this takes no struct mut.  */
error_t layer_copy_data (const struct layer_io *src,
			 const struct layer_io *dst, uint64_t size);

