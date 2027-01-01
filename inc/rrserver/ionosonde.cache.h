// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_IONOSONDE_CACHE_H
#define RRSERVER_IONOSONDE_CACHE_H
#include <stdbool.h>
/* Server-owned, demand-driven GIRO/KC2G station observation cache.
 * Authenticated rrclient retrieval uses "ionosonde-cache" control frames. */
/* Authenticated, signed/replay-filtered mesh node-event ingress only. */
bool rrserver_ionosonde_cache_mesh_ingest(const char *origin,const char *topic,const char *payload);
bool rrserver_ionosonde_cache_init(void);
void rrserver_ionosonde_cache_cancel(void);
void rrserver_ionosonde_cache_shutdown(void);
#endif
