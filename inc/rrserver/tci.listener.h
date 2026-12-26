/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RRSERVER_TCI_LISTENER_H
#define RRSERVER_TCI_LISTENER_H
#include <stdbool.h>
/* Optional per-rig TCI WebSocket monitor endpoint, independent of the
 * outgoing TCI CAT backend. A socket never bypasses rig-control ACL/PTT. */
bool rrserver_tci_listeners_init(void);
bool rrserver_tci_listeners_reload(void);
void rrserver_tci_listeners_shutdown(void);
#endif
