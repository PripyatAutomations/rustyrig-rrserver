/* SPDX-License-Identifier: GPL-2.0-only */
#include "message.routes.h"
#include "audio.routing.h"
#include "rpc.services.h"
#include "rpc.pending.h"
#include <rrserver/relay.h>
#include <rrserver/link.h>
#include <rrserver/globalstate.h>
#include <librrprotocol/wire.h>
#include <librrprotocol/server.events.h>
#include <librustyrig/message.route.h>
#include <librustyaxe/core.h>
#include <glib.h>
#include <string.h>
/* Immutable compiled MESSAGE graph, borrowed on the control thread.
 * A revisioned Apply replaces the cache; in-flight event handlers retain a
 * reference to their old snapshot until they finish. No graph mutex is held
 * across a script event or a mesh send. */
typedef struct {
   rr_audio_route_document_t *doc;
   rr_audio_graph_t *graph;
   uint64_t generation;
   unsigned refs;
} message_snapshot_t;
static GMutex message_cache_lock;
static message_snapshot_t *message_cache;
static void message_snapshot_free(message_snapshot_t *entry) {
   if(!entry)return;
   rr_audio_graph_free(entry->graph);
   g_free(entry->doc);
   g_free(entry);
}
static void message_snapshot_release(message_snapshot_t *entry) {
   if(!entry)return;
   bool dead=false;
   g_mutex_lock(&message_cache_lock);
   g_assert(entry->refs>0u);
   dead=--entry->refs==0u;
   g_mutex_unlock(&message_cache_lock);
   if(dead)message_snapshot_free(entry);
}
static void trunk_probe_clear(void);
void rrserver_message_routes_reset(void) {
   /* Teardown revokes both compiled graph and all outstanding probe leases.
    * A restarted relay must never inherit an old connected indicator. */
   g_mutex_lock(&message_cache_lock);
   message_snapshot_t *old=message_cache;
   message_cache=NULL;
   g_mutex_unlock(&message_cache_lock);
   message_snapshot_release(old);
   trunk_probe_clear();
}
static message_snapshot_t *message_snapshot_acquire(void) {
   for(unsigned attempt=0;attempt<3u;attempt++) {
      const uint64_t version=rrserver_audio_routing_generation();
      g_mutex_lock(&message_cache_lock);
      message_snapshot_t *entry=message_cache;
      if(entry && entry->generation==version) {
         ++entry->refs;
         g_mutex_unlock(&message_cache_lock);
         return entry;
      }
      g_mutex_unlock(&message_cache_lock);
      message_snapshot_t *prepared=g_new0(message_snapshot_t,1);
      if(!prepared)return NULL;
      prepared->doc=g_new0(rr_audio_route_document_t,1);
      bool valid=prepared->doc &&
         rrserver_audio_routing_sink_snapshot_versioned(
            prepared->doc,&prepared->generation);
      prepared->graph=valid?
         rr_audio_route_document_message_graph(prepared->doc):NULL;
      if(!prepared->graph) {
         message_snapshot_free(prepared);
         return NULL; /* fail closed: never use an invalid saved graph */
      }
      if(rrserver_audio_routing_generation()!=prepared->generation) {
         message_snapshot_free(prepared);
         continue; /* Apply raced with our slow graph preparation */
      }
      prepared->refs=1u; /* cache ownership */
      g_mutex_lock(&message_cache_lock);
      entry=message_cache;
      if(entry && entry->generation==prepared->generation) {
         ++entry->refs;
         g_mutex_unlock(&message_cache_lock);
         message_snapshot_free(prepared);
         return entry;
      }
      message_cache=prepared;
      ++prepared->refs; /* caller ownership */
      g_mutex_unlock(&message_cache_lock);
      message_snapshot_release(entry);
      return prepared;
   }
   return NULL;
}
/* Small control-plane handshake table. A positive status requires a
 * fresh authenticated echo from the exact peer AND a currently committed
 * local outbound wire. It is not a media stream or PTT authorization. */
