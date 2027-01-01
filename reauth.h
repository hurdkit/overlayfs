/* reauth.h - Cross-auth io_reauthenticate relay interface. */

#ifndef OVERLAY_REAUTH_H
#define OVERLAY_REAUTH_H

#include <mach/port.h>
#include <hurd/auth.h>
#include <stdbool.h>

/* Register (take ownership of) the child auth handle relayed to
   by io_reauthenticate (MACH_PORT_NULL clears it, dropping the
   old).  Called from the fsys_init handler. */
void reauth_set_child_auth (auth_t handle);

/* Current child auth handle as a BORROWED reference (+1 owed by
   the caller, dropped with mach_port_deallocate), or
   MACH_PORT_NULL.  Never use the bare global unlocked. */
auth_t reauth_child_auth (void);

/* Register the child proc handle used as INIT_PORT_PROC for
   translators autostarted through this overlay (autostart.c).
   MACH_PORT_NULL clears it.  Called from the fsys_init handler. */
void reauth_set_child_proc (mach_port_t handle);

/* Current child proc handle (borrowed, +1 owed), or MACH_PORT_NULL. */
mach_port_t reauth_child_proc (void);

/* Whether an autostarted task has successfully used the child proc
   relay; re-registration resets this. */
bool reauth_child_proc_relay_worked (void);
void reauth_note_child_proc_relay_worked (mach_port_t handle);

/* Child exec-server file port discovered by the namespace thread
   (exec.c forwards file_exec_paths there instead of looking up
   /servers/exec from this task's top-level root, which would reach
   the TOP exec server).  MACH_PORT_NULL until discovered. */
void reauth_set_child_exec (mach_port_t handle);

/* Current child exec-server port (borrowed, +1 owed), or
   MACH_PORT_NULL. */
mach_port_t reauth_child_exec (void);

#endif
