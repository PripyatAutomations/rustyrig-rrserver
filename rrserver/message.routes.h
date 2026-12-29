/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RRSERVER_MESSAGE_ROUTES_H
#define RRSERVER_MESSAGE_ROUTES_H
#include <stdbool.h>
/* Called only on rrserver control/event-loop context. Both paths reconstruct
 * exact authorized pins from the current revisioned routing document.
 * Neither runs from an audio callback. */
/* Drop cached graph ownership; active dispatchers keep their snapshot
 * until returning. Safe on relay shutdown or explicit routing reset. */
void rrserver_message_routes_reset(void);
/* Control-thread, subscription-driven reciprocal pairing probes.
 * A live status is fresh ONLY after a signed RPC reply from the expected
 * peer; the editor must never infer it from a saved graph or mesh route.
 * Caller owns the status batch string (id=state; per pair). */
void rrserver_message_routes_status_probe(void);
char *rrserver_message_routes_status_batch(void);
#include <librustyrig/rpc.message.h>
void rrserver_message_routes_pair_response(
   const char *authenticated_origin,const rr_rpc_message_t *reply);
/* Authenticated, bounded pair handshake. Poll only for subscribed routing
 * viewers; probing never edits, starts media or grants a remote capability.
 * The server's signed relay calls ingest AFTER link-origin validation. */
void rrserver_message_routes_probe_poll(void);
bool rrserver_message_routes_probe_ingest(const char *origin,
                                          const char *topic,const char *body);
/* Caller frees returned summary; "id=state;" where state is
 * unwired/connecting/connected/disconnected. */
char *rrserver_message_routes_status_batch(void);
bool rrserver_message_routes_emit(const char *source_id,const char *body);
/* Send a bounded RPC request only through the named client block's single
 * explicitly wired outbound trunk. Correlation is registered before send;
 * incoming replies must match both authenticated peer and correlation.
 * Control thread only. This never enables arbitrary remote methods. */
bool rrserver_message_routes_rpc_request(const char *client_id,
   const char *method,const char *body,char correlation[37]);
unsigned rrserver_message_routes_ingest(const char *authenticated_origin,
                                       const char *topic,const char *body);
#endif
