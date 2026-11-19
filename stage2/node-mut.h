/* node-mut.h -- the mutation lock and the node transitions.  Design
   sketch for stage 2, taken from the sketch of node.h; no bodies yet.
   When stage 2 implements them they move into node.h.  */

/* Find a live child without asking the layers.  For mutators, which
   hold mut_lock.  Returns NULL if there is no live node.  */
struct node *node_find_lower_child (struct node *dir, const char *name);
struct node *node_find_upper (uint64_t upper_ino);

/* ---- the mutation lock ---- */

struct mut;                   /* opaque; proof that mut_lock is held */

/* Take mut_lock.  HELD is the one node lock the caller holds, or NULL;
   it is unlocked first (RULE M).  Everything the caller knew about
   HELD must be re-read afterwards.  */
struct mut *mut_enter (struct node *held);

/* Lock up to four nodes in deeper-first order (RULE N2).  NULL entries
   and duplicates are skipped.  */
void mut_lock_nodes (struct mut *m, struct node *nodes[], unsigned n);
void mut_unlock_nodes (struct mut *m, struct node *nodes[], unsigned n);

/* Release mut_lock, then lock RELOCK if not NULL (libnetfs expects
   some callbacks to return with their node locked).  */
void mut_exit (struct mut *m, struct node *relock);

/* ---- transitions (stage 2).  Caller: mut_lock, NP locked, and the
   directory of the slot locked. ---- */

/* F_LOWER -> F_UPPER or D_LOWER -> D_MERGED.  UP is the published
   upper object and ST its stat.  Rekeys, bumps gen, closes io ports,
   and records the origin unless KEEP_INO is false.  */
void node_adopt_upper (struct mut *m, struct node *np, struct upper_obj *up,
		       const struct ovl_stat *st, bool keep_ino);

/* The last name of NP is gone.  */
void node_detach (struct mut *m, struct node *np);

/* A detached F_UPPER node got a name.  */
void node_attach (struct mut *m, struct node *np, const struct ovl_stat *st);

/* A D_UPPER directory moved.  Takes a reference on NEWPARENT and drops
   the one on the old parent after the locks are released.  */
void node_reparent (struct mut *m, struct node *np, struct node *newparent,
		    const char *newname);

/* A new node for an object the overlay just created in upper.  PARENT
   is NULL for a file.  Returned referenced and locked.  */
error_t node_born_upper (struct mut *m, struct node *parent, const char *name,
			 struct upper_obj *up, const struct ovl_stat *st,
			 bool detached, struct node **np);

