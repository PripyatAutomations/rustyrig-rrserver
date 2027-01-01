//      This is part of rustyrig-fw. https://github.com/pripyatautomations/rustyrig-fw
//
// SPDX-License-Identifier: GPL-2.0-only
/* Application envelope routing, peer lifecycle and periodic reconciliation. */
#include "build_config.h"
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <glib.h>
#include <librustyaxe/transport.h>
#include <rrserver/relay.h>
#include <librustyrig/rpc.message.h>
#include "rpc.pending.h"
#include "rpc.services.h"
#include "message.routes.h"
#include <rrserver/connection.state.h>
#include <rrserver/media.direct.h>
#include <rrserver/media.h>
#include <rrserver/supervision.h>
#include <librrprotocol/ws.mediachan.h>
#include <librrprotocol/media.health.h>
#include <librrprotocol/server.events.h>
#include <librrprotocol/auth.h>
#include <librrprotocol/objects.h>
#include <librrprotocol/wire.h>
#include <rrserver/link.h>
#include <rrserver/identity.h>
#include <rrserver/ionosonde.cache.h>
#include <rrserver/resource.source-trust.h>
#include "mesh.seal.h"
#include <openssl/crypto.h>
#include <rrserver/revocation.h>
#include <rrserver/objects.h>
#include <rrserver/globalstate.h>
#include <rrserver/rig.registry.h>
#include <rrserver/rig.rooms.h>
#include <rrserver/database.h>
#include <rrserver/discovery.h>
extern struct GlobalState rig;
#include <rrserver/relay.internal.h>
#include <rrserver/relay.catalog.policy.h>
bool rr_relay_applying;
static bool rr_relay_initialized;
/* Control/event channel must stay small even if an authenticated peer
 * misbehaves. One bounded per-origin window, checked on the core thread.
 * Only 256 distinct live identities can consume receive-rate state. */
typedef struct {
   gint64 since;
   unsigned messages;
} node_event_quota_t;
static GHashTable *node_event_quotas;
static bool node_event_admit(const char *origin) {
   if(!origin || !*origin)return false;
   if(!node_event_quotas)
      node_event_quotas=g_hash_table_new_full(g_str_hash,g_str_equal,
                                               g_free,g_free);
   node_event_quota_t *q=g_hash_table_lookup(node_event_quotas,origin);
   if(!q) {
      if(g_hash_table_size(node_event_quotas)>=256u)return false;
      q=g_new0(node_event_quota_t,1);
      g_hash_table_insert(node_event_quotas,g_strdup(origin),q);
   }
   const gint64 now=g_get_monotonic_time();
   if(!q->since || now-q->since>=G_USEC_PER_SEC) {
      q->since=now;q->messages=0;
   }
   if(q->messages>=20u)return false;
   q->messages++;
   return true;
}
size_t rr_relay_subscription_count;
struct subscription *rr_relay_subscriptions;

/* A signed operation is distinct from the signed descriptor it changes. Relays forward the origin signature unchanged; only its owner can mint it. */
static GHashTable *catalog_mutations_seen;

/* Ingress peer is obtained from the authenticated link, never the claimed origin in a packet. Fixed-size counts and a bounded peer table prevent malicious
 * traffic from allocating unbounded security telemetry. */
typedef struct {
   guint64 totals[6];
   guint failures_window;
   gint64 window_started, last_alert;
} mesh_verify_peer_t;
static GHashTable *mesh_verify_peers;
static guint64 mesh_verify_totals[6];
static const char *const mesh_verify_names[] = {"valid", "unsigned", "invalid", "untrusted", "replay", "bad-route"};

void rr_mesh_verify_record(const char *ingress, enum rr_mesh_verify_result result) {
   if ((unsigned)result >= G_N_ELEMENTS(mesh_verify_totals)) {
      return;
   }
   mesh_verify_totals[result]++;

   if (!ingress || !*ingress) {
      return;
   }

   if (!mesh_verify_peers) {
      mesh_verify_peers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
   }
   mesh_verify_peer_t *peer = g_hash_table_lookup(mesh_verify_peers, ingress);

   if (!peer) {
      if (g_hash_table_size(mesh_verify_peers) >= 256) {
         return;
      }
      peer = g_new0(mesh_verify_peer_t, 1);
      g_hash_table_insert(mesh_verify_peers, g_strdup(ingress), peer);
   }
   peer->totals[result]++;

   if (result == RR_MESH_VERIFY_VALID) {
      return;
   }
   gint64 now = g_get_monotonic_time();

   if (!peer->window_started || now - peer->window_started >= 60 * G_USEC_PER_SEC) {
      peer->window_started = now;
      peer->failures_window = 0;
   }

   if (peer->failures_window < G_MAXUINT) {
      peer->failures_window++;
   }

   /* Warn on 10+ rejected packets per minute, once per minute per ingress. Do not automatically disconnect based on potentially induced failures. */
   if (peer->failures_window >= 10 && (!peer->last_alert || now - peer->last_alert >= 60 * G_USEC_PER_SEC)) {
      peer->last_alert = now;
      Log(LOG_WARN, "mesh.security", "ALERT: excessive signature/identity failures from authenticated ingress %s: %u in last 60s (last=%s)", ingress,
          peer->failures_window, mesh_verify_names[result]);
   }
}

void rr_mesh_verify_profile_append(GString *report) {
   if (!report) {
      return;
   }
   g_string_append(report, "\n  mesh signature verification (cumulative, local):");

   for (unsigned i = 0; i < G_N_ELEMENTS(mesh_verify_totals); ++i) {
      g_string_append_printf(report, " %s=%llu", mesh_verify_names[i], (unsigned long long)mesh_verify_totals[i]);
   }

   if (!mesh_verify_peers) {
      return;
   }
   GHashTableIter iter;
   gpointer key, value;
   g_hash_table_iter_init(&iter, mesh_verify_peers);
   while (g_hash_table_iter_next(&iter, &key, &value)) {
      const mesh_verify_peer_t *peer = value;
      guint64 failed = 0;

      for (unsigned i = 1; i < G_N_ELEMENTS(peer->totals); ++i) {
         failed += peer->totals[i];
      }

      if (!failed) {
         continue;
      }
      g_string_append_printf(report, "\n    ingress=%s valid=%llu unsigned=%llu invalid=%llu untrusted=%llu replay=%llu bad-route=%llu", (const char *)key,
                             (unsigned long long)peer->totals[0], (unsigned long long)peer->totals[1], (unsigned long long)peer->totals[2],
                             (unsigned long long)peer->totals[3], (unsigned long long)peer->totals[4], (unsigned long long)peer->totals[5]);
   }
}

