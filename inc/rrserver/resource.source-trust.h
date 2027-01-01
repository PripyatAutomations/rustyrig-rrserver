// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_RESOURCE_SOURCE_TRUST_H
#define RRSERVER_RESOURCE_SOURCE_TRUST_H
#include <stdbool.h>
#include <sqlite3.h>
/* True ONLY for an explicitly enrolled and approved node in this mesh
 * domain. Missing rows (including upgrades) fail closed. */
bool rr_resource_source_trusted(sqlite3 *db,const char *domain,
                                const char *node_uuid);
#endif
