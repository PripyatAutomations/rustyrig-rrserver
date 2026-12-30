/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RRSERVER_RPC_PENDING_H
#define RRSERVER_RPC_PENDING_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Main-loop owned RPC request registry. Enqueue success is never an ACK.
 * Successful replies require BOTH matching correlation and trusted origin. */
#define RR_SERVER_RPC_MAX_PENDING 256u
#define RR_SERVER_RPC_MAX_REQUEST_SEEN 1024u
bool rrserver_rpc_pending_add(const char *correlation,const char *peer,
                              uint64_t expires_utc_ms);
/* Graph RPC correlates replies to the exact sending Client instance.
 * The legacy unscoped add/accept APIs remain for direct mesh RPC only. */
bool rrserver_rpc_pending_add_for_client(const char *correlation,
   const char *peer,const char *client_id,uint64_t expires_utc_ms);
bool rrserver_rpc_pending_add_for_client_ex(const char *correlation,
   const char *peer,const char *client_id,uint64_t expires_utc_ms,bool secure);
bool rrserver_rpc_pending_remove(const char *correlation);
/* Cancel a registered graph RPC after its local send failed. Unlike a
 * normal cancellation, this is counted as a send failure. */
bool rrserver_rpc_pending_mark_send_failed(const char *correlation);
bool rrserver_rpc_pending_accept(const char *origin,const char *wire,
                                 size_t length,uint64_t now_utc_ms);
bool rrserver_rpc_pending_accept_for_client(const char *origin,
   const char *client_id,const char *wire,size_t length,uint64_t now_utc_ms);
bool rrserver_rpc_pending_accept_for_client_ex(const char *origin,
   const char *client_id,const char *wire,size_t length,uint64_t now_utc_ms,
   bool secure);
/* Sweep expired entries on the server event loop (NOT DSP). Detach all
 * entries selected for this sweep before notifying callbacks. A callback
 * may safely queue another request; new entries wait for the next sweep. */
typedef void (*rrserver_rpc_expired_fn)(const char *correlation,
                                        const char *peer,void *user);
size_t rrserver_rpc_pending_expire(uint64_t now_utc_ms,
                  rrserver_rpc_expired_fn on_expire,void *user);
/* Same expiry sweep with graph-client identity preserved for a timeout event.
 * Empty client_id denotes a direct (unscoped) mesh RPC request. */
typedef void (*rrserver_rpc_expired_client_fn)(const char *correlation,
                 const char *peer,const char *client_id,void *user);
size_t rrserver_rpc_pending_expire_clients(uint64_t now_utc_ms,
                  rrserver_rpc_expired_client_fn on_expire,void *user);
/* Authenticated request admission, keyed by origin + UUID + expiry.
 * Accepts only unexpired calls at most 60 seconds ahead. An identical
 * retransmission is admitted without consuming another slot so the shared
 * RPC service's bounded request/reply cache can replay the original answer.
 * Different expiry on a reused UUID is rejected. This function alone is
 * NOT the payload integrity/replay check: service dispatch validates the
 * complete envelope, and both caches are process-local, not durable. */
bool rrserver_rpc_request_admit(const char *origin,const char *correlation,
                                uint64_t expires_utc_ms,uint64_t now_utc_ms);
/* Sets retry=true only for the same authenticated peer/correlation/expiry.
 * Registered services may return their cached response. Data-only script
 * fallback must not emit a second event for such a retry. */
bool rrserver_rpc_request_admit_ex(const char *origin,const char *correlation,
    uint64_t expires_utc_ms,uint64_t now_utc_ms,bool *retry);
/* Called only after authenticated inbound admission. Locks confidentiality
 * to the first request with this origin/correlation; retries must agree. */
bool rrserver_rpc_request_mark_secure(const char *origin,
                                      const char *correlation,bool secure);
bool rrserver_rpc_request_is_secure(const char *origin,
                                    const char *correlation);
/* For script replies: require a live, authenticated admitted request and
 * return its mandatory encryption mode. Unknown/expired is not plaintext. */
bool rrserver_rpc_request_security(const char *origin,
   const char *correlation,uint64_t now_utc_ms,bool *secure);
typedef struct {
   uint64_t outbound_registered, outbound_completed;
   uint64_t outbound_rejected, outbound_expired;
   uint64_t outbound_send_failed;
   uint64_t inbound_accepted, inbound_rejected;
   size_t pending;
} rrserver_rpc_stats_t;
/* Snapshot only; no periodic broadcast or implicit live subscription. */
void rrserver_rpc_stats_snapshot(rrserver_rpc_stats_t *out);
size_t rrserver_rpc_pending_count(void);
void rrserver_rpc_pending_clear(void);
#endif
