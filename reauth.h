/* reauth.h - Cross-auth io_reauthenticate relay interface. */

#ifndef OVERLAY_REAUTH_H
#define OVERLAY_REAUTH_H

#include <mach/port.h>
#include <hurd/auth.h>

/* Register the child auth handle relayed to by io_reauthenticate
   (MACH_PORT_NULL clears it).  Called from the fsys_init handler. */
void reauth_set_child_auth (auth_t handle);

/* Current child auth handle, or MACH_PORT_NULL. */
auth_t reauth_child_auth (void);

#endif