#define RR_TRUNK_PROBE_MAX 128u
#define RR_TRUNK_PROBE_INTERVAL_US (5 * G_USEC_PER_SEC)
#define RR_TRUNK_PROBE_EXPIRY_US (13 * G_USEC_PER_SEC)
typedef struct {
   char id[64],peer[37],endpoint[65],nonce[37];
   gint64 last_sent_us,last_ack_us;
   uint64_t generation;
   rr_remote_audio_offer_t local_offer,remote_offer;
   bool remote_audio_known;
} trunk_probe_t;
static GMutex probe_lock;
static trunk_probe_t probes[RR_TRUNK_PROBE_MAX];
static unsigned probe_count;
static uint64_t probe_generation=UINT64_MAX;
static void trunk_probe_clear(void) {
   g_mutex_lock(&probe_lock);
   memset(probes,0,sizeof(probes));
   probe_count=0u;
   probe_generation=UINT64_MAX;
   g_mutex_unlock(&probe_lock);
}
static trunk_probe_t *probe_get_locked(const char *id,const char *peer,
                                      const char *endpoint,uint64_t gen,
                                      bool allocate) {
   if(probe_generation!=gen) {
      memset(probes,0,sizeof(probes));probe_count=0;
      probe_generation=gen;
   }
   for(unsigned i=0;i<probe_count;i++) {
      trunk_probe_t *t=&probes[i];
      if(!strcmp(t->id,id) && !g_ascii_strcasecmp(t->peer,peer) &&
         !strcmp(t->endpoint,endpoint))return t;
   }
   if(!allocate || probe_count>=RR_TRUNK_PROBE_MAX)return NULL;
   trunk_probe_t *t=&probes[probe_count++];
   g_strlcpy(t->id,id,sizeof(t->id));
   g_strlcpy(t->peer,peer,sizeof(t->peer));
   g_strlcpy(t->endpoint,endpoint,sizeof(t->endpoint));
   t->generation=gen;
   return t;
}
/* V2 authenticated pair probe: UUID|canonical independent LQ/HQ offer.
 * The offer describes configured codec/rate/channels and actual saved
 * direction-specific PCM cables, not media activity or a TX permission.
 * Both sides must explicitly advertise reciprocal directions per lane. */