static bool catalog_mutation_fresh(dict *d, const char *owner) {
   if (strcmp(dict_get(d, "identity.operation", ""), "catalog-remove")) {
      return false;
   }
   const char *nonce = dict_get(d, "identity.nonce", "");
   const char *stamp = dict_get(d, "identity.timestamp", "");

   if (strlen(nonce) != 36 || !g_uuid_string_is_valid(nonce) || !*stamp) {
      return false;
   }
   char *end = NULL;
   gint64 timestamp = g_ascii_strtoll(stamp, &end, 10);
   gint64 current = (gint64)time(NULL);

   if (!end || *end || timestamp < current - 300 || timestamp > current + 300) {
      return false;
   }
#ifdef USE_SQLITE

   /* A durable replay journal survives restarts. An INSERT is atomic and a duplicate nonce can never authorize a second mutation. Fail closed on read-only,
    * unavailable, or otherwise broken storage. */
   if (!masterdb || sqlite3_exec(masterdb,
                                 "CREATE TABLE IF NOT EXISTS mesh_catalog_mutations ("
                                 "domain TEXT NOT NULL, owner_uuid TEXT NOT NULL, nonce TEXT NOT NULL,"
                                 "issued_at INTEGER NOT NULL,"
                                 "PRIMARY KEY(domain,owner_uuid,nonce))",
                                 NULL, NULL, NULL) != SQLITE_OK) {
      return false;
   }
   sqlite3_stmt *insert = NULL;
   const char *sql = "INSERT INTO mesh_catalog_mutations (domain,owner_uuid,nonce,issued_at)"
                     " VALUES(?1,?2,?3,?4)";

   if (sqlite3_prepare_v2(masterdb, sql, -1, &insert, NULL) != SQLITE_OK) {
      return false;
   }
   sqlite3_bind_text(insert, 1, cfg_get("domain"), -1, SQLITE_TRANSIENT);
   sqlite3_bind_text(insert, 2, owner, -1, SQLITE_TRANSIENT);
   sqlite3_bind_text(insert, 3, nonce, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int64(insert, 4, timestamp);
   bool inserted = sqlite3_step(insert) == SQLITE_DONE;
   sqlite3_finalize(insert);

   if (!inserted) {
      return false;
   }
   /* Retain beyond both sides of the accepted clock-skew window. */
   static gint64 last_prune;

   if (current - last_prune >= 600) {
      sqlite3_stmt *prune = NULL;

      if (sqlite3_prepare_v2(masterdb, "DELETE FROM mesh_catalog_mutations WHERE issued_at < ?1", -1, &prune, NULL) == SQLITE_OK) {
         sqlite3_bind_int64(prune, 1, current - 900);
         sqlite3_step(prune);
      }
      sqlite3_finalize(prune);
      last_prune = current;
   }

   return true;
#else

   if (!catalog_mutations_seen) {
      catalog_mutations_seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
   }
   char *key = g_strdup_printf("%s:%s", owner, nonce);

   if (g_hash_table_contains(catalog_mutations_seen, key)) {
      g_free(key);

      return false;
   }

   /* Bound memory; conservative rollover may allow an old nonce while still within its five-minute timestamp window. Persistent replay journals follow. */
   if (g_hash_table_size(catalog_mutations_seen) >= 32768) {
      g_hash_table_remove_all(catalog_mutations_seen);
   }
   g_hash_table_add(catalog_mutations_seen, key);

   return true;
#endif
}

/* PTT is carried in the existing CAT or generic property request schema.
 * This helper only recognizes an explicit PTT mutation: it never assumes
 * that unrelated commands, replies or room-voice talk events key a rig. */
static bool relay_ptt_request(dict *message, bool *enabled) {
   if (!message || !enabled) return false;
   const char *family=dict_get(message,"msg.type","");
   if (!strcmp(family,"cat") &&
       !strcmp(dict_get(message,"cat.cmd",""),"ptt")) {
      *enabled=dict_get_bool(message,"cat.ptt",false);
      return true;
   }
   if (!strcmp(family,"property") &&
       !strcmp(dict_get(message,"property.cmd",""),"set") &&
       !strcmp(dict_get(message,"property.name",""),"ptt")) {
      *enabled=dict_get_bool(message,"property.value",false);
      return true;
   }
   return false;
}
/* PTT request/rejection correlation on transit nodes. Reply envelopes
 * reverse origin and destination; the relay session ID stays unchanged.
 * Keep this bounded and short-lived: no payloads, credentials or audio. */
typedef struct {
   bool state;
   gint64 when_us;
   char room[128];
} relay_ptt_trace_t;
static GHashTable *relay_ptt_traces;
static char *relay_ptt_trace_key(const char *request_origin,
                                const char *request_dest,const char *session) {
   return g_strdup_printf("%s/%s/%s",request_origin?request_origin:"",
                          request_dest?request_dest:"",session?session:"");
}
static void relay_ptt_trace_save(const char *origin,const char *destination,
                                 const char *session,dict *message) {
   bool on=false;
   if (!relay_ptt_request(message,&on) || !origin || !destination ||
       !session || !*session) return;
   if (!relay_ptt_traces)
      relay_ptt_traces=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
   gint64 at=g_get_monotonic_time();
   GHashTableIter iter;gpointer key,value;
   g_hash_table_iter_init(&iter,relay_ptt_traces);
   while(g_hash_table_iter_next(&iter,&key,&value)) {
      relay_ptt_trace_t *old=value;
      if(at-old->when_us>30*G_USEC_PER_SEC)
         g_hash_table_iter_remove(&iter);
   }
   if (g_hash_table_size(relay_ptt_traces)>=256)
      g_hash_table_remove_all(relay_ptt_traces);
   relay_ptt_trace_t *trace=g_new0(relay_ptt_trace_t,1);
   trace->state=on;trace->when_us=at;
   g_strlcpy(trace->room,rr_relay_message_room(message)?
             rr_relay_message_room(message):"",sizeof(trace->room));
   g_hash_table_replace(relay_ptt_traces,
                        relay_ptt_trace_key(origin,destination,session),trace);
}
static void relay_ptt_trace_reply(const char *reply_origin,const char *reply_dest,
                                  const char *session,dict *reply,
                                  const char *ingress,const char *next,bool delivered) {
   if (!relay_ptt_traces || !reply || !session) return;
   char *key=relay_ptt_trace_key(reply_dest,reply_origin,session);
   relay_ptt_trace_t *trace=g_hash_table_lookup(relay_ptt_traces,key);
   if (trace && g_get_monotonic_time()-trace->when_us<=30*G_USEC_PER_SEC &&
       !strcmp(dict_get(reply,"msg.type",""),"error")) {
      char dest_label[192],source_label[192],ingress_label[192],next_label[192];
      const bool local_reply=rr_relay_local_owner(reply_dest);
      Log(LOG_WARN,"relay.ptt",
          "%s PTT %s rejection: relay-status=%s room=%s rejected-by=%s return-to=%s ingress=%s next-hop=%s session=%s reason=%.200s",
          local_reply?"Received remote":"Forwarded",
          trace->state?"ON":"OFF",
          local_reply?"received":delivered?"sent":"FAILED",
          *trace->room?trace->room:"(unknown)",
          rrserver_links_format_node(reply_origin,source_label,sizeof(source_label)),
          rrserver_links_format_node(reply_dest,dest_label,sizeof(dest_label)),
          rrserver_links_format_node(ingress,ingress_label,sizeof(ingress_label)),
          next?rrserver_links_format_node(next,next_label,sizeof(next_label)):"(unreachable)",
          session,dict_get(reply,"error.msg","(no reason supplied)"));
      g_hash_table_remove(relay_ptt_traces,key);
   }
   g_free(key);
}
/* Send a link envelope, adding the authenticated origin IP for requests. */
bool rr_relay_packet(const char *dest, const char *kind, const char *session, const char *username, dict *payload) {
   if (!strcmp(kind, "request")) {
      /* A client must never inject identity.* claims that become server-signed authority. Strip every such field, not just the known signature keys. */
      GPtrArray *injected = g_ptr_array_new_with_free_func(g_free);
      int rank = 0;
      const char *field;
      char *value;
      while ((rank = dict_enumerate(payload, rank, &field, &value)) >= 0) {
         if (g_str_has_prefix(field, "identity.")) {
            g_ptr_array_add(injected, g_strdup(field));
         }
      }

      for (guint i = 0; i < injected->len; i++) {
         dict_del(payload, g_ptr_array_index(injected, i));
      }

      g_ptr_array_free(injected, TRUE);
      /* Referral hint supplied by the authenticated origin, never by client JSON. */
      dict_del(payload, "relay.ip");

      for (struct relay_client *c = rr_relay_clients; c; c = c->next) {
         if (session && !strcmp(c->id, session)) {
            if (*c->client->user_ip) {
               dict_add(payload, "relay.ip", c->client->user_ip);
            }
            break;
         }
      }
   }
   /* Sign all commands and replies end-to-end. Relays cannot change their content, destination, identity, authenticated user or session token. */
   dict *signed_reply = NULL;

   if (!strcmp(kind, "request") || !strcmp(kind, "reply") || !strcmp(kind, "subscribe") || !strcmp(kind, "unsubscribe") || !strcmp(kind, "state") ||
       !strcmp(kind, "close") || !strcmp(kind, "node-event") || !strcmp(kind, "identity-revocation-ack") || !strcmp(kind, "ttl-exceeded")) {
      signed_reply = dict_clone(payload);

      if (!signed_reply || !rr_identity_public_base64()) {
         dict_free(signed_reply);
         Log(LOG_WARN, "mesh.control", "Unable to sign relay %s", kind);

         return false;
      }
      dict_add(signed_reply, "identity.owner", rrserver_links_node());
      dict_add(signed_reply, "identity.domain", cfg_get("domain"));
      dict_add(signed_reply, "identity.public-key", rr_identity_public_base64());
      dict_add(signed_reply, "identity.scheme", "ed25519-catalog-v1");
      char operation[96];
      snprintf(operation, sizeof(operation), "relay-%s", kind);
      dict_add(signed_reply, "identity.operation", operation);
      dict_add(signed_reply, "identity.session", session ? session : "");
      dict_add(signed_reply, "identity.destination", dest ? dest : "");
      dict_add(signed_reply, "identity.username", username ? username : "");
      char stamped[32];
      snprintf(stamped, sizeof(stamped), "%lld", (long long)time(NULL));
      char *nonce = g_uuid_string_random();

      if (!nonce) {
         dict_free(signed_reply);

         return false;
      }
      dict_add(signed_reply, "identity.timestamp", stamped);
      dict_add(signed_reply, "identity.nonce", nonce);
      g_free(nonce);

      if (!rr_identity_sign_catalog(signed_reply)) {
         dict_free(signed_reply);

         return false;
      }
      payload = signed_reply;
   }
   char *json = dict2json(payload);
   dict *d = dict_new();

   if (!d || !json) {
      dict_free(signed_reply);
      dict_free(d);
      free(json);

      return false;
   }
   dict_add(d, "op", "link.application");
   dict_add(d, "node", rrserver_links_node());
   dict_add(d, "dest", dest);
   dict_add(d, "kind", kind);
   dict_add(d, "session", session ? session : "");
   dict_add(d, "username", username ? username : "");
   dict_add(d, "payload", json);
   bool ok = rrserver_links_send(dest, d);
   dict_free(d);
   dict_free(signed_reply);
   free(json);

   return ok;
}

/* Canonical site-originated event transport. Each packet is signed by
 * rr_relay_packet and carries the existing hop-limited envelope. Sending
 * must be called on the server's link/event-loop context, not a DSP worker.
 * There is deliberately no RPC/remote-command dispatch here. */
/* The same length-framed context is constructed only at the verified
 * originating server and the final destination; relays cannot alter it.
 * Keys and destination are authenticated by the signed node catalog. */
static char *node_seal_context(const char *origin,const char *dest,
                               const char *topic,const char *key_b64) {
   if(!origin || !dest || !topic || !key_b64)return NULL;
   return g_strdup_printf("rustyrig.node-event.rse1|%zu:%s|%zu:%s|%zu:%s|%zu:%s",
      strlen(origin),origin,strlen(dest),dest,
      strlen(topic),topic,strlen(key_b64),key_b64);
}
/* Confidential relay admin requests preserve the original signed principal,
 * destination and session. Hop servers see only their signed routing envelope
 * and deadline; encrypted JSON is opened at the final destination. */
static char *relay_seal_context(const char *origin,const char *dest,
                               const char *kind,const char *session,
                               const char *username,const char *key_b64) {
   if(!origin || !dest || !kind || !key_b64)return NULL;
   if(!session)session="";
   if(!username)username="";
   return g_strdup_printf("rustyrig.relay.rse1|%zu:%s|%zu:%s|%zu:%s|%zu:%s|%zu:%s|%zu:%s",
      strlen(origin),origin,strlen(dest),dest,strlen(kind),kind,
      strlen(session),session,strlen(username),username,
      strlen(key_b64),key_b64);
}
bool rr_relay_packet_ex(const char *dest,const char *kind,
                        const char *session,const char *username,
                        dict *payload,bool secure) {
   if(!secure)return rr_relay_packet(dest,kind,session,username,payload);
   if(!dest || !kind || !payload ||
      (strcmp(kind,"request") && strcmp(kind,"reply")))return false;
   uint8_t recipient[32]={0},blob[RR_MESH_SEAL_MAX_PLAIN+RR_MESH_SEAL_OVERHEAD];
   size_t sealed_len=0;
   bool ok=rrserver_relay_node_encryption_key(dest,recipient);
   char *key_b64=ok?g_base64_encode(recipient,32):NULL;
   char *aad=key_b64?relay_seal_context(rrserver_links_node(),dest,kind,
                                        session,username,key_b64):NULL;
   dict *clear=dict_clone(payload);
   /* A signed relay must never launder client-authored identity assertions. */
   if(clear) {
      GPtrArray *bad=g_ptr_array_new_with_free_func(g_free);
      int at=0;const char *field;char *value;
      while((at=dict_enumerate(clear,at,&field,&value))>=0)
         if(g_str_has_prefix(field,"identity.") ||
            !strcmp(field,"relay.sealed") || !strcmp(field,"relay.ip"))
            g_ptr_array_add(bad,g_strdup(field));
      for(guint i=0;i<bad->len;i++)
         dict_del(clear,g_ptr_array_index(bad,i));
      g_ptr_array_free(bad,TRUE);
   }
   char *json=clear?dict2json(clear):NULL;
   dict *outer=dict_new();
   ok=ok && aad && json && outer && strlen(json)<=RR_MESH_SEAL_MAX_PLAIN &&
      rr_mesh_seal_encrypt(recipient,aad,strlen(aad),json,strlen(json),
                           blob,sizeof(blob),&sealed_len);
   char *b64=ok?g_base64_encode(blob,sealed_len):NULL;
   ok=b64 && strlen(b64)<=4096u;
   if(ok) {
      dict_add(outer,"relay.encryption","rse1");
      dict_add(outer,"relay.ciphertext",b64);
      if(!strcmp(kind,"request"))
         dict_add(outer,"relay.deadline",dict_get(payload,"relay.deadline",""));
      ok=rr_relay_packet(dest,kind,session,username,outer);
   }
   g_free(b64);
   dict_free(outer);
   dict_free(clear);
   free(json);
   g_free(aad);
   g_free(key_b64);
   OPENSSL_cleanse(blob,sizeof(blob));
   OPENSSL_cleanse(recipient,sizeof(recipient));
   return ok;
}
/* Only call AFTER verifying the Ed25519 origin signature and replay nonce.
 * The signed outer envelope binds routing metadata to the ciphertext. */
static dict *relay_seal_open(dict *signed_payload,const char *origin,
                             const char *dest,const char *kind,
                             const char *session,const char *username) {
   if(!signed_payload || strcmp(dict_get(signed_payload,"relay.encryption",""),
                                "rse1"))return NULL;
   const char *encoded=dict_get(signed_payload,"relay.ciphertext","");
   size_t n=strlen(encoded);
   if(!n || n>4096 || (n&3u))return NULL;
   gsize length=0;
   guchar *wire=g_base64_decode(encoded,&length);
   char *canonical=wire?g_base64_encode(wire,length):NULL;
   const char *key=rr_mesh_seal_identity_public_base64();
   char *aad=key?relay_seal_context(origin,dest,kind,session,username,key):NULL;
   uint8_t plain[RR_MESH_SEAL_MAX_PLAIN+1u]={0};
   size_t written=0;
   bool valid=wire && canonical && !strcmp(canonical,encoded) && aad &&
      rr_mesh_seal_identity_decrypt(aad,strlen(aad),wire,length,
                    plain,RR_MESH_SEAL_MAX_PLAIN,&written) &&
      written<=RR_MESH_SEAL_MAX_PLAIN &&
      !memchr(plain,0,written) &&
      g_utf8_validate((char *)plain,written,NULL);
   dict *result=NULL;
   if(valid) {
      plain[written]=0;
      result=json2dict((char *)plain);
      if(result && !strcmp(kind,"request")) {
         const char *outer_deadline=dict_get(signed_payload,"relay.deadline","");
         if(strcmp(dict_get(result,"relay.deadline",""),outer_deadline)) {
            dict_free(result);
            result=NULL;
         }
      }
   }
   OPENSSL_cleanse(plain,sizeof(plain));
   g_free(aad);
   g_free(canonical);
   g_free(wire);
   return result;
}
bool rrserver_relay_node_message_ex(const char *dest,
                                    const char *topic,const char *body,
                                    bool secure) {
   if(!dest || !topic || !body || !rr_object_uuid_valid(dest) ||
      !strcmp(dest,rrserver_links_node()?rrserver_links_node():"") ||
      !rrserver_links_route(dest) ||
      !g_str_has_prefix(topic,"user.") ||
      strlen(topic)<6u || strlen(topic)>96u || strlen(body)>4096u)
      return false;
   for(const char *p=topic;*p;p++)
      if(!g_ascii_isalnum(*p) && *p!='.' && *p!='_' && *p!='-')
         return false;
   dict *d=dict_new();
   if(!d)return false;
   dict_add(d,"node.topic",topic);
   if(secure) {
      uint8_t recipient[32]={0},blob[RR_MESH_SEAL_MAX_PLAIN+RR_MESH_SEAL_OVERHEAD];
      size_t n=0;
      bool ok=rrserver_relay_node_encryption_key(dest,recipient);
      if(!ok)
         Log(LOG_WARN,"mesh.security",
             "Secure MESSAGE/RPC not sent to %s: destination encryption key unavailable",dest);
      char *key_b64=ok?g_base64_encode(recipient,32):NULL;
      char *aad=key_b64?node_seal_context(rrserver_links_node(),dest,
                                            topic,key_b64):NULL;
      ok=ok && aad && strlen(body)<=RR_MESH_SEAL_MAX_PLAIN &&
         rr_mesh_seal_encrypt(recipient,aad,strlen(aad),
              body,strlen(body),blob,sizeof(blob),&n);
      char *ciphertext=ok?g_base64_encode(blob,n):NULL;
      /* Bound the wire size before signing. No plaintext fallback. */
      ok=ciphertext && strlen(ciphertext)<=4096u;
      if(!ok && key_b64)
         Log(LOG_WARN,"mesh.security",
             "Secure MESSAGE/RPC not sent to %s: encryption failed or payload exceeds wire limit",dest);
      if(ok) {
         dict_add(d,"node.encryption","rse1");
         dict_add(d,"node.body",ciphertext);
      }
      g_free(ciphertext);
      g_free(key_b64);
      g_free(aad);
      OPENSSL_cleanse(recipient,sizeof(recipient));
      OPENSSL_cleanse(blob,sizeof(blob));
      if(!ok) {dict_free(d);return false;}
   } else dict_add(d,"node.body",body);
   const bool sent=rr_relay_packet(dest,"node-event","",NULL,d);
   dict_free(d);
   return sent;
}
bool rrserver_relay_node_message(const char *dest,
                                 const char *topic,const char *body) {
   return rrserver_relay_node_message_ex(dest,topic,body,false);
}

/* Forward a link payload while retaining its authoritative owner. */
void rr_relay_send_owned_ttl(const char *dest, const char *owner, const char *kind, dict *payload, int ttl) {
   dict *mutation = NULL;

   if (!strcmp(kind, "catalog-remove") && rr_relay_local_owner(owner)) {
      mutation = dict_clone(payload);

      if (!mutation) {
         return;
      }
      dict_del(mutation, "identity.signature");
      dict_add(mutation, "identity.operation", "catalog-remove");
      char *nonce = g_uuid_string_random();
      char stamp[32];
      snprintf(stamp, sizeof(stamp), "%lld", (long long)time(NULL));
      dict_add(mutation, "identity.nonce", nonce);
      dict_add(mutation, "identity.timestamp", stamp);
      g_free(nonce);

      if (!rr_identity_sign_catalog(mutation)) {
         dict_free(mutation);

         return;
      }
      payload = mutation;
   }

   /* All outbound catalog paths, including forwarded deltas and removals, share the same strict enforcement. */
   if (!strcmp(kind, "catalog") || !strcmp(kind, "catalog-remove")) {
      if (!dict_get(payload, "identity.signature", NULL)) {
         Log(LOG_WARN, "mesh.identity", "Blocked unsigned %s from %s toward %s", kind, owner, dest);
         dict_free(mutation);

         return;
      }
   }
   char *json = dict2json(payload);
   dict *d = dict_new();

   if (!d || !json) {
      dict_free(d);
      free(json);
      dict_free(mutation);

      return;
   }
   dict_add(d, "op", "link.application");
   dict_add(d, "node", owner);
   dict_add(d, "dest", dest);
   dict_add(d, "kind", kind);
   dict_add(d, "session", "");
   dict_add(d, "username", !strcmp(kind, "state") ? owner : "");
   dict_add(d, "payload", json);

   if (ttl >= 0) {
      char hop_budget[4];
      snprintf(hop_budget, sizeof(hop_budget), "%d", ttl);
      dict_add(d, "ttl", hop_budget);
   }
   rrserver_links_send(dest, d);
   dict_free(d);
   free(json);
   dict_free(mutation);
}

void rr_relay_send_owned(const char *dest, const char *owner, const char *kind, dict *payload) {
   rr_relay_send_owned_ttl(dest, owner, kind, payload, -1);
}

/* File operations use correlated results, never generic chat errors, so transfers fail immediately rather than waiting for the client timeout. */
static void linked_file_error(rrconn_t *client, dict *request, const char *reason) {
   dict *reply = dict_new();

   if (!reply) {
      return;
   }
   dict_add(reply, "msg.type", "file");
   dict_add(reply, "file.cmd", "result");
   dict_add(reply, "file.path", dict_get(request, "file.path", "/"));
   dict_add(reply, "request.id", dict_get(request, "request.id", ""));
   dict_add(reply, "file.error", reason);
   ws_send_dict(NULL, client, reply, WEBSOCKET_OP_TEXT);
   dict_free(reply);
}

/* Allow only supported client operations onto the application relay. */
bool rr_relay_permitted_message(dict *d) {
   const char *family = dict_get(d, "msg.type", ""), *cmd = dict_get(d, "talk.cmd", "");

   if (!strcmp(family, "file")) {
      const char *op = dict_get(d, "file.cmd", "");

      return !strcmp(op, "list") || !strcmp(op, "read") || !strcmp(op, "begin") || !strcmp(op, "chunk") || !strcmp(op, "commit") || !strcmp(op, "cancel") ||
             !strcmp(op, "mkdir") || !strcmp(op, "delete") || !strcmp(op, "rename");
   }

   if (!strcmp(family, "cat")) {
      return true;
   }

   if (!strcmp(family, "sdr")) {
      const char *op = dict_get(d, "sdr.cmd", "");
      return !strcmp(op, "slices-list") || !strcmp(op, "request-slice") || !strcmp(op, "tune");
   }

   if (!strcmp(family, "roomvoice")) {
      const char *op = dict_get(d, "roomvoice.cmd", "");
      return !strcmp(op, "join") || !strcmp(op, "leave") ||
             !strcmp(op, "talk") || !strcmp(op, "status") ||
             !strcmp(op, "frame");
   }

   if (!strcmp(family, "media")) {
      const char *cmd = dict_get(d, "media.cmd", "");

      return !strcmp(cmd, "subscribe") || !strcmp(cmd, "unsubscribe") || !strcmp(cmd, "codec") || !strcmp(cmd, "frame") || !strcmp(cmd, "feedback");
   }

   if (!strcmp(family, "property")) {
      return !strcmp(dict_get(d, "property.cmd", ""), "set") || !strcmp(dict_get(d, "property.cmd", ""), "read") ||
             !strcmp(dict_get(d, "property.cmd", ""), "menu-set");
   }

   return !strcmp(family, "talk") &&
          (!strcmp(cmd, "join") || !strcmp(cmd, "part") || !strcmp(cmd, "msg") || !strcmp(cmd, "typing") || !strcmp(cmd, "topic") || !strcmp(cmd, "mode") || !strcmp(cmd, "supervise"));
}

/* Intercept commands for remote rooms and route through their catalog owner. */
static void route_request(const char *event, const void *data, size_t length, rrconn_t *client, void *user) {
   (void)event;
   (void)user;

   if (length != sizeof(rr_server_io_t) || !client || rr_relay_applying || rr_relay_remote_for(client)) {
      return;
   }
   rr_server_io_t *io = (rr_server_io_t *)data;

   /* RR_SERVER_SEND_EVENT runs for server-to-client replies as well as client-originated relay commands. Property descriptor/state/changed and media
    * discovery/subscription replies can reference a remote room, but must be delivered locally, never interpreted as outbound relay requests. Previously these
    * were marked handled with result=false, silently dropping the replies and flooding the log. */
   const char *family = dict_get(io->message, "msg.type", "");

   if ((!strcmp(family, "property") || !strcmp(family, "media")) && !rr_relay_permitted_message(io->message)) {
      return;
   }

   /* Cluster SDR commands target the node owning the signed USB service,
    * not whichever relay happens to display the hardware in its inventory. */
   if (!strcmp(family, "sdr")) {
      const char *dest = dict_get(io->message, "sdr.owner", "");
      const char *sdr_room = dict_get(io->message, "sdr.room", "");
      struct catalog *sdr_catalog = *sdr_room ? rr_relay_room_catalog(sdr_room) : NULL;
      if (!*dest && sdr_catalog) {
         dest = sdr_catalog->owner;
      }
      if (!*dest) {
         return;
      }
      if (rr_relay_local_owner(dest)) {
         return;
      }
      io->handled = true;
      struct catalog *node = rr_relay_find_catalog(dest);
      bool allowed = client->authenticated && client->user && rr_relay_permitted_message(io->message) &&
                     has_priv(client->user->uid, "websdr.connect|websdr.admin|admin|owner|superadmin") && rr_object_uuid_valid(dest) && node &&
                     !strcmp(node->owner, dest) && !strcmp(dict_get(node->descriptor, "object.type", ""), "node") && rrserver_links_route(dest);
      const char *serial = NULL;
      const char *op = dict_get(io->message, "sdr.cmd", "");
      GKeyFile *kf = NULL;
      if (!strcmp(op, "slices-list")) {
         serial = dict_get(io->message, "sdr.data", "");
      } else if (!strcmp(op, "request-slice")) {
         kf = g_key_file_new();
         if (g_key_file_load_from_data(kf, dict_get(io->message, "sdr.data", ""), -1, G_KEY_FILE_NONE, NULL)) {
            serial = g_key_file_get_value(kf, "sdr", "serial", NULL);
         }
      }
      if (serial) {
         bool found = false;
         for (struct catalog *c = rr_relay_catalogs; c; c = c->next) {
            if (!strcmp(c->owner, dest) && !strcmp(dict_get(c->descriptor, "inventory.kind", ""), "sdr-device") &&
                !strcmp(dict_get(c->descriptor, "inventory.serial", ""), serial)) {
               found = true;
               break;
            }
         }
         allowed = allowed && found;
      }
      if (!strcmp(op, "slices-list") || !strcmp(op, "request-slice")) {
         allowed = allowed && serial && *serial;
      }
      if (!strcmp(op, "tune") && *sdr_room) {
         allowed = allowed && sdr_catalog && !strcmp(sdr_catalog->owner, dest) && ws_client_in_room(client, sdr_room);
      }
      if (kf) {
         if (serial && !strcmp(op, "request-slice")) {
            g_free((void *)serial);
         }
         g_key_file_unref(kf);
      }
      if (!allowed) {
         ws_send_error(client, "Cluster SDR owner unavailable, untrusted or operation denied");
         return;
      }
      if (!rrserver_relay_node_supports(dest, RR_NODE_CAP_SDR)) {
         ws_send_error(client, "Unsupported operation: destination does not advertise cluster SDR support");
         return;
      }
      struct relay_client *origin = rr_relay_client_for(client, true);
      dict *request = origin ? dict_clone(io->message) : NULL;
      if (request) {
         dict_add(request, "sdr.owner", dest);
         dict_add_ulong(request, "relay.deadline", time(NULL) + 30);
      }
      io->result = request && rr_relay_packet(dest, "request", origin->id, client->user->name, request);
      dict_free(request);
      if (!io->result) {
         ws_send_error(client, "Unable to reach owning Cluster SDR server");
      }
      return;
   }

   if (!strcmp(dict_get(io->message, "msg.type", ""), "talk") && !strcmp(dict_get(io->message, "talk.cmd", ""), "users")) {
      io->handled = true;
      io->result = true;

      if (client->authenticated) {
         rr_relay_send_users(client, dict_get(io->message, "talk.target", NULL));
      }

      return;
   }

   /* /@<owner-node-uuid>/share/path is a virtual file namespace. The remote filesystem only ever sees /share/path. No room membership is necessary, but the
    * owner must authenticate the callsign itself. */
   if (!strcmp(dict_get(io->message, "msg.type", ""), "file")) {
      const char *path = dict_get(io->message, "file.path", "");

      if (strncmp(path, "/@", 2)) {
         return; /* Local shares stay local. */
      }
      const char *end = strchr(path + 2, '/');
      size_t n = end ? (size_t)(end - path - 2) : strlen(path + 2);
      char owner[37];

      if (n != 36) {
         io->handled = true;
         linked_file_error(client, io->message, "Invalid linked share owner");

         return;
      }
      memcpy(owner, path + 2, n);
      owner[n] = 0;
      struct catalog *node = rr_relay_find_catalog(owner);
      io->handled = true;

      if (!client->authenticated || !client->user || !node || strcmp(dict_get(node->descriptor, "object.type", ""), "node") || strcmp(node->owner, owner) ||
          rr_relay_local_owner(owner) || !rrserver_links_route(owner) || !rr_relay_permitted_message(io->message)) {
         linked_file_error(client, io->message, "Linked file owner unavailable or operation denied");

         return;
      }
      if (!rrserver_relay_node_supports(owner, RR_NODE_CAP_FILES)) {
         linked_file_error(client, io->message, "Unsupported operation: destination does not advertise linked file support");
         return;
      }
      dict *request = dict_clone(io->message);

      if (!request) {
         return;
      }
      dict_add(request, "file.path", end ? end : "/");
      const char *dest = dict_get(request, "file.dest", NULL);

      if (dest) {
         char prefix[40];
         snprintf(prefix, sizeof(prefix), "/@%s", owner);

         if (strncmp(dest, prefix, strlen(prefix)) || (dest[strlen(prefix)] != '/' && dest[strlen(prefix)] != 0)) {
            dict_free(request);
            linked_file_error(client, io->message, "Cross-server file moves are not allowed");

            return;
         }
         char *local_dest = strdup(dest[strlen(prefix)] ? dest + strlen(prefix) : "/");

         if (!local_dest) {
            dict_free(request);

            return;
         }
         dict_add(request, "file.dest", local_dest);
         free(local_dest);
      }
      struct relay_client *origin = rr_relay_client_for(client, true);

      if (origin) {
         dict_add_ulong(request, "relay.deadline", now + 30);
         io->result = rr_relay_packet(owner, "request", origin->id, client->user->name, request);
      }

      if (!io->result) {
         linked_file_error(client, io->message, "Linked file owner unreachable");
      }
      dict_free(request);

      return;
   }

   /* Admin commands target exactly one node; '*' belongs to grant subject_host matching, never to command routing. */
   if (!strcmp(dict_get(io->message, "msg.type", ""), "talk") && !strcmp(dict_get(io->message, "talk.cmd", ""), "admin") &&
       *dict_get(io->message, "talk.server", "")) {
      const char *dest = dict_get(io->message, "talk.server", "");
      /* The mesh selector also lists the node hosting this connection.
       * Local administration must use the normal authenticated handler,
       * not a self-relay (which has no remote route/session). */
      if (rr_object_uuid_valid(dest) && rr_relay_local_owner(dest)) {
         return;
      }
      io->handled = true;

      if (!client->authenticated || !client->user || !has_priv(client->user->uid, "admin|owner") || !rr_object_uuid_valid(dest) ||
          !rrserver_links_route(dest)) {
         ws_send_error(client, "Remote administration destination unavailable or denied");

         return;
      }
      /* Transport and destination identity are distinct. Log each routed
       * administration request to diagnose mistaken mesh selectors without
       * logging potentially sensitive request data. An intermediate hop
       * forwards the signed envelope; only the destination checks grants. */
      Log(LOG_INFO, "relay.admin",
          "Forward admin action=%s origin-node=%s destination-node=%s next-hop=%s user=%s",
          dict_get(io->message, "talk.action", "admin"),
          rrserver_links_node(), dest, rrserver_links_route(dest),
          client->user->name);
      struct relay_client *origin = rr_relay_client_for(client, true);
      dict *request = origin ? dict_clone(io->message) : NULL;

      if (request) {
         dict_del(request, "talk.server");
         dict_add_ulong(request, "relay.deadline", time(NULL) + 30);
      }
      /* Configuration catalogs/edits may contain secrets. Encrypt the
       * complete admin request to the enrolled destination X25519 key. */
      const char *action=dict_get(io->message,"talk.action","");
      const bool sealed=g_str_has_prefix(action,"server-config-") ||
         g_str_has_prefix(dict_get(io->message,"talk.data",""),"server-config-");
      io->result=request && rr_relay_packet_ex(dest,"request",origin->id,
                              client->user->name,request,sealed);
      if(io->result && sealed)origin->sealed_admin=true;
      dict_free(request);

      if (!io->result) {
         ws_send_error(client, "Unable to forward remote administration request");
      }

      return;
   }
   struct relay_media *media = rr_relay_media_map(client, dict_get(io->message, "media.chan-uuid", ""), false);

   if (!media && !strcmp(dict_get(io->message, "media.cmd", ""), "feedback")) {
      unsigned stream = dict_get_ulong(io->message, "media.stream", 0);

      for (struct relay_media *m = rr_relay_media_maps; m; m = m->next) {
         if (m->client == client && m->stream == stream && m->subscribed) {
            media = m;
            break;
         }
      }
   }

   if (media && !strcmp(dict_get(io->message, "media.cmd", ""), "subscribe")) {
      media->home = !strcmp(dict_get(io->message, "media.transport", ""), "rtp-home");
   }

   if (media) {
      dict_add(io->message, "media.room", media->room);
      dict_add(io->message, "media.chan-uuid", media->uuid);
   }
   const char *room = rr_relay_message_room(io->message);
   struct catalog *c = rr_relay_room_catalog(room);
   struct relay_client *known = rr_relay_client_for(client, false);
   struct wanted_room *wanted = known ? known->wanted : NULL;
   while (wanted && (!room || strcmp(wanted->room, room))) {
      wanted = wanted->next;
   }

   if (wanted && !ws_client_in_room(client, room) && !strcmp(dict_get(io->message, "talk.cmd", ""), "part")) {
      rr_relay_wanted_set(known, wanted->owner, room, false);
      dict *part = dict_new();

      if (part) {
         dict_add(part, "msg.type", "talk");
         dict_add(part, "talk.cmd", "part");
         dict_add(part, "talk.room", room);
         dict_add(part, "talk.user", client->chatname);
         dict_add(part, "talk.session", client->token);
         ws_send_dict(NULL, client, part, WEBSOCKET_OP_TEXT);
         dict_free(part);
      }
      io->handled = io->result = true;

      return;
   }

   if (!c) {
      if (wanted) {
         io->handled = true;
         ws_send_error(client, "Owner of %s is unavailable", room);
      }

      return;
   }

   if (rr_relay_local_owner(c->owner)) {
      return;
   }
   io->handled = true;

   if (!client->authenticated || !client->user || !rr_relay_permitted_message(io->message)) {
      const char *family = dict_get(io->message, "msg.type", "unknown");
      const char *command = !strcmp(family, "property") ? dict_get(io->message, "property.cmd", "unknown")
                            : !strcmp(family, "media")  ? dict_get(io->message, "media.cmd", "unknown")
                            : !strcmp(family, "talk")   ? dict_get(io->message, "talk.cmd", "unknown")
                            : !strcmp(family, "file")   ? dict_get(io->message, "file.cmd", "unknown")
                                                        : "unknown";
      ws_send_error(client, "Cannot relay %.32s.%.32s to %.64s: %s", family, command, c->owner,
                    !client->authenticated || !client->user ? "authentication required" : "operation is not supported by the relay");

      return;
   }
   struct relay_client *origin = rr_relay_client_for(client, true);
   dict *request = origin ? dict_clone(io->message) : NULL;

   if (request) {
      if (media && media->home) {
         dict_add(request, "media.transport", "ws");
      }
      dict_add_ulong(request, "relay.deadline", time(NULL) + 30);
      dict_add(request, "relay.codecs", client->media_codecs);

      if (media && !strcmp(dict_get(request, "media.cmd", ""), "feedback")) {
         dict_add_ulong(request, "media.stream", media->owner_stream);
      }
   }
   bool sent = request && rr_relay_packet(c->owner, "request", origin->id, client->user->name, request);
   if (sent) relay_ptt_trace_save(rrserver_links_node(),c->owner,origin->id,request);
   bool requested_ptt=false;
   if (relay_ptt_request(io->message,&requested_ptt)) {
      char destination_label[192],next_label[192];
      const char *next=rrserver_links_route(c->owner);
      Log(sent?LOG_INFO:LOG_WARN,"relay.ptt",
          "Originated remote PTT %s request: status=%s user=%s room=%s destination=%s next-hop=%s session=%s",
          requested_ptt?"ON":"OFF",sent?"sent":"FAILED",
          client->user->name,room?room:"(none)",
          rrserver_links_format_node(c->owner,destination_label,sizeof(destination_label)),
          next?rrserver_links_format_node(next,next_label,sizeof(next_label)):"(unreachable)",
          origin?origin->id:"(unavailable)");
   }
   dict_free(request);

   if (!sent) {
      ws_send_error(client, "Remote owner is unavailable");

      return;
   }
   io->result = true;
}

/* A link is catalog-ready only after both snapshot directions complete. This is a neighbor-sync condition, not an end-to-end cluster quorum. */
typedef struct {
   gboolean inbound_ok, outbound_ok, announced;
   gint64 linked_at;
} relay_sync_health_t;
static GHashTable *relay_sync_health;
static size_t last_healthy_catalog_count;
static bool have_healthy_catalog_count;
static relay_sync_health_t *relay_sync_peer(const char *node) {
   if (!node || !*node) {
      return NULL;
   }

   if (!relay_sync_health) {
      relay_sync_health = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
   }
   relay_sync_health_t *p = g_hash_table_lookup(relay_sync_health, node);

   if (!p) {
      p = g_new0(relay_sync_health_t, 1);
      p->linked_at = g_get_monotonic_time();
      g_hash_table_insert(relay_sync_health, g_strdup(node), p);
   }

   return p;
}

void rr_relay_sync_status(const char *node, bool inbound, bool complete) {
   relay_sync_health_t *p = relay_sync_peer(node);

   if (!p) {
      return;
   }

   if (inbound) {
      p->inbound_ok = complete;
   } else {
      p->outbound_ok = complete;
   }

   if (!complete) {
      p->announced = FALSE;
   }

   if (p->inbound_ok && p->outbound_ok && !p->announced) {
      char label[192];
      Log(LOG_INFO, "relay.health", "Peer synchronized and healthy: node=%s bidirectional_catalog=complete elapsed=%.3f s",
          rrserver_links_format_node(node, label, sizeof(label)), (double)(g_get_monotonic_time() - p->linked_at) / G_USEC_PER_SEC);
      p->announced = TRUE;
      /* This reports local direct-neighbor convergence, not network-wide reachability or an application-health quorum. */
      GHashTableIter peers;
      gpointer key, value;
      guint total = 0, healthy = 0;
      g_hash_table_iter_init(&peers, relay_sync_health);
      while (g_hash_table_iter_next(&peers, &key, &value)) {
         relay_sync_health_t *peer = value;
         total++;

         if (peer->inbound_ok && peer->outbound_ok) {
            healthy++;
         }
      }

      if (total && healthy == total) {
         size_t current = rr_relay_catalog_count;

         if (have_healthy_catalog_count) {
            size_t gained = current > last_healthy_catalog_count ? current - last_healthy_catalog_count : 0;
            size_t lost = current < last_healthy_catalog_count ? last_healthy_catalog_count - current : 0;
            Log(LOG_INFO, "relay.health",
                "Neighbor catalog sync healthy: %u/%u direct peers synchronized in both directions; local catalog=%zu (net change: +%zu/-%zu)", healthy, total,
                current, gained, lost);
         } else {
            Log(LOG_INFO, "relay.health",
                "Neighbor catalog sync healthy: %u/%u direct peers synchronized in both directions; local catalog=%zu (first healthy sync)", healthy, total,
                current);
         }
         last_healthy_catalog_count = current;
         have_healthy_catalog_count = true;
      }
   }
}

/* Direct-neighbor catalog synchronization accounting; bounded by the active snapshot IDs and cleared when its end marker is processed. */
typedef struct {
   char *origin;
   guint expected, received, accepted, rejected;
   guint rejection_reasons[RR_CAT_REJECT_COUNT];
   guint rejection_examples;
   guint64 bytes, apply_us, apply_max_us;
   gint64 started, last_progress;
} catalog_receive_t;
static GHashTable *catalog_receives;
static const char *catalog_receive_owner(gconstpointer ptr) {
   const catalog_receive_t *receive = ptr;
   return receive->origin;
}
static void catalog_receive_free(gpointer ptr) {
   catalog_receive_t *r = ptr;
   g_free(r->origin);
   g_free(r);
}

/* Revocations are signed by the retiring node, not by a client or relay. Persist before forwarding and before dropping the revoked topology edge. */
typedef struct {
   const char *from;
   const char *owner;
   dict *notice;
   int ttl;
} revocation_fanout_t;
static void revocation_send_neighbor(const char *peer, void *arg) {
   revocation_fanout_t *v = arg;

   if (peer && *peer && strcmp(peer, v->from) && strcmp(peer, v->owner)) {
      rr_relay_send_owned_ttl(peer, v->owner, "identity-revocation", v->notice, v->ttl);
   }
}

static void revocation_forward(const char *from, const char *owner, dict *notice, int ttl) {
   revocation_fanout_t fanout = {from, owner, notice, ttl};
   rrserver_links_each_neighbor(revocation_send_neighbor, &fanout);
}

/* Republish an admitted, signed user-directory snapshot unchanged. The authenticated mesh topology is a tree: exclude the ingress peer to prevent loops, and
 * preserve the home node's signature and revision for every hop. */
typedef struct {
   const char *ingress;
   const char *owner;
   dict *snapshot;
   int ttl;
} relay_user_fanout_t;

static void relay_forward_users_to_neighbor(const char *neighbor, void *user) {
   relay_user_fanout_t *f = user;

   if (neighbor && strcmp(neighbor, f->ingress) && strcmp(neighbor, f->owner)) {
      rr_relay_send_owned_ttl(neighbor, f->owner, "users", f->snapshot, f->ttl);
   }
}

/* Validate a received link envelope and dispatch its payload by kind. */
static void receive(const char *event, const char *data, rrconn_t *client, void *user) {
   dict *envelope = json2dict(data);

   if (!envelope) {
      return;
   }
   char ingress[37];
   g_strlcpy(ingress, dict_get(envelope, "_ingress", ""), sizeof(ingress));
   /* The authenticated ingress is local routing metadata, never a wire field. Forwarding it would violate the strict link.wire schema. */
   dict_del(envelope, "_ingress");
   const char *origin = dict_get(envelope, "node", ""), *dest = dict_get(envelope, "dest", ""), *kind = dict_get(envelope, "kind", ""),
              *id = dict_get(envelope, "session", "");
   dict *d = json2dict(dict_get(envelope, "payload", ""));

   if (!d) {
      goto done;
   }

   /* Control-plane operations other than object catalogs and signed revocation notices must also have end-to-end origin authenticity. No intermediary may forge
    * state, subscriptions, close or ACK traffic. */
   bool signed_control = !strcmp(kind, "subscribe") || !strcmp(kind, "unsubscribe") || !strcmp(kind, "state") || !strcmp(kind, "close") || !strcmp(kind, "node-event") ||
                         !strcmp(kind, "identity-revocation-ack") || !strcmp(kind, "ttl-exceeded");

   if (signed_control) {
      char operation[96];
      snprintf(operation, sizeof(operation), "relay-%s", kind);
      bool verified =
         !strcmp(dict_get(d, "identity.owner", ""), origin) && !g_ascii_strcasecmp(dict_get(d, "identity.domain", ""), cfg_get("domain")) &&
         !strcmp(dict_get(d, "identity.operation", ""), operation) && !strcmp(dict_get(d, "identity.scheme", ""), "ed25519-catalog-v1") &&
         (!strcmp(kind, "state") ? !strcmp(dict_get(d, "identity.destination", ""), "*") : !strcmp(dict_get(d, "identity.destination", ""), dest)) &&
         !strcmp(dict_get(d, "identity.session", ""), id) && !strcmp(dict_get(d, "identity.username", ""), dict_get(envelope, "username", "")) &&
         rr_identity_verify_catalog(d);
#ifdef USE_SQLITE

      if (verified) {
         verified = rr_identity_known_signer(masterdb, cfg_get("domain"), origin, dict_get(d, "identity.public-key", ""));
      }

      if (verified) {
         verified = rr_identity_accept_control_nonce(masterdb, d);

         if (!verified) {
            rr_mesh_verify_record(ingress, RR_MESH_VERIFY_REPLAY);
         }
      }
#else
      verified = false;
#endif

      if (!verified) {
         Log(LOG_WARN, "mesh.control", "Rejected unsigned/forged %s from %s", kind, origin);
         goto done;
      }

      if (strcmp(kind, "state")) {
         rr_relay_strip_catalog_identity(d);
         dict_del(d, "identity.destination");
         dict_del(d, "identity.username");
      }
   }

   if (!strcmp(kind, "identity-revocation")) {
#ifdef USE_SQLITE
      const char *incoming_peer = ingress;
      const char *key = dict_get(d, "identity.public-key", "");
      bool fresh = false;

      if (strcmp(origin, dict_get(d, "identity.owner", "")) || !rr_revocation_receive(masterdb, d, &fresh)) {
         Log(LOG_WARN, "mesh.identity", "Rejected untrusted or invalid identity revocation for %s", origin);
         goto done;
      }

      /* Preserve the owner's original signature for every transit hop. */
      if (fresh) {
         revocation_forward(incoming_peer, origin, d, atoi(dict_get(envelope, "ttl", "0")));
         rrserver_links_depart_revoked(origin, incoming_peer);
      }

      if (*incoming_peer) {
         dict *ack = dict_new();

         if (ack) {
            dict_add(ack, "owner", origin);
            dict_add(ack, "public-key", key);
            rr_relay_packet(incoming_peer, "identity-revocation-ack", "", NULL, ack);
            dict_free(ack);
         }
      }
#endif
      goto done;
   }

   if (!strcmp(kind, "identity-revocation-ack")) {
      /* This reports one direct peer's acceptance, not global convergence. */
#ifdef USE_SQLITE

      if (!strcmp(ingress, origin) && rr_revocation_ack(masterdb, origin, dict_get(d, "owner", ""), dict_get(d, "public-key", ""))) {
         Log(LOG_INFO, "mesh.identity", "Direct peer %s accepted revocation for signer %s", origin, dict_get(d, "owner", ""));
      }
#endif
      goto done;
   }

   if (!strcmp(kind, "catalog-begin") && rr_relay_local_owner(dest)) {
      /* Sync markers are authenticated as direct-peer traffic, not signed
       * catalog objects. Never allow arbitrary session keys or unbounded
       * parallel receive state from a connected (possibly rogue) peer. */
      if (rr_catalog_sync_id_valid(id) && rrserver_links_route(origin) && !strcmp(rrserver_links_route(origin), origin)) {
         if (!catalog_receives) {
            catalog_receives = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, catalog_receive_free);
         }
         GHashTableIter iter;
         gpointer key, value;
         gint64 now = g_get_monotonic_time();
         g_hash_table_iter_init(&iter, catalog_receives);
         while (g_hash_table_iter_next(&iter, &key, &value)) {
            catalog_receive_t *old = value;

            if (now - old->started > 60 * G_USEC_PER_SEC) {
               char origin_label[192];
               Log(LOG_WARN, "relay.catalog", "RX timeout: sync=%s source=%s received=%u/%u accepted=%u rejected=%u bytes=%llu elapsed=%.1f s", (char *)key,
                   rrserver_links_format_node(old->origin, origin_label, sizeof(origin_label)), old->received, old->expected, old->accepted, old->rejected,
                   (unsigned long long)old->bytes, (double)(now - old->started) / G_USEC_PER_SEC);
               g_hash_table_iter_remove(&iter);
            }
         }
         /* The sender only supports one outbound snapshot per destination.
          * Replacing old state from this origin is legitimate; retaining it
          * lets a direct peer exhaust memory with fresh UUIDs. */
         rr_catalog_drop_origin(catalog_receives, origin, catalog_receive_owner);
         catalog_receive_t *r = g_new0(catalog_receive_t, 1);
         r->started = now;
         r->origin = g_strdup(origin);
         r->expected = (guint)dict_get_ulong(d, "catalog.expected", 0);
         r->last_progress = now;
         /* A new inbound snapshot invalidates previous convergence until its end marker confirms all descriptors. */
         rr_relay_sync_status(origin, true, false);
         g_hash_table_replace(catalog_receives, g_strdup(id), r);
         char source_label[192];
         Log(LOG_INFO, "relay.catalog", "RX begin: sync=%s source=%s expected=%u", id, rrserver_links_format_node(origin, source_label, sizeof(source_label)),
             r->expected);
      }
      goto done;
   }

   if (!strcmp(kind, "catalog-end") && rr_relay_local_owner(dest)) {
      catalog_receive_t *r = catalog_receives ? g_hash_table_lookup(catalog_receives, id) : NULL;

      if (r && !strcmp(r->origin, origin) && rrserver_links_route(origin) && !strcmp(rrserver_links_route(origin), origin)) {
         dict *ack = dict_new();

         if (ack) {
            dict_add(ack, "op", "link.application");
            dict_add(ack, "node", rrserver_links_node());
            dict_add(ack, "dest", origin);
            dict_add(ack, "kind", "catalog-ack");
            dict_add(ack, "session", id);
            dict_add(ack, "username", "");
            dict *stats = dict_new();
            dict_add_ulong(stats, "catalog.received", r->received);
            dict_add_ulong(stats, "catalog.accepted", r->accepted);
            dict_add_ulong(stats, "catalog.rejected", r->rejected);
            dict_add_ulong(stats, "catalog.expected", r->expected);

            gint64 finished = g_get_monotonic_time();
            double elapsed_ms = (double)(finished - r->started) / 1000.0;
            char finished_source[192];
            Log(r->received == r->expected && !r->rejected ? LOG_INFO : LOG_WARN, "relay.catalog",
                "RX finished: sync=%s via=%s status=%s synchronized=%u/%u (%.1f%%) missing=%u rejected=%u accepted=%u bytes=%llu elapsed=%.1f ms rate=%.1f "
                "entries/s apply=%.1f ms apply_max=%.1f ms",
                id, rrserver_links_format_node(origin, finished_source, sizeof(finished_source)),
                r->received != r->expected ? "incomplete"
                : r->rejected              ? "partial"
                                           : "complete",
                r->received, r->expected, r->expected ? 100.0 * r->received / r->expected : 100.0, r->expected > r->received ? r->expected - r->received : 0,
                r->rejected, r->accepted, (unsigned long long)r->bytes, elapsed_ms, elapsed_ms > 0 ? r->received * 1000.0 / elapsed_ms : 0.0,
                (double)r->apply_us / 1000.0, (double)r->apply_max_us / 1000.0);

            if (r->rejected) {
               static const char *classes[] = {
                  "ok", "wrong owner", "missing parent", "invalid service", "signature/identity", "room authority", "out of memory", "catalog full"};
               GString *why = g_string_new("");

               for (unsigned n = RR_CAT_OWNER; n < RR_CAT_REJECT_COUNT; ++n) {
                  if (!r->rejection_reasons[n]) {
                     continue;
                  }

                  if (why->len) {
                     g_string_append(why, ", ");
                  }
                  g_string_append_printf(why, "%s=%u", classes[n], r->rejection_reasons[n]);
               }

               Log(LOG_WARN, "relay.catalog", "Catalog from %s: accepted %u/%u, rejected %u (%s); see first %u rejection examples above (sync %s)",
                   finished_source, r->accepted, r->received, r->rejected, why->len ? why->str : "unspecified", r->rejection_examples, id);
               g_string_free(why, TRUE);
            }
            rr_relay_sync_status(origin, true, r->received == r->expected && r->rejected == 0);

            if (r->received != r->expected) {
               char origin_label[192];
               Log(LOG_WARN, "relay.catalog",
                   "Catalog sync incomplete: peer=%s sync=%s missing=%u descriptors (%u/%u received); check relay routing, dropped/filtered catalog packets "
                   "and peer logs for this sync ID",
                   rrserver_links_format_node(origin, origin_label, sizeof(origin_label)), id, r->expected > r->received ? r->expected - r->received : 0,
                   r->received, r->expected);
            }
            char *json = dict2json(stats);
            dict_free(stats);
            dict_add(ack, "payload", json ? json : "{}");
            free(json);
            rrserver_links_send(origin, ack);
            dict_free(ack);
         }
         g_hash_table_remove(catalog_receives, id);
      }
      goto done;
   }

   if (!strcmp(kind, "catalog-ack") && rr_relay_local_owner(dest)) {
      if (rrserver_links_route(origin) && !strcmp(rrserver_links_route(origin), origin)) {
         rr_relay_catalog_ack(origin, id, (guint)dict_get_ulong(d, "catalog.received", 0), (guint)dict_get_ulong(d, "catalog.accepted", 0),
                              (guint)dict_get_ulong(d, "catalog.rejected", 0));
      }
      goto done;
   }

   if (!strcmp(kind, "request")) {
      time_t deadline = dict_get_time_t(d, "relay.deadline", 0);

      /* Compare actual wall clock time, not the event-loop cached 'now'. Allow a small clock-skew margin between linked hosts. */
      time_t received_at = time(NULL);
      long long clock_offset = 0;
      /* A forwarded request carries its original sender's timestamp. Never apply the intermediate hub's clock offset to another node. */
      bool compensated = rrserver_links_route(origin) && !strcmp(rrserver_links_route(origin), origin) && rrserver_links_clock_offset(origin, &clock_offset);
      long long adjusted_deadline = (long long)deadline - (compensated ? clock_offset : 0);

      if (!deadline || adjusted_deadline < (long long)received_at - 5 || adjusted_deadline > (long long)received_at + 35) {
         /* Never send a signed error to a caller named only by an unverified
          * envelope. A forged expired request could otherwise make us sign
          * and reflect traffic toward an arbitrary enrolled node. Expired
          * requests do not reach normal request admission, so consume their
          * nonce here to prevent repeated signed error reflections. */
         bool authenticated =
            !strcmp(dict_get(d,"identity.owner",""),origin) &&
            !g_ascii_strcasecmp(dict_get(d,"identity.domain",""),cfg_get("domain")) &&
            !strcmp(dict_get(d,"identity.operation",""),"relay-request") &&
            !strcmp(dict_get(d,"identity.destination",""),dest) &&
            !strcmp(dict_get(d,"identity.session",""),id) &&
            !strcmp(dict_get(d,"identity.username",""),
                    dict_get(envelope,"username","")) &&
            !strcmp(dict_get(d,"identity.scheme",""),"ed25519-catalog-v1") &&
            rr_identity_verify_catalog(d);
#ifdef USE_SQLITE
         if(authenticated)
            authenticated=rr_identity_known_signer(masterdb,cfg_get("domain"),
               origin,dict_get(d,"identity.public-key",""));
         if(authenticated)
            authenticated=rr_identity_accept_control_nonce(masterdb,d);
#else
         authenticated=false;
#endif
         if(!authenticated) {
            rr_mesh_verify_record(ingress,RR_MESH_VERIFY_INVALID);
            Log(LOG_WARN,"mesh.control",
                "Dropped unauthenticated expired relay request from %s",origin);
            goto done;
         }
         dict *error = dict_new();

         if (error) {
            const char *family = dict_get(d, "msg.type", "unknown");
            const char *operation = !strcmp(family, "talk")     ? dict_get(d, "talk.cmd", "unknown")
                                    : !strcmp(family, "file")   ? dict_get(d, "file.cmd", "unknown")
                                    : !strcmp(family, "object") ? dict_get(d, "object.cmd", "unknown")
                                    : !strcmp(family, "media")  ? dict_get(d, "media.cmd", "unknown")
                                                                : "request";
            const char *target = !strcmp(family, "talk") ? dict_get(d, "talk.target", "") : !strcmp(family, "file") ? dict_get(d, "file.path", "") : "";
            /* Client-facing failure identifies the action and destination;
             * no request body, passwords or authentication tokens. */
            char reason[512], dest_label[192];
            snprintf(reason, sizeof(reason),
                     "Remote %.24s.%.24s%s%.160s to node %s rejected: %s (deadline=%lld, receiver=%lld; check linked-server clocks and relay latency)", family,
                     operation, *target ? " for " : "", *target ? target : "", rrserver_links_format_node(dest, dest_label, sizeof(dest_label)),
                     !deadline                                        ? "missing request deadline"
                     : adjusted_deadline < (long long)received_at - 5 ? "request deadline passed"
                                                                      : "request deadline too far in the future",
                     (long long)deadline, (long long)received_at);
            char origin_label[192];
            Log(LOG_WARN, "relay", "%s; origin %s; clock_compensation=%s offset=%+llds adjusted_deadline=%lld", reason,
                rrserver_links_format_node(origin, origin_label, sizeof(origin_label)), compensated ? "yes" : "no", compensated ? clock_offset : 0,
                adjusted_deadline);
            dict_add(error, "msg.type", "error");
            dict_add(error, "error.msg", reason);
            /* Keep even rejection details confidential if the request
             * was encrypted. Do not reflect an unrecognized secure scheme. */
            const char *scheme=dict_get(d,"relay.encryption","");
            if(!*scheme || !strcmp(scheme,"rse1"))
               (void)rr_relay_packet_ex(origin,"reply",id,NULL,error,
                                        !strcmp(scheme,"rse1"));
            dict_free(error);
         }
         goto done;
      }
   }

   if (!strcmp(kind, "subscribe") || !strcmp(kind, "unsubscribe")) {
      const char *room = dict_get(d, "room", "");
      struct catalog *c = rr_relay_room_catalog(room);
      const char *from = rrserver_links_route(origin), *toward = rrserver_links_route(dest);

      if (!c || strcmp(c->owner, dest) || !from || strcmp(from, origin) || (toward && !strcmp(from, toward))) {
         goto done;
      }
      bool before = rr_relay_demand(dest, room);
      struct subscription **p = &rr_relay_subscriptions;
      while (*p && (strcmp((*p)->owner, dest) || strcmp((*p)->room, room) || strcmp((*p)->node, origin))) {
         p = &(*p)->next;
      }

      if (!strcmp(kind, "subscribe") && !*p && rr_relay_subscription_count < MAX_SUBSCRIPTIONS) {
         struct subscription *s = calloc(1, sizeof(*s));

         if (s) {
            strcpy(s->owner, dest);
            snprintf(s->room, sizeof(s->room), "%s", room);
            strcpy(s->node, origin);
            s->next = rr_relay_subscriptions;
            rr_relay_subscriptions = s;
            rr_relay_subscription_count++;
         }
      } else if (!strcmp(kind, "unsubscribe") && *p) {
         struct subscription *s = *p;
         *p = s->next;
         free(s);
         rr_relay_subscription_count--;
         char owner_label[192], branch_label[192];
         Log(LOG_DEBUG, "relay", "Subscription removed owner %s room %s branch %s", rrserver_links_format_node(dest, owner_label, sizeof(owner_label)), room,
             rrserver_links_format_node(origin, branch_label, sizeof(branch_label)));
      }
      bool after = rr_relay_demand(dest, room);

      if (before != after) {
         rr_relay_subscribe_upstream(dest, room, after);
      }
   } else if (!strcmp(kind,"node-event") && rr_relay_local_owner(dest)) {
      /* This branch is reached only after origin Ed25519 signature,
       * enrolled key, target and replay admission above. Never dispatch an
       * unverified ciphertext or expose plaintext to transit peers. */
      const char *seal_type=dict_get(d,"node.encryption","");
      const bool secure=!strcmp(seal_type,"rse1");
      if(*seal_type) {
         if(strcmp(seal_type,"rse1")) {
            Log(LOG_WARN,"mesh.security","Unknown sealed event version from %s",origin);
            goto done;
         }
         const char *encoded=dict_get(d,"node.body","");
         size_t encoded_len=strlen(encoded);
         if(!encoded_len || encoded_len>4096u ||
            (encoded_len&3u))goto done;
         gsize wire_len=0;
         guchar *wire=g_base64_decode(encoded,&wire_len);
         char *canonical=wire?g_base64_encode(wire,wire_len):NULL;
         const char *local_key=rr_mesh_seal_identity_public_base64();
         char *aad=local_key?node_seal_context(origin,dest,
                                  dict_get(d,"node.topic",""),local_key):NULL;
         uint8_t plain[RR_MESH_SEAL_MAX_PLAIN+1u]={0};
         size_t plain_len=0;
         const bool opened=wire && canonical && !strcmp(canonical,encoded) &&
            aad && rr_mesh_seal_identity_decrypt(aad,strlen(aad),
               wire,wire_len,plain,RR_MESH_SEAL_MAX_PLAIN,&plain_len) &&
            plain_len<=RR_MESH_SEAL_MAX_PLAIN &&
            !memchr(plain,0,plain_len) && g_utf8_validate((char *)plain,plain_len,NULL);
         if(opened) {
            plain[plain_len]=0;
            dict_add(d,"node.body",(char *)plain);
         }
         OPENSSL_cleanse(plain,sizeof(plain));
         g_free(aad);
         g_free(canonical);
         g_free(wire);
         if(!opened) {
            Log(LOG_WARN,"mesh.security","Unable to authenticate sealed event from %s",origin);
            goto done;
         }
      }
      /* Only the local owner may deliver. Link handling has already
       * verified the origin signature, registered key, nonce and ingress
       * route. Remote scripts are NEVER run by the relay; explicitly
       * opted-in local RustyScript handlers may consume this event. */
      const char *topic=dict_get(d,"node.topic","");
      const char *body=dict_get(d,"node.body","");
      const size_t topic_len=strlen(topic),body_len=strlen(body);
      bool topic_ok=topic_len>=6u && topic_len<=96u &&
                    g_str_has_prefix(topic,"user.");
      for(const char *p=topic;topic_ok && *p;p++)
         if(!g_ascii_isalnum(*p) && *p!='.' && *p!='_' && *p!='-')
            topic_ok=false;
      if(!cfg_get_bool("mesh.node-messages.enabled",false) ||
         !topic_ok || body_len>4096u || !node_event_admit(origin)) {
         Log(LOG_WARN,"mesh.node-event",
             "Rejected addressed node-event from %s: disabled or invalid payload",origin);
         goto done;
      }
      /* Authenticated, one-time pair readiness probes are control-plane
       * messages. Consume them before ordinary MESSAGE dispatch, and never
       * expose probe nonces to scripts. */
      if(rrserver_message_routes_probe_ingest(origin,topic,body))
         goto done;
      if(g_str_has_prefix(topic,"user.resource.iono.")) {
         /* Only explicitly enrolled, locally approved senders may provide
          * a resource snapshot. Requests do not grant data trust. */
         if(!strcmp(topic,"user.resource.iono.chunk") &&
            !rr_resource_source_trusted(masterdb,cfg_get("domain"),origin)) {
            Log(LOG_WARN,"mesh.resources",
                "Rejected resource snapshot from untrusted origin %s",origin);
            goto done;
         }
         (void)rrserver_ionosonde_cache_mesh_ingest(origin,topic,body);
         goto done;
      }
      /* The typed trunk receiver is sourced from the ACTIVE saved routing
       * graph, not from topic names alone. No default script execution. */
      if(g_str_has_prefix(topic,"user.trunk.")) {
         (void)rrserver_message_routes_ingest_ex(origin,topic,body,secure);
         goto done;
      }
      /* RPC responses are only delivered if this server actually sent
       * the matching request to this authenticated origin. An unsolicited,
       * replayed, mistargeted or expired reply must not reach scripts. */
      if(!strcmp(topic,"user.rpc.reply")) {
         if(!rrserver_rpc_pending_accept_for_client_ex(origin,NULL,body,
                           body_len,(uint64_t)(g_get_real_time()/1000),
                           secure)) {
            Log(LOG_WARN,"mesh.rpc",
               "Dropped unsolicited, mismatched, duplicate or expired RPC reply from %s",origin);
            goto done;
         }
         rr_rpc_message_t *parsed=g_new0(rr_rpc_message_t,1);
         bool parsed_ok=parsed &&
            rr_rpc_message_decode(body,body_len,parsed);
         dict *reply=parsed_ok?dict_new():NULL;
         if(reply) {
            dict_add(reply,"origin",origin);
            dict_add(reply,"destination",dest);
            dict_add(reply,"correlation",parsed->correlation);
            dict_add(reply,"status",parsed->method);
            dict_add(reply,"body",parsed->body);
            dict_add(reply,"authenticated","true");
            dict_add(reply,"secure",secure?"true":"false");
            event_emit_dict("cluster.rpc.response",NULL,reply);
            dict_free(reply);
         }
         g_free(parsed);
         goto done;
      }
      /* Invalid/expired RPC requests do not reach script dispatch.
       * A valid request remains data: no default method execution. */
      if(!strcmp(topic,"user.rpc.request")) {
         rr_rpc_message_t *request=g_new0(rr_rpc_message_t,1);
         const uint64_t now_ms=(uint64_t)(g_get_real_time()/1000);
         bool replay=false;
         bool valid=request &&
            rr_rpc_message_decode(body,body_len,request) &&
            !request->reply &&
            rrserver_rpc_request_admit_ex(origin,request->correlation,
                                      request->expires_utc_ms,now_ms,&replay) &&
            rrserver_rpc_request_mark_secure(origin,request->correlation,secure);
         if(!valid) {
            g_free(request);
            Log(LOG_WARN,"mesh.rpc","Rejected malformed, duplicate or expired RPC request from %s",origin);
            goto done;
         }
         /* A registered method owns dispatch. Unregistered methods are
          * left as data-only events for explicit site-local handlers.
          * Either way, PTT/hardware authority stays at the destination. */
         const bool registered=rrserver_rpc_services_has_method(request->method);
         char response[RR_RPC_MAX_WIRE+1u]={0};
         bool handled=registered &&
            rrserver_rpc_services_dispatch(origin,request,now_ms,response);
         if(handled) {
            if(!rrserver_relay_node_message_ex(origin,"user.rpc.reply",response,secure))
               Log(LOG_WARN,"mesh.rpc",
                   "Unable to route registered RPC response to %s",origin);
            g_free(request);
            goto done;
         }
         g_free(request);
         /* A registered method that is denied, saturated or otherwise
          * unable to dispatch may NEVER fall back to a separate script
          * handler. Unregistered methods generate at most one event. */
         if(registered || replay)goto done;
      }
      dict *notice=dict_new();
      if(notice) {
         dict_add(notice,"origin",origin);
         dict_add(notice,"destination",dest);
         dict_add(notice,"topic",topic);
         dict_add(notice,"body",body);
         dict_add(notice,"authenticated","true");
         dict_add(notice,"secure",secure?"true":"false");
         /* No PTT, CAT, GPIO, filesystem or arbitrary command capability. */
         event_emit_dict("cluster.node.message",NULL,notice);
         dict_free(notice);
      }
   } else if (!rr_relay_local_owner(dest)) {
      /* Each authenticated hop has already decremented the outer TTL.
       * Never forward at zero, including when the next hop is reachable. */
      if (!strcmp(dict_get(envelope, "ttl", ""), "0")) {
         Log(LOG_WARN, "mesh.ttl", "TTL exceeded: dropped kind=%s origin=%s destination=%s ingress=%s session=%s",
             kind, origin, dest, ingress, id);
         bool requested_ptt=false;
         if (!strcmp(kind,"request") && relay_ptt_request(d,&requested_ptt))
            Log(LOG_WARN,"relay.ptt",
                "Forwarded PTT %s request DROPPED: origin=%s ingress=%s destination=%s session=%s reason=mesh-ttl-exhausted",
                requested_ptt?"ON":"OFF",origin,ingress,dest,id);
         /* The diagnostic is separately signed by this server. Its own
          * hop budget is fresh; an expired diagnostic must never generate
          * another diagnostic (which would amplify a routing loop). */
         if (strcmp(kind, "ttl-exceeded") && strcmp(origin, rrserver_links_node())) {
            dict *report = dict_new();
            if (report) {
               dict_add(report, "ttl.error", "exceeded");
               dict_add(report, "ttl.origin", origin);
               dict_add(report, "ttl.destination", dest);
               dict_add(report, "ttl.at", rrserver_links_node());
               dict_add(report, "ttl.ingress", ingress);
               dict_add(report, "ttl.kind", kind);
               if (*id) dict_add(report, "ttl.session", id);
               if (!rr_relay_packet(origin, "ttl-exceeded", "", NULL, report))
                  Log(LOG_WARN, "mesh.ttl", "Unable to route TTL-exceeded diagnostic to origin=%s", origin);
               dict_free(report);
            }
         }
      } else {
         if (!strcmp(kind, "ttl-exceeded"))
            Log(LOG_WARN, "mesh.ttl", "TTL exceeded in mesh path: source=%s dest=%s exceeded-at=%s via=%s",
                dict_get(d, "ttl.origin", ""), dict_get(d, "ttl.destination", ""),
                dict_get(d, "ttl.at", ""), ingress);
         bool ptt_state=false;
         const bool ptt_forward=!strcmp(kind,"request") &&
                                relay_ptt_request(d,&ptt_state);
         const char *next=rrserver_links_route(dest);
         const bool forwarded=rrserver_links_send(dest,envelope);
         if (ptt_forward && forwarded)
            relay_ptt_trace_save(origin,dest,id,d);
         if (!strcmp(kind,"reply")) {
            relay_ptt_trace_reply(origin,dest,id,d,ingress,rrserver_links_route(dest),forwarded);
         }
         if (ptt_forward) {
            char destination_label[192],next_label[192],origin_label[192],
                 ingress_label[192];
            Log(forwarded?LOG_DEBUG:LOG_WARN,"relay.ptt",
                "Forwarded PTT %s request: status=%s user=%s room=%s origin=%s ingress=%s destination=%s next-hop=%s session=%s",
                ptt_state?"ON":"OFF",forwarded?"sent":"FAILED",
                dict_get(envelope,"username","(unknown)"),
                rr_relay_message_room(d) ? rr_relay_message_room(d) : "(none)",
                rrserver_links_format_node(origin,origin_label,sizeof(origin_label)),
                rrserver_links_format_node(ingress,ingress_label,sizeof(ingress_label)),
                rrserver_links_format_node(dest,destination_label,sizeof(destination_label)),
                next?rrserver_links_format_node(next,next_label,sizeof(next_label)):"(unreachable)",
                id);
         }
      }
   } else if (!strcmp(kind, "ttl-exceeded")) {
      Log(LOG_WARN, "mesh.ttl", "TTL exceeded (returned diagnostic): origin=%s target=%s stopped-at=%s ingress=%s kind=%s session=%s",
          dict_get(d, "ttl.origin", ""), dict_get(d, "ttl.destination", ""),
          dict_get(d, "ttl.at", ""), ingress, dict_get(d, "ttl.kind", ""),
          dict_get(d, "ttl.session", ""));
   } else if (!strcmp(kind, "catalog") || !strcmp(kind, "catalog-remove") || !strcmp(kind, "users")) {
      if (!strcmp(kind, "catalog")) {
         catalog_receive_t *sync = (*id && catalog_receives) ? g_hash_table_lookup(catalog_receives, id) : NULL;

         /* Descriptors retain their owning node as envelope origin. A direct neighbor can legitimately send many downstream owners in one snapshot. Count them
          * if their current route is that neighbor, never only when origin == neighbor. */
         const char *via = rrserver_links_route(origin);

         if (sync && (!via || strcmp(via, sync->origin))) {
            sync = NULL;
         }
         size_t payload_bytes = strlen(dict_get(envelope, "payload", ""));
         gint64 apply_started = g_get_monotonic_time();

         if (sync) {
            sync->received++;
            sync->bytes += payload_bytes;
         }
         enum rr_catalog_reject reject_reason = RR_CAT_OK;
         bool accepted = rr_relay_catalog_put_reason(origin, d, &reject_reason);
         guint64 apply_us = (guint64)(g_get_monotonic_time() - apply_started);

         if (sync) {
            sync->apply_us += apply_us;

            if (apply_us > sync->apply_max_us) {
               sync->apply_max_us = apply_us;
            }
         }
#ifdef USE_PROFILING
         rr_relay_catalog_profile_receive(d, accepted, reject_reason, (long long)apply_us, payload_bytes);
#endif

         if (sync) {
            gint64 at = g_get_monotonic_time();

            if (at - sync->last_progress >= 5 * G_USEC_PER_SEC) {
               Log(LOG_INFO, "relay.catalog", "RX progress: sync=%s source=%s received=%u/%u accepted=%u rejected=%u bytes=%llu elapsed=%.1f s", id, origin,
                   sync->received, sync->expected, sync->accepted, sync->rejected, (unsigned long long)sync->bytes,
                   (double)(at - sync->started) / G_USEC_PER_SEC);
               sync->last_progress = at;
            }

            if (accepted) {
               sync->accepted++;
            } else {
               sync->rejected++;

               if (reject_reason >= RR_CAT_OWNER && reject_reason < RR_CAT_REJECT_COUNT) {
                  sync->rejection_reasons[reject_reason]++;
               }

               if (sync->rejection_examples < 5) {
                  static const char *classes[] = {
                     "ok", "wrong owner", "missing parent", "invalid service", "signature/identity", "room authority", "out of memory", "catalog full"};
                  const char *why = reject_reason < RR_CAT_REJECT_COUNT ? classes[reject_reason] : "unknown";
                  char owner_label[192];
                  Log(LOG_WARN, "relay.catalog", "Rejected %s from %s (sync %s): type=%s uuid=%s service=%s parent=%s room=%s", why,
                      rrserver_links_format_node(origin, owner_label, sizeof(owner_label)), id, dict_get(d, "object.type", ""), dict_get(d, "object.uuid", ""),
                      dict_get(d, "catalog.service", ""), dict_get(d, "catalog.parent", ""), dict_get(d, "catalog.room", ""));
                  sync->rejection_examples++;
               }
            }
         }

         if (!accepted) {
            if (!sync) {
               static gint64 last_warning;
               static unsigned suppressed;
               gint64 now_warning = g_get_monotonic_time();

               if (!last_warning || now_warning - last_warning > 5 * G_USEC_PER_SEC) {
                  char label[192];
                  Log(LOG_WARN, "mesh.identity", "Rejected catalog delta from %s (reason=%u type=%s uuid=%s service=%s, suppressed=%u)",
                      rrserver_links_format_node(origin, label, sizeof(label)), (unsigned)reject_reason, dict_get(d, "object.type", ""),
                      dict_get(d, "object.uuid", ""), dict_get(d, "catalog.service", ""), suppressed);
                  last_warning = now_warning;
                  suppressed = 0;
               } else {
                  suppressed++;
               }
            }
            goto done;
         }

         if (strcmp(dict_get(d, "catalog.visibility", "clients"), "server-only") && dict_get(d, "object.uuid", NULL)) {
            dict *added = dict_clone(d);

            if (added) {
               rr_relay_strip_catalog_identity(added);
               dict_add(added, "object.cmd", "added");
               rrserver_objects_remote(NULL, added);
               dict_free(added);
            }
         }
      } else if (!strcmp(kind, "users")) {
         bool valid = !strcmp(dict_get(d, "identity.owner", ""), origin) && !g_ascii_strcasecmp(dict_get(d, "identity.domain", ""), cfg_get("domain")) &&
                      !strcmp(dict_get(d, "identity.operation", ""), "users-snapshot") && !strcmp(dict_get(d, "identity.scheme", ""), "ed25519-catalog-v1") &&
                      rr_identity_verify_catalog(d);
#ifdef USE_SQLITE

         if (valid) {
            valid = rr_identity_known_signer(masterdb, cfg_get("domain"), origin, dict_get(d, "identity.public-key", ""));
         }
#else
         valid = false;
#endif

         if (!valid) {
            Log(LOG_WARN, "mesh.identity", "Rejecting unsigned or forged user-directory snapshot for %s", origin);
            goto done;
         }

         /* Reject a malformed key listing before advancing the durable signed revision journal or forwarding it to other nodes. */
         if (!rr_relay_directory_valid(origin, d)) {
            rr_mesh_verify_record(ingress, RR_MESH_VERIFY_INVALID);
            Log(LOG_WARN, "mesh.identity", "Rejected invalid client key directory for %s", origin);
            goto done;
         }
#ifdef USE_SQLITE

         if (!rr_identity_accept_revision(masterdb, cfg_get("domain"), origin, "users-snapshot", d)) {
            Log(LOG_WARN, "mesh.identity", "Rejecting stale or conflicting user-directory snapshot for %s", origin);
            goto done;
         }
#endif
         rr_relay_directory_put(origin, d);
         /* The link layer has already consumed one hop from this packet. */
         relay_user_fanout_t fanout = {ingress, origin, d, atoi(dict_get(envelope, "ttl", "0"))};
         rrserver_links_each_neighbor(relay_forward_users_to_neighbor, &fanout);
      } else {
         /* Removal descriptors are catalog records too. Prevent unsigned or forged removals from bypassing normal catalog admission. */
         const char *signature = dict_get(d, "identity.signature", NULL);

         if (!signature || !*signature) {
            Log(LOG_WARN, "mesh.identity", "Rejected unsigned catalog removal from %s", origin);
            goto done;
         } else if (strcmp(dict_get(d, "identity.owner", ""), origin) || g_ascii_strcasecmp(dict_get(d, "identity.domain", ""), cfg_get("domain")) ||
                    !rr_identity_verify_catalog(d) || strcmp(dict_get(d, "identity.operation", ""), "catalog-remove")) {
            char label[192];
            Log(LOG_WARN, "mesh.identity", "Rejected invalid signed catalog removal from %s", rrserver_links_format_node(origin, label, sizeof(label)));
            goto done;
         }
#ifdef USE_SQLITE

         if (signature && *signature && !rr_identity_check_pin(masterdb, dict_get(d, "identity.domain", ""), origin, dict_get(d, "identity.public-key", ""))) {
            char label[192];
            Log(LOG_WARN, "mesh.identity", "Rejected catalog removal from %s: signing key differs from pinned identity",
                rrserver_links_format_node(origin, label, sizeof(label)));
            goto done;
         }
#endif

         if (signature && *signature && !catalog_mutation_fresh(d, origin)) {
            char label[192];
            Log(LOG_WARN, "mesh.identity", "Rejected expired/replayed catalog removal from %s", rrserver_links_format_node(origin, label, sizeof(label)));
            goto done;
         }
         const char *uuid = dict_get(d, "object.uuid", NULL), *room = dict_get(d, "catalog.room", NULL);
         const char *service = dict_get(d, "catalog.service", NULL);
         char key[160];
         snprintf(key, sizeof(key), "%s%s", service || uuid ? "" : "room:", service ? service : uuid ? uuid : room ? room : "");
         struct catalog **p = &rr_relay_catalogs;
         while (*p) {
            struct catalog *entry = *p;

            if ((!strcmp(entry->key, key) || (!uuid && room && !strcasecmp(entry->key, key))) && !strcmp(entry->owner, origin)) {
               if (uuid && strcmp(dict_get(entry->descriptor, "catalog.visibility", "clients"), "server-only")) {
                  dict *removed = dict_clone(d);

                  if (removed) {
                     rr_relay_strip_catalog_identity(removed);
                     dict_add(removed, "msg.type", "object");
                     dict_add(removed, "object.cmd", "removed");
                     rrserver_objects_remote(NULL, removed);
                     dict_free(removed);
                  }
               }
               *p = entry->next;
               dict_free(entry->descriptor);
               free(entry);
               rr_relay_catalog_count--;
               break;
            } else {
               p = &entry->next;
            }
         }
      }

      // Each receiving branch forwards discovery to the other direct branches.
      for (struct catalog *c = rr_relay_catalogs; c; c = c->next) {
         if (strcmp(dict_get(c->descriptor, "object.type", ""), "node")) {
            continue;
         }
         const char *next = rrserver_links_route(c->owner), *from = rrserver_links_route(origin);

         if (next && !strcmp(next, c->owner) && from && strcmp(next, from)) {
            dict_add(envelope, "dest", next);
            rrserver_links_send(next, envelope);
         }
      }
   } else if (!strcmp(kind, "request")) {
      const char *username = dict_get(envelope, "username", "");
      bool valid = !strcmp(dict_get(d, "identity.owner", ""), origin) && !g_ascii_strcasecmp(dict_get(d, "identity.domain", ""), cfg_get("domain")) &&
                   !strcmp(dict_get(d, "identity.operation", ""), "relay-request") && !strcmp(dict_get(d, "identity.session", ""), id) &&
                   !strcmp(dict_get(d, "identity.destination", ""), dest) && !strcmp(dict_get(d, "identity.username", ""), username) &&
                   !strcmp(dict_get(d, "identity.scheme", ""), "ed25519-catalog-v1") && rr_identity_verify_catalog(d);
#ifdef USE_SQLITE

      if (valid) {
         valid = rr_identity_known_signer(masterdb, cfg_get("domain"), origin, dict_get(d, "identity.public-key", ""));
      }

      if (valid) {
         valid = rr_identity_accept_control_nonce(masterdb, d);

         if (!valid) {
            rr_mesh_verify_record(ingress, RR_MESH_VERIFY_REPLAY);
         }
      }
#else
      valid = false;
#endif

      if (!valid) {
         Log(LOG_WARN, "mesh.control", "Rejected unsigned or forged command from %s", origin);
         goto done;
      }
      const char *encryption=dict_get(d,"relay.encryption","");
      if(*encryption) {
         if(strcmp(encryption,"rse1"))goto done;
         dict *decrypted=relay_seal_open(d,origin,dest,kind,id,username);
         if(!decrypted) {
            Log(LOG_WARN,"mesh.security",
                "Rejected sealed remote request from %s: decrypt/identity failed",origin);
            goto done;
         }
         dict_free(d);
         d=decrypted;
         dict_add_bool(d,"relay.sealed",true);
      } else {
         if(*dict_get(d,"relay.ciphertext",""))goto done;
         dict_del(d,"relay.sealed"); /* client cannot assert confidentiality */
      }
      rr_relay_strip_catalog_identity(d);
      dict_del(d, "identity.destination");
      dict_del(d, "identity.username");
      rr_relay_execute(origin, id, username, d);
   } else if (!strcmp(kind, "reply")) {
      {
         bool valid = !strcmp(dict_get(d, "identity.owner", ""), origin) && !g_ascii_strcasecmp(dict_get(d, "identity.domain", ""), cfg_get("domain")) &&
                      !strcmp(dict_get(d, "identity.operation", ""), "relay-reply") && !strcmp(dict_get(d, "identity.session", ""), id) &&
                      !strcmp(dict_get(d, "identity.destination", ""), dest) &&
                      !strcmp(dict_get(d, "identity.username", ""), dict_get(envelope, "username", "")) &&
                      !strcmp(dict_get(d, "identity.scheme", ""), "ed25519-catalog-v1") && rr_identity_verify_catalog(d);
#ifdef USE_SQLITE

         if (valid) {
            valid = rr_identity_known_signer(masterdb, cfg_get("domain"), origin, dict_get(d, "identity.public-key", ""));

            if (valid) {
               valid = rr_identity_accept_control_nonce(masterdb, d);

               if (!valid) {
                  rr_mesh_verify_record(ingress, RR_MESH_VERIFY_REPLAY);
               }
            }
         }
#endif

         if (!valid) {
            char label[192];
            Log(LOG_WARN, "mesh.control", "Rejected unsigned or forged relay reply from %s (session=%s type=%s)",
                rrserver_links_format_node(origin, label, sizeof(label)), id, dict_get(d, "msg.type", ""));
            goto done;
         }
         const char *encryption=dict_get(d,"relay.encryption","");
         if(!*encryption) {
            for(struct relay_client *client=rr_relay_clients;client;client=client->next) {
               if(strcmp(client->id,id) || !client->sealed_admin)continue;
               if(!strcmp(dict_get(d,"talk.target",""),"server-config-catalog") ||
                  !strcmp(dict_get(d,"msg.type",""),"error")) {
                  Log(LOG_WARN,"mesh.security",
                      "Rejected plaintext reply to sealed config session from %s",origin);
                  goto done;
               }
            }
         }
         if(*encryption) {
            if(strcmp(encryption,"rse1"))goto done;
            dict *decrypted=relay_seal_open(d,origin,dest,kind,id,
                                     dict_get(envelope,"username",""));
            if(!decrypted) {
               Log(LOG_WARN,"mesh.security",
                   "Dropped sealed remote reply from %s: authentication failed",origin);
               goto done;
            }
            dict_free(d);
            d=decrypted;
         } else if(*dict_get(d,"relay.ciphertext",""))goto done;
         rr_relay_strip_catalog_identity(d);
         dict_del(d, "identity.destination");
         dict_del(d, "identity.username");
      }
      /* Origin-side rejection, after signature validation. Transit nodes
       * report the same rejection on its return path before delivery. */
      relay_ptt_trace_reply(origin,dest,id,d,ingress,NULL,true);

      for (struct relay_client *c = rr_relay_clients; c; c = c->next) {
         if (!strcmp(c->id, id)) {
            const char *cmd = dict_get(d, "talk.cmd", ""), *room = dict_get(d, "talk.room", NULL);

            if (room && (!strcmp(cmd, "join") || !strcmp(cmd, "part")) && !strcmp(dict_get(d, "talk.session", ""), id)) {
               struct catalog *authority = rr_relay_room_catalog(room);

               if (!authority || strcmp(authority->owner, origin)) {
                  break;
               }
               rr_relay_wanted_set(c, origin, room, !strcmp(cmd, "join"));
               bool before = rr_relay_demand(origin, room);

               if (!strcmp(cmd, "part")) {
                  rr_relay_media_forget(c->client, origin, room);
               }
               rr_relay_update_membership(c->client, room, !strcmp(cmd, "join"));
               bool after = rr_relay_demand(origin, room);

               if (before != after) {
                  rr_relay_subscribe_upstream(origin, room, after);
               }
               dict_add(d, "talk.session", c->client->token);
            }

            if (!strcmp(dict_get(d, "msg.type", ""), "roomvoice")) {
               const char *voice_room = dict_get(d, "roomvoice.room", "");
               const char *voice_cmd = dict_get(d, "roomvoice.cmd", "");
               struct catalog *authority = rr_relay_room_catalog(voice_room);
               if (!authority || strcmp(authority->owner, origin) ||
                   !ws_client_in_room(c->client, voice_room)) {
                  break; /* Never accept voice from a different room owner. */
               }
               if (!strcmp(voice_cmd, "joined")) {
                  unsigned client_stream = rrserver_relay_roomvoice_mapping(
                     c->client, origin, voice_room,
                     dict_get_uint(d, "roomvoice.stream", 0), false);
                  if (!client_stream) {
                     Log(LOG_WARN, "roomvoice.mesh", "Unable to allocate voice stream for %s", voice_room);
                     break;
                  }
                  dict_add_uint(d, "roomvoice.stream", client_stream);
               } else if (!strcmp(voice_cmd, "frame")) {
                  if (!rrserver_relay_roomvoice_translate_reply(
                         c->client, origin, voice_room, d)) break;
               } else if (!strcmp(voice_cmd, "left")) {
                  rrserver_relay_roomvoice_mapping(c->client, origin, voice_room, 0, true);
               } else if (!strcmp(voice_cmd, "status") ||
                          !strcmp(voice_cmd, "changed") ||
                          !strcmp(voice_cmd, "speaker-left")) {
                  /* Remote owner stream IDs are never sent to the client. */
                  unsigned client_stream = rrserver_relay_roomvoice_mapping(
                     c->client, origin, voice_room,
                     dict_get_uint(d, "roomvoice.stream", 0), false);
                  if (!client_stream) break;
                  dict_add_uint(d, "roomvoice.stream", client_stream);
               }
            }

            if (!strcmp(dict_get(d, "msg.type", ""), "media")) {
               const char *media_cmd = dict_get(d, "media.cmd", "");
               struct relay_media *m = rr_relay_media_map(c->client, dict_get(d, "media.chan-uuid", ""), !strcmp(media_cmd, "available"));

               if (!m) {
                  break;
               }

               if (!strcmp(media_cmd, "available")) {
                  const char *room = dict_get(d, "media.room", "");
                  struct catalog *authority = rr_relay_room_catalog(room);

                  if (!authority || strcmp(authority->owner, origin) || !ws_client_in_room(c->client, room)) {
                     break;
                  }
                  snprintf(m->owner, sizeof(m->owner), "%s", origin);
                  snprintf(m->room, sizeof(m->room), "%s", room);
                  m->direction = dict_get_ulong(d, "media.dir", RR_BINFRAME_DIR_NA);
                  m->subsystem = dict_get_ulong(d, "media.subsys", 0);
               } else if (strcmp(m->owner, origin) || !ws_client_in_room(c->client, m->room)) {
                  break;
               }

               if (!strcmp(media_cmd, "subscribed")) {
                  m->owner_stream = dict_get_ulong(d, "media.stream", 0);
                  m->subscribed = true;
                  dict_add_ulong(d, "media.owner-stream", m->owner_stream);
                  dict_add_ulong(d, "media.stream", m->stream);

                  if (m->home) {
                     dict_del(d, "media.direct");
                     dict_del(d, "media.direct-candidates");
                     dict_del(d, "media.direct-key");
                     dict_del(d, "media.direct-ssrc");
                     dict_del(d, "media.direct-security");
                     dict_add(d, "media.transport", "ws");

                     if (!rrserver_direct_relay_grant(c->client, d, m->stream, m->direction)) {
                        Log(LOG_WARN, "relay.media", "Home RTP referral unavailable: room=%s channel=%s direction=%u stream=%u (client will use proxy)",
                            m->room, m->uuid, m->direction, m->stream);
                     }
                  }
               } else if (!strcmp(media_cmd, "pause") || !strcmp(media_cmd, "resume")) {
                  /* The signed owner and room were validated above. Only
                   * an established RX audio subscription can change state. */
                  if (!m->subscribed || m->direction != RR_BINFRAME_DIR_RX ||
                      m->subsystem != RR_BINFRAME_SUBSYS_AUDIO) {
                     break;
                  }
               } else if (!strcmp(media_cmd, "unsubscribed") || !strcmp(media_cmd, "chan-remove")) {
                  m->subscribed = false;
               } else if (!strcmp(media_cmd, "frame")) {
                  if (m->subscribed && rr_relay_media_reassemble(m, d)) {
                     struct rr_binframe frame;

                     if (!rr_binframe_parse(m->frame, m->size, &frame) && frame.hdr.stream == m->owner_stream) {
                        m->frame[11] = m->stream;

                        if (rrserver_transport_can_send_binary(c->client)) {
                           size_t limit = m->setup ? 262144u : 8192u;
                           size_t queued = rr_transport_queued_bytes(c->client->native_transport);

                           if (m->size <= limit && queued <= limit - m->size) {
                              rr_transport_send_binary_message(c->client->native_transport, m->frame, m->size);
                           }
                        }
                     }
                     free(m->frame);
                     m->frame = NULL;
                  }
                  break;
               }
            }

            if (!strcmp(dict_get(d, "msg.type", ""), "file")) {
               const char *original = dict_get(d, "file.path", "/");
               char virtual_path[1100];
               snprintf(virtual_path, sizeof(virtual_path), "/@%s%s", origin, original);
               dict_add(d, "file.path", virtual_path);
            }
            /* The signed envelope authenticated origin above. Keep relay
             * correlation inside the existing talk.data JSON object: the
             * compact wire schema does not allow invented talk.* fields. */
            if (!strcmp(dict_get(d, "msg.type", ""), "talk") &&
                !strcmp(dict_get(d, "talk.cmd", ""), "admin")) {
               dict *body = json2dict(dict_get(d, "talk.data", "{}"));
               if (body) {
                  dict_del(body, "mesh.reply.owner");
                  dict_del(body, "mesh.reply.relayed");
                  dict_add(body, "mesh.reply.owner", origin);
                  dict_add_bool(body, "mesh.reply.relayed", true);
                  char *json = dict2json(body);
                  if (json) {
                     dict_del(d, "talk.data");
                     dict_add(d, "talk.data", json);
                     free(json);
                  }
                  dict_free(body);
               }
            }
            rr_relay_deliver(c->client, d);
            break;
         }
      }
   } else if (!strcmp(kind, "state")) {
      const char *room = rr_relay_message_room(d);
      struct catalog *c = rr_relay_room_catalog(room);
      // State may come from an intermediate subscribed neighbor; its catalog
      // still identifies the only authority for this room.
      const char *authority = dict_get(envelope, "username", ""), *from = rrserver_links_route(origin);
      const char *toward = rrserver_links_route(authority);

      if (!c || !room || strcmp(c->owner, authority) || !from || !toward || strcmp(from, toward) || !rr_relay_state_demand(c->owner, room, d)) {
         goto done;
      }

      dict *client_state = dict_clone(d);

      if (client_state) {
         rr_relay_strip_catalog_identity(client_state);
         dict_del(client_state, "identity.destination");
         dict_del(client_state, "identity.username");

         for (struct relay_client *local = rr_relay_clients; local; local = local->next) {
            if (rr_relay_client_interested(local->client, room, client_state)) {
               rr_relay_deliver(local->client, client_state);
            }
         }

         dict_free(client_state);
      }
      /* Keep owner's signature in d for downstream forwarding. */
      rr_relay_publish_state(c->owner, room, d, atoi(dict_get(envelope, "ttl", "0")));
   } else if (!strcmp(kind, "close")) {
      struct remote_session **p = &rr_relay_remotes;
      while (*p) {
         struct remote_session *r = *p;

         if (!strcmp(r->origin, origin) && !strcmp(r->id, id)) {
            if (!rr_relay_remove_remote(p)) {
               p = &r->next;
            }
         } else {
            p = &r->next;
         }
      }
   }
done:
   dict_free(d);
   dict_free(envelope);
}

