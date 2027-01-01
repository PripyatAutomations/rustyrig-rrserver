// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_RESOURCE_CATALOG_H
#define RRSERVER_RESOURCE_CATALOG_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Out-of-band, validated external resources advertised through the signed
 * global mesh SERVICE catalog. On-wire data is subscribed/paged separately.
 * 'expires' always belongs to the origin and MUST NOT be renewed by relay. */
typedef void (*rr_resource_catalog_visit_fn)(const char *id,
 const char *origin,const char *sha256,uint64_t bytes,
 int64_t fetched,int64_t expires,void *user);
bool rr_resource_catalog_offer(const char *id,const char *origin,
 const void *data,size_t length,int64_t fetched,int64_t expires);
void rr_resource_catalog_visit(rr_resource_catalog_visit_fn callback,void *user);
bool rr_resource_catalog_init(void);
void rr_resource_catalog_shutdown(void);
#endif