#define RR_TRUNK_PROBE_BODY 256u
static bool probe_body_parse(const char *body,char nonce[37],
                             rr_remote_audio_offer_t *offer) {
   if(!body || strlen(body)>=RR_TRUNK_PROBE_BODY || !offer)return false;
   const char *sep=strchr(body,'|');
   if(!sep || sep-body!=36)return false;
   memcpy(nonce,body,36);nonce[36]=0;
   return g_uuid_string_is_valid(nonce) &&
      rr_remote_audio_offer_parse(sep+1,offer);
}
static bool probe_body_format(const char *nonce,
                             const rr_remote_audio_offer_t *offer,
                             char out[RR_TRUNK_PROBE_BODY]) {
   char encoded[192];
   if(!nonce || !g_uuid_string_is_valid(nonce) ||
      !rr_remote_audio_offer_encode(offer,encoded,sizeof(encoded)))return false;
   int n=g_snprintf(out,RR_TRUNK_PROBE_BODY,"%s|%s",nonce,encoded);
   return n>0 && n<RR_TRUNK_PROBE_BODY;
}
static bool trunk_saved_offer(const rr_audio_route_addon_t *addon,
       const rr_audio_route_document_t *doc,rr_remote_audio_offer_t *offer) {
   if(!addon || !offer)return false;
   *offer=(rr_remote_audio_offer_t){0};
   if(strcmp(addon->plugin_id,RR_AUDIO_ROUTE_MESSAGE_TRUNK_PAIR_PLUGIN))
      return true; /* MESSAGE-only legacy trunk */
   if(!rr_remote_audio_config_from_trunk(addon,&offer->config))return false;
   if(rr_audio_route_remote_pcm_lane_block_ready(doc,addon->id,false,false))
      offer->lq_directions|=RR_REMOTE_AUDIO_DIR_TX;
   if(rr_audio_route_remote_pcm_lane_block_ready(doc,addon->id,true,false))
      offer->lq_directions|=RR_REMOTE_AUDIO_DIR_RX;
   if(rr_audio_route_remote_pcm_lane_block_ready(doc,addon->id,false,true))
      offer->hq_directions|=RR_REMOTE_AUDIO_DIR_TX;
   if(rr_audio_route_remote_pcm_lane_block_ready(doc,addon->id,true,true))
      offer->hq_directions|=RR_REMOTE_AUDIO_DIR_RX;
   return rr_remote_audio_config_valid(&offer->config);
}
static bool lane_agreed(const rr_remote_audio_offer_t *local,
      const rr_remote_audio_offer_t *remote,bool hq,bool incoming) {
   const rr_remote_audio_profile_t *lp=hq?&local->config.hq:&local->config.lq;
   const rr_remote_audio_profile_t *rp=hq?&remote->config.hq:&remote->config.lq;
   const guint8 ld=hq?local->hq_directions:local->lq_directions;
   const guint8 rd=hq?remote->hq_directions:remote->lq_directions;
   const guint8 local_bit=incoming?RR_REMOTE_AUDIO_DIR_RX:RR_REMOTE_AUDIO_DIR_TX;
   const guint8 remote_bit=incoming?RR_REMOTE_AUDIO_DIR_TX:RR_REMOTE_AUDIO_DIR_RX;
   return lp->codec!=RR_REMOTE_AUDIO_OFF &&
      rr_remote_audio_profiles_compatible(lp,rp) &&
      (ld&local_bit)!=0u && (rd&remote_bit)!=0u;
}
static bool probe_topic_parse(const char *topic,const char *prefix,
                              const char **endpoint) {
   const size_t len=strlen(prefix);
   if(!topic || !g_str_has_prefix(topic,prefix) || !topic[len] ||
      strlen(topic+len)>64u)return false;
   for(const char *p=topic+len;*p;p++)
      if(!g_ascii_isalnum(*p) && *p!='.' && *p!='_' && *p!='-')
         return false;
   *endpoint=topic+len;
   return true;
}
static bool trunk_lane_configured(const rr_audio_route_document_t *doc,
                                   const char *id,bool incoming) {
   return rr_audio_route_message_block_ready(doc,id,incoming) ||
          rr_audio_route_remote_pcm_block_ready(doc,id,incoming);
}
void rrserver_message_routes_probe_poll(void) {
   if(!cfg_get_bool("mesh.node-messages.enabled",false) ||
      !cfg_get_bool("mesh.message-trunks.enabled",false))return;
   message_snapshot_t *snap=message_snapshot_acquire();
   if(!snap)return;
   const gint64 now=g_get_monotonic_time();
   /* Multiple admins may subscribe simultaneously. Throttle globally
    * before the per-endpoint checks, otherwise each viewer would multiply
    * pair-probe traffic and exhaust the existing node-event quota. */
   static gint64 last_global_probe_us;
   if(last_global_probe_us>0 && now>=last_global_probe_us &&
      now-last_global_probe_us<250000) {
      message_snapshot_release(snap);
      return;
   }
   last_global_probe_us=now;
   /* Round-robin across endpoints, max two probes per viewer tick.
    * At 250 ms minimum interval this uses <=8 probes/s, leaving
    * space under the existing 20 node-events/sec peer quota for traffic. */
   static unsigned next_probe_index;
   const unsigned count=snap->doc->addon_count;
   unsigned emitted=0;
   const unsigned start=count?next_probe_index%count:0u;
   for(unsigned step=0;step<count && emitted<2u;step++) {
      const unsigned i=(start+step)%count;
      const rr_audio_route_addon_t *node=&snap->doc->addons[i];
      rr_message_trunk_t trunk={0};bool output=false;
      if(!rr_audio_route_message_trunk_config(node,&trunk,&output) ||
         (output && !trunk.paired) ||
         !trunk_lane_configured(snap->doc,node->id,false))
         continue;
      rr_remote_audio_offer_t local_offer={0};
      if(!trunk_saved_offer(node,snap->doc,&local_offer))continue;
      char nonce[37]={0};
      g_mutex_lock(&probe_lock);
      trunk_probe_t *slot=probe_get_locked(node->id,trunk.remote_node,
                                  trunk.endpoint,snap->generation,true);
      if(slot && (!slot->last_sent_us ||
                  now-slot->last_sent_us>=RR_TRUNK_PROBE_INTERVAL_US)) {
         gchar *random=g_uuid_string_random();
         if(random) {
            g_strlcpy(slot->nonce,random,sizeof(slot->nonce));
            g_strlcpy(nonce,random,sizeof(nonce));
            g_free(random);
            slot->last_sent_us=now;
            slot->local_offer=local_offer;
            slot->remote_audio_known=false;
            slot->remote_offer=(rr_remote_audio_offer_t){0};
         }
      }
      g_mutex_unlock(&probe_lock);
      if(!*nonce)continue;
      char topic[96],offer[RR_TRUNK_PROBE_BODY];
      if(!probe_body_format(nonce,&local_offer,offer))continue;
      g_snprintf(topic,sizeof(topic),"user.trunk-probe.request.%s",trunk.endpoint);
      (void)rrserver_relay_node_message(trunk.remote_node,topic,offer);
      emitted++;
      next_probe_index=(i+1u)%count;
   }
   message_snapshot_release(snap);
}
bool rrserver_message_routes_probe_ingest(const char *origin,
                                          const char *topic,const char *body) {
   const char *endpoint=NULL;
   bool ack=probe_topic_parse(topic,"user.trunk-probe.ack.",&endpoint);
   if(!ack && !probe_topic_parse(topic,"user.trunk-probe.request.",&endpoint))
      return false;
   /* Return true for all parsed probe topics, including rejected payloads,
    * so probes can never escape to ordinary script MESSAGE dispatch. */
   if(!cfg_get_bool("mesh.node-messages.enabled",false) ||
      !cfg_get_bool("mesh.message-trunks.enabled",false) ||
      !origin || !g_uuid_string_is_valid(origin) || !body)return true;
   char nonce[37];
   rr_remote_audio_offer_t offered={0};
   if(!probe_body_parse(body,nonce,&offered))return true;
   message_snapshot_t *snap=message_snapshot_acquire();
   if(!snap)return true;
   if(ack) {
      const gint64 now=g_get_monotonic_time();
      g_mutex_lock(&probe_lock);
      for(unsigned i=0;i<probe_count;i++) {
         trunk_probe_t *slot=&probes[i];
         if(probe_generation==snap->generation &&
            slot->generation==snap->generation &&
            !g_ascii_strcasecmp(slot->peer,origin) &&
            !strcmp(slot->endpoint,endpoint) &&
            !g_ascii_strcasecmp(slot->nonce,nonce) &&
            slot->last_sent_us>0 && now>=slot->last_sent_us &&
            now-slot->last_sent_us<RR_TRUNK_PROBE_EXPIRY_US) {
            slot->last_ack_us=now;
            slot->remote_audio_known=true;
            slot->remote_offer=offered;
            slot->nonce[0]=0; /* one-time acknowledgement */
         }
      }
      g_mutex_unlock(&probe_lock);
   } else if(rr_audio_route_trunk_peer_ready(snap->doc,origin,
                                               endpoint,true)) {
      /* Return the actual receiver-side profile for this endpoint.
       * Message connectivity is still valid when audio disagrees; a
       * mismatched pair can never be used to auto-start media. */
      rr_remote_audio_offer_t return_audio={0};
      bool found=false;
      g_mutex_lock(&probe_lock);
      for(unsigned i=0;i<snap->doc->addon_count;i++) {
         const rr_audio_route_addon_t *node=&snap->doc->addons[i];
         rr_message_trunk_t t={0};
         bool output=false;
         if(!rr_audio_route_message_trunk_config(node,&t,&output) ||
            (!output && !t.paired) ||
            g_ascii_strcasecmp(t.remote_node,origin) ||
            strcmp(t.endpoint,endpoint) ||
            !trunk_lane_configured(snap->doc,node->id,true))
            continue;
         rr_remote_audio_offer_t receiver_audio={0};
         if(!trunk_saved_offer(node,snap->doc,&receiver_audio))continue;
         if(!found) {
            return_audio=receiver_audio;
            found=true;
         }
         trunk_probe_t *slot=probe_get_locked(node->id,t.remote_node,
                              t.endpoint,snap->generation,true);
         if(slot) {
            slot->last_ack_us=g_get_monotonic_time();
            slot->local_offer=receiver_audio;
            slot->remote_audio_known=true;
            slot->remote_offer=offered;
         }
      }
      g_mutex_unlock(&probe_lock);
      char reply_topic[96],reply_body[RR_TRUNK_PROBE_BODY];
      g_snprintf(reply_topic,sizeof(reply_topic),
                 "user.trunk-probe.ack.%s",endpoint);
      if(found && probe_body_format(nonce,&return_audio,reply_body))
         (void)rrserver_relay_node_message(origin,reply_topic,reply_body);
   }
   message_snapshot_release(snap);
   return true;
}
/* Short-lived, direction- and lane-specific candidate admission only.
 * No worker starts, stream is delivered or TX/PTT permission is granted. */