/* Send current discovery and users when a direct server link becomes ready. */
static void ready(const char *event, const char *node, rrconn_t *client, void *user) {
   if (node && *node) {
      g_hash_table_remove(relay_sync_health ? relay_sync_health : (relay_sync_health = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free)), node);
      relay_sync_peer(node);
      char label[192];
      Log(LOG_INFO, "relay.health", "Link connected: peer=%s; exchanging catalogs (not yet synchronized)",
          rrserver_links_format_node(node, label, sizeof(label)));
   }
   rr_relay_collect_local();
   rr_relay_users_poll(true);
   /* Revocations precede any catalog snapshot: a peer must install its revoked-key denylist before admitting replayed discovery entries. */
   rr_revocation_replay(node);
   rr_relay_send_catalogs(node);
   rrserver_relay_poll();

   for (struct directory *entry = rr_relay_directories; entry; entry = entry->next) {
      const char *route = rrserver_links_route(entry->node);

      if (!route || strcmp(route, node)) {
         rr_relay_send_owned(node, entry->node, "users", entry->users);
      }
   }
}

/* Release relay subscriptions and notify owners when a local session closes. */
static void close_client(const char *event, const char *data, rrconn_t *client, void *user) {
   rr_relay_media_forget(client, NULL, NULL);
   struct relay_client **p = &rr_relay_clients;
   while (*p) {
      struct relay_client *c = *p;

      if (c->client != client) {
         p = &c->next;
         continue;
      }
      char rooms[AUTOJOIN_LEN];
      snprintf(rooms, sizeof(rooms), "%s", client->rooms);
      *p = c->next;
      rr_relay_client_count--;

      for (struct catalog *entry = rr_relay_catalogs; entry; entry = entry->next) {
         if (!strcmp(dict_get(entry->descriptor, "object.type", ""), "node") && !rr_relay_local_owner(entry->owner)) {
            dict *d = dict_new();

            if (d) {
               rr_relay_packet(entry->owner, "close", c->id, NULL, d);
               dict_free(d);
            }
         }
      }

      char *save = NULL;

      for (char *room = strtok_r(rooms, ",", &save); room; room = strtok_r(NULL, ",", &save)) {
         struct catalog *entry = rr_relay_room_catalog(room);

         if (entry && !rr_relay_demand(entry->owner, room)) {
            rr_relay_subscribe_upstream(entry->owner, room, false);
         }
      }

      rr_relay_wanted_free(c);
      free(c);
   }
}

