/* SPDX-License-Identifier: GPL-2.0-only */
#include "message.routes.h"
#include "audio.routing.h"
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
void rrserver_message_routes_reset(void) {
   g_mutex_lock(&message_cache_lock);
   message_snapshot_t *old=message_cache;
   message_cache=NULL;
   g_mutex_unlock(&message_cache_lock);
   message_snapshot_release(old);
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
typedef struct {
   const rr_audio_route_document_t *doc;
   const char *origin;
   unsigned accepted;
   bool incoming;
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
   (void)unused;
   return rrserver_relay_node_message(node,topic,body);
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
   if(pin!=RR_MSG_PORT_MESSAGE || signal!=RR_AG_SIGNAL_MESSAGE ||
      !data || !length || length>RR_AG_MESSAGE_MAX_BYTES)return FALSE;
   const rr_audio_route_addon_t *node=lookup(ctx->doc,target);
   if(!node)return FALSE;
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
      !rr_audio_route_message_peer_ready(ctx->doc,binding.remote_node,
                                          binding.endpoint,false))
      return FALSE;
   rr_message_trunk_set_active(&binding,true);
   bool ok=rr_message_trunk_forward(&binding,target,pin,signal,data,length,
                                    send_to_node,NULL);
   if(ok)ctx->accepted++;
   return ok;
}
static bool source_valid(const rr_audio_route_document_t *doc,const char *id) {
   const rr_audio_route_addon_t *a=lookup(doc,id);
   return a && rr_audio_route_message_local_pin(a,"MESSAGE OUT",true,NULL,NULL);
}
bool rrserver_message_routes_emit(const char *id,const char *body) {
   if(!id || !body || !cfg_get_bool("mesh.message-trunks.enabled",false) ||
      strlen(body)>RR_AG_MESSAGE_MAX_BYTES || !*body)return false;
   message_snapshot_t *snapshot=message_snapshot_acquire();
   if(!snapshot)return false;
   route_context_t ctx={.doc=snapshot->doc,
      .origin=rrserver_links_node(),.generation=snapshot->generation};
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
unsigned rrserver_message_routes_ingest(const char *origin,
                                       const char *topic,const char *body) {
   if(!origin || !topic || !body ||
      !cfg_get_bool("mesh.message-trunks.enabled",false) ||
      !g_uuid_string_is_valid(origin) ||
      !g_str_has_prefix(topic,"user.trunk.") ||
      strlen(body)>RR_AG_MESSAGE_MAX_BYTES || !*body)
      return 0;
   message_snapshot_t *snapshot=message_snapshot_acquire();
   if(!snapshot)return 0;
   const rr_audio_route_document_t *doc=snapshot->doc;
   route_context_t ctx={.doc=doc,.origin=origin,.incoming=true,
                         .generation=snapshot->generation};
   for(unsigned i=0;i<doc->addon_count;i++) {
      const rr_audio_route_addon_t *node=&doc->addons[i];
      rr_message_trunk_t binding={0};
      bool output=false;
      if(!rr_audio_route_message_trunk_config(node,&binding,&output) ||
         (!output && !binding.paired) ||
         !rr_audio_route_message_peer_ready(doc,origin,binding.endpoint,true))
         continue;
      rr_message_trunk_set_active(&binding,true); /* local authorization */
      (void)rr_message_trunk_ingest(&binding,origin,topic,body,strlen(body),
                                    snapshot->graph,receive,&ctx);
   }
   const unsigned delivered=ctx.accepted;
   message_snapshot_release(snapshot);
   return delivered;
}
