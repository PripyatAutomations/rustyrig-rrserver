//      This is part of rustyrig-fw. https://github.com/pripyatautomations/rustyrig-fw
//
// SPDX-License-Identifier: GPL-2.0-only
// Owner-directed application relay and demand-based branch subscriptions.
#ifndef RR_SERVER_RELAY_H
#define RR_SERVER_RELAY_H
#include <glib.h>
#include <librustyaxe/core.h>
bool rrserver_relay_proxy_tx_active(rrconn_t *client, const char *room, uint64_t at);
bool rrserver_relay_media_valid(rrconn_t *client, const char *uuid, unsigned stream);
bool rrserver_relay_media_stream_in_use(rrconn_t *client, unsigned stream);
/* Never instantiate a local voice graph for an authoritative remote room. */
bool rrserver_relay_room_is_remote(const char *room);
/* Mesh room voice: a local client's negotiated stream is bound to its
 * authenticated remote room owner and revoked on PART/disconnect. */
unsigned rrserver_relay_roomvoice_mapping(rrconn_t *client, const char *owner,
                                          const char *room, unsigned owner_stream, bool remove);
bool rrserver_relay_roomvoice_stream_in_use(rrconn_t *client, unsigned stream);
bool rrserver_relay_roomvoice_translate_reply(rrconn_t *client,
                                              const char *owner, const char *room, dict *reply);
bool rrserver_relay_roomvoice_incoming(rrconn_t *client,
                                      const void *frame, size_t bytes, unsigned stream);
bool rrserver_relay_remote_session_live(rrconn_t *client);

/* Borrowed user home-site name (UUID fallback for an unknown remote catalog). */
const char *rrserver_relay_client_server(const rrconn_t *client);
/* Owner-only authorization for authenticated remote file principals. */
bool rr_relay_remote_file_allowed(rrconn_t *client, const char *share, const char *operation);
/* End-to-end capabilities from the destination's accepted signed node
 * descriptor, never inferred from an intermediate hop. Borrowed string;
 * NULL means unavailable or not advertised. Main/core thread only. */
/* All rrserver nodes implement the complete signed baseline. These named
 * legacy tokens remain in the signed descriptor for existing consumers,
 * but are not feature-negotiation switches between full peers.
 * Future constrained LWP devices MUST explicitly negotiate a separate
 * signed protocol profile; absence of a feature list is never LWP. */
#define RR_NODE_PROFILE_FULL "rustyrig.full-v1"
#define RR_NODE_PROFILE_LWP "rustyrig.lwp-v1"
#define RR_NODE_CAP_FILES "relay.files-v1"
#define RR_NODE_CAP_SDR "relay.sdr-v1"
#define RR_NODE_CAP_SEALED "relay.sealed-rse1"
const char *rrserver_local_node_capabilities(void);
const char *rrserver_relay_node_capabilities(const char *node);
bool rrserver_relay_node_supports(const char *node, const char *feature);
/* Read only from locally admitted, signed owner node descriptor.
 * Exactly 32-byte canonical public keys; never trust packet-supplied keys. */
bool rrserver_relay_node_encryption_key(const char *node,
                                        unsigned char key[32]);
/* Site-authored, bounded, signed, hop-limited message. No arbitrary
 * command execution; receivers explicitly opt in and validate topics. */
bool rrserver_relay_node_message(const char *destination,
                                 const char *topic,const char *body);
/* Explicit confidentiality request. Until the signed recipient encryption
 * key exchange is active, secure=true must fail, NEVER send plaintext. */
bool rrserver_relay_node_message_ex(const char *destination,
                                    const char *topic,const char *body,
                                    bool secure);
void rrserver_relay_register_events(void);
void rrserver_relay_visit_sessions(void (*visit)(rrconn_t *, void *), void *data);
void rrserver_relay_poll(void);
/* Look up a client Ed25519 public key only in the accepted, origin-signed user directory. The home UUID, principal and key ID must all agree. */
bool rr_relay_client_key_lookup(const char *home_uuid, const char *principal, const char *key_id, unsigned char public_key[32]);

/* Local security telemetry: never sourced from untrusted peer claims. Count cryptographic verification independently of application admission. */
enum rr_mesh_verify_result {
   RR_MESH_VERIFY_VALID,
   RR_MESH_VERIFY_UNSIGNED,
   RR_MESH_VERIFY_INVALID,
   RR_MESH_VERIFY_UNTRUSTED,
   RR_MESH_VERIFY_REPLAY,
   RR_MESH_VERIFY_BAD_ROUTE
};
void rr_mesh_verify_record(const char *ingress, enum rr_mesh_verify_result result);
void rr_mesh_verify_profile_append(GString *report);

/* The last five-minute catalog sample is reused by the log and Explorer. Values are local to this process, never taken from an unauthenticated peer. */
typedef struct rr_catalog_profile_info {
   uint64_t sample_time, sample_seconds;
   uint64_t snapshots, queue_complete, ack_complete, ack_partial, ack_timeouts;
   uint64_t descriptors_received, descriptors_accepted, descriptors_rejected;
   uint64_t snapshot_build_us, max_build_us, ack_us, max_ack_us;
   uint64_t apply_us, max_apply_us, payload_bytes;
   uint64_t catalog_entries, pending_snapshots, pending_acks;
} rr_catalog_profile_info_t;
bool rr_relay_catalog_profile_summary(rr_catalog_profile_info_t *info);
/* Invalidate cached descriptors for a revoked peer identity. */
size_t rr_relay_catalog_revoke_signer(const char *owner, const char *public_key);
/* Forward original signed ownership statements without re-signing. */
void rr_relay_send_owned(const char *dest, const char *owner, const char *kind, dict *payload);
/* Pass remaining TTL when forwarding an existing signed envelope (-1 means new). */
void rr_relay_send_owned_ttl(const char *dest, const char *owner, const char *kind, dict *payload, int ttl);
#ifdef USE_PROFILING
/* Five-minute cumulative and interval catalog diagnostics; no wire changes. */
void rr_relay_catalog_profile_dump(void);
#endif
void rrserver_relay_fini(void);
void rrserver_relay_inventory(rrconn_t *client, const char *request);
void rrserver_relay_file_nodes(rrconn_t *client, const char *request_id);
void rrserver_relay_objects(rrconn_t *client, const char *request);
/* Collect relayed object descriptors for paced snapshot delivery (caller owns dicts). */
void rrserver_relay_objects_collect(GPtrArray *messages, const char *request);
char *rrserver_relay_remote_rooms(void);
char *rrserver_relay_servers(void);
/* Human-readable ownership and route tree for /list. */
char *rrserver_relay_room_tree(const char *local);
char *rrserver_relay_rooms(const char *local);
#endif