bool rrserver_message_routes_pcm_admit_lane(const char *block_id,
     bool incoming,bool hq,rr_remote_audio_profile_t *profile,
     char peer[37],char endpoint[65]) {
   if(!block_id || !*block_id || strlen(block_id)>=64u ||
      !cfg_get_bool("mesh.node-messages.enabled",false) ||
      !cfg_get_bool("mesh.message-trunks.enabled",false))return false;
   message_snapshot_t *snap=message_snapshot_acquire();
   if(!snap)return false;
   bool allowed=false;
   const gint64 now=g_get_monotonic_time();
   for(unsigned i=0;i<snap->doc->addon_count;i++) {
      const rr_audio_route_addon_t *node=&snap->doc->addons[i];
      if(strcmp(node->id,block_id) ||
         strcmp(node->plugin_id,RR_AUDIO_ROUTE_MESSAGE_TRUNK_PAIR_PLUGIN))
         continue;
      rr_message_trunk_t binding={0};
      rr_remote_audio_offer_t local={0};
      if(!rr_audio_route_message_trunk_config(node,&binding,NULL) ||
         !trunk_saved_offer(node,snap->doc,&local) ||
         !rr_audio_route_remote_pcm_lane_block_ready(
                snap->doc,block_id,incoming,hq) ||
         !rrserver_links_route(binding.remote_node))break;
      const rr_remote_audio_profile_t *saved=hq?&local.config.hq:&local.config.lq;
      if(saved->codec==RR_REMOTE_AUDIO_OFF)break;
      g_mutex_lock(&probe_lock);
      trunk_probe_t *slot=probe_get_locked(block_id,binding.remote_node,
                                   binding.endpoint,snap->generation,false);
      allowed=slot && slot->generation==snap->generation &&
         slot->last_ack_us>0 && now>=slot->last_ack_us &&
         now-slot->last_ack_us<RR_TRUNK_PROBE_EXPIRY_US &&
         slot->remote_audio_known &&
         lane_agreed(&local,&slot->remote_offer,hq,incoming) &&
         /* A saved edit after the probe invalidates it even if the
          * compiled graph generation has not yet advanced. */
         rr_remote_audio_offers_compatible(&local,&slot->local_offer);
      g_mutex_unlock(&probe_lock);
      if(allowed && rrserver_audio_routing_generation()==snap->generation) {
         if(profile)*profile=*saved;
         if(peer)g_strlcpy(peer,binding.remote_node,37);
         if(endpoint)g_strlcpy(endpoint,binding.endpoint,65);
      } else allowed=false;
      break;
   }
   message_snapshot_release(snap);
   return allowed;
}
/* Unqualified legacy callers are unambiguous only with one active lane.
 * A two-lane trunk MUST use the lane-qualified admission entry point. */