extern void rr_relay_catalog_peer_lost(const char *node);
/* Remove discovery and session state made unreachable by a lost link. */
static void lost(const char *event, const char *node, rrconn_t *client, void *user) {
   if (node && *node) {
      /* server.link.lost is also emitted for withdrawals of nodes behind another server. Only ready() creates direct-peer health entries. */
      gboolean direct_peer = relay_sync_health && g_hash_table_contains(relay_sync_health, node);

      if (direct_peer) {
         rr_relay_catalog_peer_lost(node);
      }

      /* Do not retain abandoned receive sessions across link generations:
       * a late timeout must not recreate a disconnected peer's health state. */
      if (catalog_receives) {
         GHashTableIter iter;
         gpointer key, value;
         g_hash_table_iter_init(&iter, catalog_receives);
         while (g_hash_table_iter_next(&iter, &key, &value)) {
            catalog_receive_t *r = value;

            if (strcmp(r->origin, node)) {
               continue;
            }
            Log(LOG_WARN, "relay.catalog", "RX interrupted by link loss: sync=%s received=%u/%u missing=%u; discarded partial snapshot", (char *)key,
                r->received, r->expected, r->expected > r->received ? r->expected - r->received : 0);
            g_hash_table_iter_remove(&iter);
         }
      }

      if (direct_peer) {
         g_hash_table_remove(relay_sync_health, node);
         char label[192];
         Log(LOG_WARN, "relay.health", "Direct link lost: peer=%s; catalog synchronization no longer healthy",
             rrserver_links_format_node(node, label, sizeof(label)));
      } else {
         char label[192];
         Log(LOG_INFO, "relay.health", "Remote node withdrawn: node=%s; direct peer links unaffected", rrserver_links_format_node(node, label, sizeof(label)));
      }
   }

   for (struct relay_client *local = rr_relay_clients; local; local = local->next) {
      for (struct wanted_room *w = local->wanted; w; w = w->next) {
         if (!rrserver_links_route(w->owner)) {
            w->pending = true;
         }
      }
   }

   struct relay_media *m = rr_relay_media_maps;
   while (m) {
      struct relay_media *next = m->next;

      if (*m->owner && !rrserver_links_route(m->owner)) {
         char owner[37];
         snprintf(owner, sizeof(owner), "%s", m->owner);
         rr_relay_media_forget(NULL, owner, NULL);
         m = rr_relay_media_maps;
      } else {
         m = next;
      }
   }
   struct subscription **sp = &rr_relay_subscriptions;
   while (*sp) {
      struct subscription *s = *sp;

      if ((!rr_relay_local_owner(s->owner) && !rrserver_links_route(s->owner)) || !rrserver_links_route(s->node)) {
         *sp = s->next;
         free(s);
         rr_relay_subscription_count--;
      } else {
         sp = &s->next;
      }
   }
   struct remote_session **rp = &rr_relay_remotes;
   while (*rp) {
      struct remote_session *r = *rp;

      if (!rrserver_links_route(r->origin)) {
         if (!rr_relay_remove_remote(rp)) {
            rp = &r->next;
         }
      } else {
         rp = &r->next;
      }
   }
   struct directory **dp = &rr_relay_directories;
   while (*dp) {
      struct directory *entry = *dp;

      if (!rr_relay_local_owner(entry->node) && !rrserver_links_route(entry->node)) {
         *dp = entry->next;
         dict_free(entry->users);
         free(entry);
      } else {
         dp = &entry->next;
      }
   }
   /* The link tree has already removed the withdrawn node and every descendant. Purge only catalog owners no longer reachable; do not invalidate or re-snapshot
    * unrelated branches. */
   unsigned removed_catalogs = 0;
   struct catalog **cp = &rr_relay_catalogs;
   while (*cp) {
      struct catalog *c = *cp;

      if (rr_relay_local_owner(c->owner) || rrserver_links_route(c->owner)) {
         cp = &c->next;
         continue;
      }
      const char *room = dict_get(c->descriptor, "catalog.room", NULL);

      if (room) {
         for (struct relay_client *local = rr_relay_clients; local; local = local->next) {
            if (ws_client_in_room(local->client, room)) {
               dict *state = dict_new();

               if (state) {
                  dict_add(state, "msg.type", "talk");
                  dict_add(state, "talk.cmd", "room-state");
                  dict_add(state, "talk.room", room);
                  dict_add_bool(state, "talk.connected", false);
                  ws_send_dict(NULL, local->client, state, WEBSOCKET_OP_TEXT);
                  dict_free(state);
               }
               rr_relay_update_membership(local->client, room, false);
               char owner_label[192], withdrawn_label[192];
               rrserver_links_format_node(c->owner, owner_label, sizeof(owner_label));
               rrserver_links_format_node(node, withdrawn_label, sizeof(withdrawn_label));
               ws_send_error(local->client,
                             "Room %s unavailable: owner=%s (uuid=%s); mesh route withdrawn via node=%s. "
                             "Remote subscriptions resume after the route returns and catalog synchronization completes.",
                             room, owner_label, c->owner, withdrawn_label);
            }
         }
      }
      const char *uuid = dict_get(c->descriptor, "object.uuid", NULL);

      if (uuid) {
         dict *removed = dict_new();

         if (removed) {
            dict_add(removed, "msg.type", "object");
            dict_add(removed, "object.cmd", "removed");
            dict_add(removed, "object.uuid", uuid);
            rrserver_objects_remote(NULL, removed);
            dict_free(removed);
         }
      }
      *cp = c->next;
      dict_free(c->descriptor);
      free(c);
      rr_relay_catalog_count--;
      removed_catalogs++;
   }

   if (removed_catalogs) {
      char label[192];
      Log(LOG_INFO, "relay.catalog",
          "Topology withdrawal %s: purged %u unreachable catalog descriptors; %zu remain (%zu total before withdrawal); unaffected branches retained, no full "
          "resync",
          rrserver_links_format_node(node, label, sizeof(label)), removed_catalogs, rr_relay_catalog_count, rr_relay_catalog_count + removed_catalogs);
   }
}

