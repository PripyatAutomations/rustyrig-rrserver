/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RRSERVER_RPC_SERVICES_H
#define RRSERVER_RPC_SERVICES_H
#include <stdbool.h>
#include <stdint.h>
#include <librustyrig/rpc.service.h>
/* Local event-loop RPC service registry. Only named registered handlers.
 * Caller must first authenticate and deduplicate the incoming request. */
void rrserver_rpc_services_init(void);
void rrserver_rpc_services_fini(void);
rr_rpc_service_registry_t *rrserver_rpc_services_registry(void);
bool rrserver_rpc_services_has_method(const char *method);
bool rrserver_rpc_services_dispatch(const char *authenticated_origin,
     const rr_rpc_message_t *request,uint64_t utc_ms,
     char wire_reply[RR_RPC_MAX_WIRE+1u]);
#endif