bool rrserver_message_routes_pcm_admit(const char *block_id,bool incoming,
      rr_remote_audio_profile_t *profile,char peer[37],char endpoint[65]) {
   message_snapshot_t *snap=message_snapshot_acquire();
   if(!snap)return false;
   bool hq=false,unique=false;
   for(unsigned i=0;i<snap->doc->addon_count;i++) {
      const rr_audio_route_addon_t *node=&snap->doc->addons[i];
      if(strcmp(node->id,block_id?block_id:""))continue;
      rr_remote_audio_config_t config={0};
      if(rr_remote_audio_config_from_trunk(node,&config)) {
         const bool lq=config.lq.codec!=RR_REMOTE_AUDIO_OFF;
         const bool high=config.hq.codec!=RR_REMOTE_AUDIO_OFF;
         unique=lq!=high;
         hq=high;
      }
      break;
   }
   message_snapshot_release(snap);
   return unique && rrserver_message_routes_pcm_admit_lane(
      block_id,incoming,hq,profile,peer,endpoint);
}

char *rrserver_message_routes_status_batch(void) {
   message_snapshot_t *snap=message_snapshot_acquire();
   if(!snap)return g_strdup("");
   GString *row=g_string_sized_new(256);
   if(!row) {message_snapshot_release(snap);return NULL;}
   const gint64 now=g_get_monotonic_time();
   for(unsigned i=0;i<snap->doc->addon_count;i++) {
      const rr_audio_route_addon_t *node=&snap->doc->addons[i];
      rr_message_trunk_t trunk={0};bool output=false;
      if(!rr_audio_route_message_trunk_config(node,&trunk,&output))continue;
      const bool tx=(trunk.paired || !output) &&
         trunk_lane_configured(snap->doc,node->id,false);
      const bool rx=(trunk.paired || output) &&
         trunk_lane_configured(snap->doc,node->id,true);
      rr_remote_audio_offer_t local={0};
      const bool config_valid=trunk_saved_offer(node,snap->doc,&local);
      const bool lq=local.config.lq.codec!=RR_REMOTE_AUDIO_OFF;
      const bool hq=local.config.hq.codec!=RR_REMOTE_AUDIO_OFF;
      const bool dual_lane=lq && hq;
      const bool wired=local.lq_directions || local.hq_directions;
      const char *state="unwired";
      const char *audio_state=!config_valid?"invalid":
         !lq && !hq?"off":!wired?"unwired":
         dual_lane?"dual-pending":"pending";
      if(tx || rx) {
         state="disconnected";
         if(rrserver_links_route(trunk.remote_node)) {
            state="connecting";
            g_mutex_lock(&probe_lock);
            trunk_probe_t *slot=probe_get_locked(node->id,trunk.remote_node,
                         trunk.endpoint,snap->generation,false);
            if(slot && slot->last_ack_us && now>=slot->last_ack_us &&
               now-slot->last_ack_us<RR_TRUNK_PROBE_EXPIRY_US) {
               state="connected";
               if(config_valid && wired && slot->remote_audio_known) {
                  unsigned available=0,agreed=0;
                  const guint8 dirs[2]={local.lq_directions,local.hq_directions};
                  for(unsigned lane=0;lane<2;lane++) {
                     const bool high=lane==1;
                     if(dirs[lane]&RR_REMOTE_AUDIO_DIR_TX) {
                        available++;
                        if(lane_agreed(&local,&slot->remote_offer,high,false))agreed++;
                     }
                     if(dirs[lane]&RR_REMOTE_AUDIO_DIR_RX) {
                        available++;
                        if(lane_agreed(&local,&slot->remote_offer,high,true))agreed++;
                     }
                  }
                  audio_state=!agreed?"mismatch":
                     agreed==available?"compatible":"partial";
               }
            }
            g_mutex_unlock(&probe_lock);
         }
      }
      /* Native add-on identifiers are constrained to [A-Za-z0-9_.-]. */
      g_string_append_printf(row,"%s=%s,%s;",node->id,state,audio_state);
   }
   message_snapshot_release(snap);
   return g_string_free(row,FALSE);
}
typedef struct {
   const rr_audio_route_document_t *doc;
   const rr_audio_graph_t *graph;
   const char *origin;
   unsigned accepted;
   bool incoming;
   /* An RPC reply caused by an authenticated incoming request must leave
    * only toward that very peer, even if the saved graph has more cables. */
   const char *reply_to_peer;
   bool reply_only, trunk_only, secure;
   uint64_t generation;
} route_context_t;
static const rr_audio_route_addon_t *lookup(const rr_audio_route_document_t *doc,
                                             const char *id) {
   for(unsigned i=0;i<doc->addon_count;i++)
      if(!strcmp(doc->addons[i].id,id))return &doc->addons[i];
   return NULL;
}
static bool send_to_node(const char *node,const char *topic,
                         const char *body,void *unused) {
   route_context_t *ctx=unused;
   return rrserver_relay_node_message_ex(node,topic,body,
                                         ctx && ctx->secure);
}
/* Generic typed graph delivery. Only saved MESSAGE sinks and outbound
 * trunks may consume. An inbound network packet may NEVER be relayed into
 * another outbound trunk; mesh routing already handles multi-hop delivery. */
