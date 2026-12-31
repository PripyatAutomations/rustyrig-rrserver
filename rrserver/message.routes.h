/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RRSERVER_MESSAGE_ROUTES_H
#define RRSERVER_MESSAGE_ROUTES_H
#include <stdbool.h>
#include <librustyrig/message.route.h>
/* Called only on rrserver control/event-loop context. Both paths reconstruct
 * exact authorized pins from the current revisioned routing document.
 * Neither runs from an audio callback. */
/* Drop cached graph ownership; active dispatchers keep their snapshot
 * until returning. Safe on relay shutdown or explicit routing reset. */
void rrserver_message_routes_reset(void);
/* Control-thread, subscription-driven reciprocal pairing probes.
 * A live status is fresh only after an authenticated acknowledgement from
 * the configured peer, never from a saved graph or mesh route alone. */
/* Authenticated, bounded pair handshake. Poll only for subscribed routing
 * viewers; probing never edits, starts media or grants a remote capability.
 * The server's signed relay calls ingest AFTER link-origin validation. */
void rrserver_message_routes_probe_poll(void);
bool rrserver_message_routes_probe_ingest(const char *origin,
                                          const char *topic,const char *body);
/* Caller frees status summary: "id=message-state,audio-state;".
 * Message state is unwired/connecting/connected/disconnected and only
 * means authenticated control-plane probe health, never live PCM.
 * Audio state is off/pending/dual-pending/compatible/partial/unwired/
 * mismatch/invalid. Compatible requires reciprocal agreement on every
 * locally wired direction; partial means some, but not all, agree.
 * Neither status means that a media worker or stream is active. */
/* Candidate PCM media admission, not a start or TX/PTT grant.
 * Valid only while the routing revision, live peer, configured PCM cable
 * and fresh authenticated codec probe are unchanged. Media workers MUST
 * revalidate after reconnect / before activating either direction.
 * incoming=true is a remote PCM OUT -> local graph sink; false is a
 * local graph source -> remote PCM IN. Returns the validated profile,
 * authenticated peer UUID and circuit endpoint for a future media worker.
 * No media traffic is transported by this control-plane API. */
/* Preferred admission for independent LQ (hq=false) and HQ (hq=true).
 * Media workers recheck on every connect/reconnect before starting.
 * This does not authorize PTT or start transport. */
bool rrserver_message_routes_pcm_admit_lane(const char *block_id,
     bool incoming,bool hq,rr_remote_audio_profile_t *profile,
     char peer[37],char endpoint[65]);
/* Unqualified compatibility API is disabled for dual-lane configurations
 * because the caller has not identified which PCM clock it consumes. */
bool rrserver_message_routes_pcm_admit(const char *block_id,bool incoming,
                                      rr_remote_audio_profile_t *profile,
                                      char peer[37],char endpoint[65]);
char *rrserver_message_routes_status_batch(void);
bool rrserver_message_routes_emit(const char *source_id,const char *body);
bool rrserver_message_routes_emit_ex(const char *source_id,const char *body,
                                     bool secure);
/* Send a bounded RPC request only through the named client block's single
 * explicitly wired outbound trunk. Correlation is registered before send;
 * incoming replies must match both authenticated peer and correlation.
 * On queue failure routing.server.rpc.failed carries client, peer,
 * correlation and reason=send-failed; on expiry, routing.server.rpc.timeout
 * carries the same identity. A successful return proves enqueue only, NOT
 * remote delivery or execution. Control thread only. */
bool rrserver_message_routes_rpc_request(const char *client_id,
   const char *method,const char *body,char correlation[37]);
bool rrserver_message_routes_rpc_request_ex(const char *client_id,
   const char *method,const char *body,bool secure,char correlation[37]);
unsigned rrserver_message_routes_ingest(const char *authenticated_origin,
                                       const char *topic,const char *body);
unsigned rrserver_message_routes_ingest_ex(const char *authenticated_origin,
                 const char *topic,const char *body,bool secure);
#endif