/* A revoked grant is gone even if the backend rejected its first key-up. Keep retrying from the owning session, independently of grant lifetime. */
static void retry_remote_ptt(struct remote_session *r, uint64_t at) {
   if (!r->client.is_ptt || rrserver_direct_tx_ready(&r->client, r->client.ptt_room) || rrserver_relay_proxy_tx_active(&r->client, r->client.ptt_room, at)) {
      r->release_retry = 0;

      return;
   }

   if (at < r->release_retry) {
      return;
   }
   const uint64_t timeout_us = rr_relay_proxy_tx_timeout_us(r->client.ptt_room);
   const gboolean subscribed = rr_relay_proxy_tx_subscribed(r, r->client.ptt_room);
   const long long last_audio_ms = r->proxy_frame && at >= r->proxy_frame ?
      (long long)((at - r->proxy_frame) / 1000) : -1LL;
   const long long grace_ms = r->proxy_started && at >= r->proxy_started ?
      (long long)((at - r->proxy_started) / 1000) : -1LL;
   Log(LOG_WARN, "relay.ptt",
       "Releasing remote PTT: user=%s room=%s reason=%s "
       "direct_tx=unavailable proxy_subscribed=%s accepted_audio_age_ms=%lld "
       "proxy_start_age_ms=%lld watchdog_ms=%llu. "
       "Check relay TX media subscription, PTT authorization, stream mapping "
       "and accepted encoded audio frames; this is not the backend hardware watchdog.",
       r->client.chatname, r->client.ptt_room,
       !subscribed ? "NO_AUTHORIZED_PROXY_TX_CHANNEL" :
       last_audio_ms < 0 ? "NO_ACCEPTED_TX_AUDIO" : "TX_AUDIO_STALE",
       subscribed ? "yes" : "no", last_audio_ms, grace_ms,
       (unsigned long long)(timeout_us / 1000));
   ws_release_ptt_on_disconnect(&r->client);
   r->release_retry = r->client.is_ptt ? at + UINT64_C(1000000) : 0;
}