static gboolean receive(const char *target,guint32 pin,guint32 signal,
                        const void *data,gsize length,void *userdata) {
   route_context_t *ctx=userdata;
   /* A fresh Apply immediately revokes deliveries from stale compiled
    * routes, including scripts that reenter the graph mid-dispatch. */
   if(rrserver_audio_routing_generation()!=ctx->generation)return FALSE;
   if(signal!=RR_AG_SIGNAL_MESSAGE || !data || !length ||
      length>RR_AG_MESSAGE_MAX_BYTES || memchr(data,0,length) ||
      !g_utf8_validate(data,length,NULL))return FALSE;
   const rr_audio_route_addon_t *node=lookup(ctx->doc,target);
   if(!node)return FALSE;
   if(ctx->trunk_only) {
      rr_message_trunk_t trunk={0};
      bool output=false;
      if(!rr_audio_route_message_trunk_config(node,&trunk,&output) ||
         (output && !trunk.paired))return FALSE;
   }
   const bool rpc_service=!strcmp(node->plugin_id,RR_AUDIO_ROUTE_RPC_SERVICE_PLUGIN);
   const bool rpc_client=!strcmp(node->plugin_id,RR_AUDIO_ROUTE_RPC_CLIENT_PLUGIN);
   if(rpc_service && pin==RR_MSG_PORT_REQUEST && !ctx->reply_only &&
      cfg_get_bool("mesh.node-messages.enabled",false)) {
      /* This is the existing host registry. Mesh trust is established by
       * the caller's authenticated link, never an origin field in the RPC. */
      if(!ctx->origin || !g_uuid_string_is_valid(ctx->origin))return FALSE;
      rr_rpc_message_t *request=g_new0(rr_rpc_message_t,1);
      if(!request)return FALSE;
      const uint64_t now=(uint64_t)(g_get_real_time()/1000);
      bool ok=rr_rpc_message_decode(data,length,request) && !request->reply &&
         rrserver_rpc_request_admit(ctx->origin,request->correlation,
                                    request->expires_utc_ms,now) &&
         rrserver_rpc_request_mark_secure(ctx->origin,request->correlation,
                                          ctx->secure);
      char reply[RR_RPC_MAX_WIRE+1u]={0};
      if(ok)ok=rrserver_rpc_services_dispatch(ctx->origin,request,now,reply);
      g_free(request);
      if(!ok || !reply[0] ||
         rrserver_audio_routing_generation()!=ctx->generation)return FALSE;
      route_context_t answer={.doc=ctx->doc,.graph=ctx->graph,
         .origin=rrserver_links_node(),.secure=ctx->secure,
         .generation=ctx->generation,
         .reply_only=true,.trunk_only=true,
         .reply_to_peer=ctx->incoming?ctx->origin:NULL};
      if(!answer.origin)answer.origin="";
      gsize delivered=rr_audio_graph_port_emit(
         answer.graph,
         target,RR_MSG_PORT_REPLY,RR_AG_SIGNAL_MESSAGE,
         reply,strlen(reply),receive,&answer);
      if(delivered && answer.accepted)ctx->accepted++;
      return delivered && answer.accepted;
   }
   if(rpc_client && pin==RR_MSG_PORT_REPLY && !ctx->reply_only &&
      cfg_get_bool("mesh.node-messages.enabled",false)) {
      /* Only a response matching a locally tracked request and the signed
       * peer identity may become a script event. */
      if(!ctx->incoming || !ctx->origin)return FALSE;
      rr_rpc_message_t *reply=g_new0(rr_rpc_message_t,1);
      if(!reply)return FALSE;
      const bool decoded=rr_rpc_message_decode(data,length,reply) && reply->reply;
      if(!decoded || !rrserver_rpc_pending_accept_for_client_ex(ctx->origin,target,
            data,length,(uint64_t)(g_get_real_time()/1000),ctx->secure)) {
         g_free(reply);
         return FALSE;
      }
      dict *d=dict_new();
      if(!d) {g_free(reply);return FALSE;}
      char wire_text[RR_RPC_MAX_WIRE+1u];
      memcpy(wire_text,data,length);
      wire_text[length]=0;
      dict_add(d,"source",ctx->origin);
      dict_add(d,"client",target);
      dict_add(d,"correlation",reply->correlation);
      dict_add(d,"status",reply->method);
      dict_add(d,"body",reply->body);
      dict_add(d,"wire",wire_text);
      dict_add(d,"authenticated","true");
      dict_add(d,"secure",ctx->secure?"true":"false");
      g_free(reply);
      event_emit_dict("routing.server.rpc.reply",NULL,d);
      dict_free(d);
      ctx->accepted++;
      return TRUE;
   }
   if(pin!=RR_MSG_PORT_MESSAGE)return FALSE;
   if(rr_audio_route_message_local_pin(node,"MESSAGE IN",false,NULL,NULL)) {
      /* Message bodies delivered to RustyScript must be NUL-free UTF-8. */
      if(memchr(data,0,length) || !g_utf8_validate(data,length,NULL))return FALSE;
      dict *d=dict_new();
      if(!d)return FALSE;
      char body[RR_AG_MESSAGE_MAX_BYTES+1u];
      memcpy(body,data,length);body[length]=0;
      dict_add(d,"source",ctx->origin);
      dict_add(d,"sink",target);
      dict_add(d,"body",body);
      dict_add(d,"authenticated",ctx->incoming?"true":"local");
      dict_add(d,"secure",ctx->secure?"true":"false");
      event_emit_dict("routing.server.message",NULL,d);
      dict_free(d);
      ctx->accepted++;
      return TRUE;
   }
   if(ctx->incoming)return FALSE; /* no inter-node relay loops */
   rr_message_trunk_t binding={0};
   bool output=true;
   if(!rr_audio_route_message_trunk_config(node,&binding,&output) ||
      (output && !binding.paired) ||
      !cfg_get_bool("mesh.message-trunks.enabled",false) ||
      !(rr_audio_route_message_block_ready(ctx->doc,node->id,false) ||
        rr_audio_route_message_rpc_block_ready(ctx->doc,node->id,false)) ||
      (ctx->reply_to_peer &&
       g_ascii_strcasecmp(binding.remote_node,ctx->reply_to_peer)))
      return FALSE;
   rr_message_trunk_set_active(&binding,true);
   /* A secure trunk enforces encryption even if the script omitted the
    * per-message flag. Preserve the caller's context across multiple
    * branches rather than accidentally infecting other outgoing trunks. */
   route_context_t outgoing=*ctx;
   outgoing.secure=ctx->secure || binding.secure;
   bool ok=rr_message_trunk_forward(&binding,target,pin,signal,data,length,
                                    send_to_node,&outgoing);
   if(ok)ctx->accepted++;
   return ok;
}
static bool source_valid(const rr_audio_route_document_t *doc,const char *id) {
   const rr_audio_route_addon_t *a=lookup(doc,id);
   return a && rr_audio_route_message_local_pin(a,"MESSAGE OUT",true,NULL,NULL);
}
bool rrserver_message_routes_emit_ex(const char *id,const char *body,
                                     bool secure) {
   if(!id || !body || !cfg_get_bool("mesh.message-trunks.enabled",false) ||
      strlen(body)>RR_AG_MESSAGE_MAX_BYTES || !*body)return false;
   message_snapshot_t *snapshot=message_snapshot_acquire();
   if(!snapshot)return false;
   route_context_t ctx={.doc=snapshot->doc,.graph=snapshot->graph,
      .origin=rrserver_links_node(),.generation=snapshot->generation,
      .secure=secure};
   if(!ctx.origin)ctx.origin="";
   bool ok=false;
   if(source_valid(snapshot->doc,id)) {
      gsize delivered=rr_audio_graph_port_emit(snapshot->graph,id,
                  RR_MSG_PORT_MESSAGE,RR_AG_SIGNAL_MESSAGE,
                  body,strlen(body),receive,&ctx);
      ok=delivered>0 && ctx.accepted>0;
   }
   message_snapshot_release(snapshot);
   return ok;
}
bool rrserver_message_routes_rpc_request_ex(const char *id,
   const char *method,const char *body,bool secure,char correlation[37]) {
   if(correlation)correlation[0]=0;
   if(!id || !method || !body || !correlation ||
      !cfg_get_bool("mesh.node-messages.enabled",false) ||
      !cfg_get_bool("mesh.message-trunks.enabled",false) ||
      !*method ||
      strlen(method)>=sizeof(((rr_rpc_message_t *)0)->method) ||
      strlen(body)>=sizeof(((rr_rpc_message_t *)0)->body))
      return false;
   message_snapshot_t *snapshot=message_snapshot_acquire();
   if(!snapshot)return false;
   const rr_audio_route_addon_t *client=lookup(snapshot->doc,id);
   /* A per-call true forces encryption; a block marked secure does not
    * permit an accidental plaintext override. */
   if(client && !strcmp(client->plugin_id,RR_AUDIO_ROUTE_RPC_CLIENT_PLUGIN))
      secure=secure || !strcmp(client->state,"secure");
   const rr_audio_route_addon_t *out=NULL;
   unsigned matches=0;
   if(client && rr_audio_route_rpc_pin(client,"REQUEST OUT",true,NULL,NULL))
      for(unsigned i=0;i<snapshot->doc->ic_link_count;i++) {
         const rr_audio_route_ic_link_t *wire=&snapshot->doc->ic_links[i];
         if(strcmp(wire->source,id) ||
            strcmp(wire->source_pin,"REQUEST OUT") ||
            strcmp(wire->target_pin,"MESSAGE IN"))continue;
         const rr_audio_route_addon_t *candidate=lookup(snapshot->doc,wire->target);
         rr_message_trunk_t trunk={0};
         bool output=false;
         if(candidate &&
            rr_audio_route_message_trunk_config(candidate,&trunk,&output) &&
            (!output || trunk.paired) &&
            rr_audio_route_message_rpc_block_ready(snapshot->doc,
               candidate->id,false)) {
            out=candidate;
            matches++;
         }
      }
   rr_message_trunk_t binding={0};
   bool ok=matches==1 && out &&
      rr_audio_route_message_trunk_config(out,&binding,NULL);
   if(ok) {
      secure=secure || binding.secure;
      rr_rpc_message_t *request=g_new0(rr_rpc_message_t,1);
      char *nonce=g_uuid_string_random();
      char wire[RR_RPC_MAX_WIRE+1u]={0};
      const uint64_t now=(uint64_t)(g_get_real_time()/1000);
      const uint64_t expiry=now+30000u;
      ok=request && nonce && g_uuid_string_is_valid(nonce);
      if(ok) {
         g_strlcpy(request->correlation,nonce,sizeof(request->correlation));
         g_strlcpy(request->method,method,sizeof(request->method));
         g_strlcpy(request->body,body,sizeof(request->body));
         request->expires_utc_ms=expiry;
         ok=rr_rpc_message_encode(request,wire) &&
            rrserver_rpc_pending_add_for_client_ex(request->correlation,
               binding.remote_node,id,expiry,secure);
         if(ok) {
            route_context_t ctx={.doc=snapshot->doc,
               .graph=snapshot->graph,
               .origin=rrserver_links_node(),
               .generation=snapshot->generation,
               .reply_only=true,.trunk_only=true,.secure=secure,
               .reply_to_peer=binding.remote_node};
            if(!ctx.origin)ctx.origin="";
            ok=rr_audio_graph_port_emit(snapshot->graph,id,
                 RR_MSG_PORT_REQUEST,RR_AG_SIGNAL_MESSAGE,
                 wire,strlen(wire),receive,&ctx)>0 && ctx.accepted>0;
            if(ok)
               g_strlcpy(correlation,request->correlation,37);
            else {
               /* Enqueue is not delivery. Report a correlated local failure
                * only after removing the pending request so reentrant script
                * handlers may safely submit another operation. */
               rrserver_rpc_pending_mark_send_failed(request->correlation);
               dict *failure=dict_new();
               if(failure) {
                  dict_add(failure,"client",id);
                  dict_add(failure,"peer",binding.remote_node);
                  dict_add(failure,"correlation",request->correlation);
                  dict_add(failure,"reason","send-failed");
                  event_emit_dict("routing.server.rpc.failed",NULL,failure);
                  dict_free(failure);
               }
            }
         }
      }
      g_free(nonce);
      g_free(request);
   }
   message_snapshot_release(snapshot);
   return ok;
}
unsigned rrserver_message_routes_ingest_ex(const char *origin,
                     const char *topic,const char *body,bool secure) {
   if(!origin || !topic || !body ||
      !cfg_get_bool("mesh.message-trunks.enabled",false) ||
      !g_uuid_string_is_valid(origin) ||
      !g_str_has_prefix(topic,"user.trunk.") ||
      strlen(body)>RR_AG_MESSAGE_MAX_BYTES || !*body)
      return 0;
   message_snapshot_t *snapshot=message_snapshot_acquire();
   if(!snapshot)return 0;
   const rr_audio_route_document_t *doc=snapshot->doc;
   route_context_t ctx={.doc=doc,.graph=snapshot->graph,.origin=origin,.incoming=true,
                         .generation=snapshot->generation,.secure=secure};
   for(unsigned i=0;i<doc->addon_count;i++) {
      const rr_audio_route_addon_t *node=&doc->addons[i];
      rr_message_trunk_t binding={0};
      bool output=false;
      if(!rr_audio_route_message_trunk_config(node,&binding,&output) ||
         (!output && !binding.paired) ||
         g_ascii_strcasecmp(binding.remote_node,origin) ||
         (binding.secure && !secure) ||
         !(rr_audio_route_message_block_ready(doc,node->id,true) ||
           rr_audio_route_message_rpc_block_ready(doc,node->id,true)))
         continue;
      rr_message_trunk_set_active(&binding,true); /* local authorization */
      (void)rr_message_trunk_ingest(&binding,origin,topic,body,strlen(body),
                                    snapshot->graph,receive,&ctx);
   }
   const unsigned delivered=ctx.accepted;
   message_snapshot_release(snapshot);
   return delivered;
}
bool rrserver_message_routes_emit(const char *id,const char *body) {
   return rrserver_message_routes_emit_ex(id,body,false);
}
bool rrserver_message_routes_rpc_request(const char *id,
   const char *method,const char *body,char correlation[37]) {
   return rrserver_message_routes_rpc_request_ex(id,method,body,false,correlation);
}
unsigned rrserver_message_routes_ingest(const char *origin,
                                       const char *topic,const char *body) {
   return rrserver_message_routes_ingest_ex(origin,topic,body,false);
}