/* Expire media fragments, retry sessions and reconcile catalogs/user directories. */
extern void rr_relay_catalog_pump(void);
static void rpc_expired_notice(const char *correlation,const char *peer,
                               const char *client,void *unused) {
   (void)unused;
   dict *d=dict_new();
   if(!d)return;
   dict_add(d,"correlation",correlation);
   dict_add(d,"peer",peer);
   dict_add(d,"reason","timeout");
   if(client && *client) {
      dict_add(d,"client",client);
      event_emit_dict("routing.server.rpc.timeout",NULL,d);
   } else event_emit_dict("cluster.rpc.timeout",NULL,d);
   dict_free(d);
}
void rrserver_relay_poll(void) {
   /* This runs on the relay event thread, never the audio executor. */
   static gint64 last_rpc_sweep_us;
   const gint64 rpc_now_us=g_get_monotonic_time();
   if(!last_rpc_sweep_us || rpc_now_us<last_rpc_sweep_us ||
      rpc_now_us-last_rpc_sweep_us>=G_USEC_PER_SEC) {
      last_rpc_sweep_us=rpc_now_us;
      (void)rrserver_rpc_pending_expire_clients(
         (uint64_t)(g_get_real_time()/1000),rpc_expired_notice,NULL);
   }
   rr_relay_catalog_pump();

   /* Expire incomplete snapshots even if no new catalog-begin arrives. This also bounds memory retained after interrupted transfers. */
   if (catalog_receives) {
      gint64 at = g_get_monotonic_time();
      GHashTableIter iter;
      gpointer key, value;
      g_hash_table_iter_init(&iter, catalog_receives);
      while (g_hash_table_iter_next(&iter, &key, &value)) {
         catalog_receive_t *r = value;

         if (at - r->started < 60 * G_USEC_PER_SEC) {
            continue;
         }
         char label[192];
         Log(LOG_WARN, "relay.catalog",
             "RX expired: sync=%s source=%s synchronized=%u/%u missing=%u accepted=%u rejected=%u elapsed=%.1f s; no end marker received", (char *)key,
             rrserver_links_format_node(r->origin, label, sizeof(label)), r->received, r->expected, r->expected > r->received ? r->expected - r->received : 0,
             r->accepted, r->rejected, (double)(at - r->started) / G_USEC_PER_SEC);
         rr_relay_sync_status(r->origin, true, false);
         g_hash_table_iter_remove(&iter);
      }
   }

   for (struct relay_media *m = rr_relay_media_maps; m; m = m->next) {
      if (m->frame && (uint64_t)mono_us() - m->started > (m->setup ? 1000000 : 100000)) {
         free(m->frame);
         m->frame = NULL;
      }
   }

   struct remote_session **pending = &rr_relay_remotes;
   while (*pending) {
      struct remote_session *r = *pending;

      if (!r->client.authenticated || !r->client.user || !r->client.user->enabled || r->client.user->password_change_required ||
          (r->client.user->password_expires && r->client.user->password_expires <= now)) {
         if (!rr_relay_remove_remote(pending)) {
            pending = &r->next;
         }
      } else {
         retry_remote_ptt(r, mono_us());
         pending = &r->next;
      }
   }

   if (!rr_relay_initialized && *rrserver_links_node()) {
      rr_relay_collect_local();
      rr_relay_initialized = true;
   }

   if (!*rrserver_links_node()) {
      return;
   }

   static long long catalog_at;

   if (rr_relay_catalog_dirty || mono_ms() - catalog_at >= 30000) {
      catalog_at = mono_ms();
      rr_relay_refresh_catalog();
   }

   for (struct relay_client *client = rr_relay_clients; client; client = client->next) {
      if (!client->client->authenticated || !client->client->user || client->retry_at > mono_ms()) {
         continue;
      }

      for (struct wanted_room *w = client->wanted; w; w = w->next) {
         if (!w->pending) {
            continue;
         }
         struct catalog *c = rr_relay_room_catalog(w->room);

         if (!w->pending || !c || strcmp(c->owner, w->owner) || !rrserver_links_route(w->owner)) {
            continue;
         }
         dict *join = dict_new();

         if (join) {
            dict_add(join, "msg.type", "talk");
            dict_add(join, "talk.cmd", "join");
            dict_add(join, "talk.target", w->room);
            dict_add_ulong(join, "relay.deadline", now + 10);

            if (rr_relay_packet(w->owner, "request", client->id, client->client->user->name, join)) {
               w->pending = false;
            }
            dict_free(join);
         }
         client->retry_at = mono_ms() + 1000;
      }
   }

   rr_relay_users_poll(false);
}

/* Register relay listeners once on the server event loop. */
void rrserver_relay_register_events(void) {
   rrserver_rpc_services_init();
   rr_relay_users_register();
   event_on("room.add", rr_relay_dirty, NULL);
   event_on("room.delete", rr_relay_dirty, NULL);
   event_on("room.vfo", rr_relay_dirty, NULL);
   event_on("object.model.added", rr_relay_dirty, NULL);
   event_on("object.model.removed", rr_relay_dirty, NULL);
   event_on("object.model.schema", rr_relay_dirty, NULL);
   event_on("rehash", rr_relay_gst_catalog_invalidate, NULL);
   event_on("server.link.application", receive, NULL);
   event_on("server.link.ready", ready, NULL);
   event_on("server.link.lost", lost, NULL);
   event_on("serial.session.closed", close_client, NULL);
   event_on("protocol.object.close", close_client, NULL);
   event_on(RR_SERVER_ROSTER_EVENT, rr_relay_roster, NULL);
   event_on_binary(RR_MEDIA_CATALOG_EVENT, rr_relay_media_catalog, NULL);
   event_on_binary(RR_SERVER_TALKER_EVENT, rr_relay_remote_talker, NULL);
   event_on_binary(RR_MEDIA_BINARY_EVENT, rr_relay_media_outgoing, NULL);
   event_on_binary(RR_MEDIA_INBOUND_EVENT, rr_relay_media_incoming, NULL);
   event_on_binary("media.frame.tx.channel", rr_relay_proxy_tx_frame, NULL);
   event_on_binary(RR_MEDIA_FANOUT_EVENT, rr_relay_media_fanout, NULL);
   event_on_binary(RR_MEDIA_DEMAND_EVENT, rr_relay_media_demand, NULL);
   event_on_binary(RR_SERVER_ROUTE_EVENT, route_request, NULL);
   event_on_binary(RR_SERVER_SEND_EVENT, rr_relay_send_remote, NULL);
   event_on_binary(RR_SERVER_PUBLISH_EVENT, rr_relay_publish, NULL);
}

/* Release relay-owned catalogs, subscriptions and sessions during shutdown. */
void rrserver_relay_fini(void) {
   rrserver_message_routes_reset();
   rrserver_rpc_services_fini();
   rrserver_rpc_pending_clear();
   if(node_event_quotas) {
      g_hash_table_destroy(node_event_quotas);
      node_event_quotas=NULL;
   }
   rr_relay_media_forget(NULL, NULL, NULL);
   while (rr_relay_directories) {
      struct directory *entry = rr_relay_directories;
      rr_relay_directories = entry->next;
      dict_free(entry->users);
      free(entry);
   }
   while (rr_relay_catalogs) {
      struct catalog *c = rr_relay_catalogs;
      rr_relay_catalogs = c->next;
      dict_free(c->descriptor);
      free(c);
   }
   while (rr_relay_clients) {
      struct relay_client *c = rr_relay_clients;
      rr_relay_clients = c->next;
      rr_relay_wanted_free(c);
      free(c);
   }
   while (rr_relay_remotes && rr_relay_remove_remote(&rr_relay_remotes)) {
   }
   while (rr_relay_subscriptions) {
      struct subscription *s = rr_relay_subscriptions;
      rr_relay_subscriptions = s->next;
      free(s);
   }

   if (catalog_receives) {
      g_hash_table_destroy(catalog_receives);
      catalog_receives = NULL;
   }

   if (relay_sync_health) {
      g_hash_table_destroy(relay_sync_health);
      relay_sync_health = NULL;
   }
   rr_relay_catalog_count = rr_relay_client_count = rr_relay_remote_count = rr_relay_subscription_count = rr_relay_wanted_count = 0;
   rr_relay_initialized = false;
   rr_relay_users_reset();
}

/* Visit borrowed remote sessions synchronously on the server thread. */
void rrserver_relay_visit_sessions(void (*visit)(rrconn_t *, void *), void *data) {
   if (!visit) {
      return;
   }

   for (struct remote_session *r = rr_relay_remotes; r; r = r->next) {
      visit(&r->client, data);
   }
}
