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
typedef struct {
   const rr_audio_route_document_t *doc;
   const char *origin;
   unsigned accepted;
   bool incoming;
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
   rr_audio_route_document_t *doc=g_new0(rr_audio_route_document_t,1);
   if(!doc)return false;
   bool ok=rrserver_audio_routing_sink_snapshot(doc) && source_valid(doc,id);
   rr_audio_graph_t *graph=ok?rr_audio_route_document_message_graph(doc):NULL;
   if(!graph) {g_free(doc);return false;}
   route_context_t ctx={.doc=doc,.origin=rrserver_links_node()};
   if(!ctx.origin)ctx.origin="";
   gsize delivered=rr_audio_graph_port_emit(graph,id,RR_MSG_PORT_MESSAGE,
                RR_AG_SIGNAL_MESSAGE,body,strlen(body),receive,&ctx);
   rr_audio_graph_free(graph);g_free(doc);
   return delivered>0 && ctx.accepted>0;
}
unsigned rrserver_message_routes_ingest(const char *origin,
                                       const char *topic,const char *body) {
   if(!origin || !topic || !body ||
      !cfg_get_bool("mesh.message-trunks.enabled",false) ||
      !g_uuid_string_is_valid(origin) ||
      !g_str_has_prefix(topic,"user.trunk.") ||
      strlen(body)>RR_AG_MESSAGE_MAX_BYTES || !*body)
      return 0;
   rr_audio_route_document_t *doc=g_new0(rr_audio_route_document_t,1);
   if(!doc)return 0;
   if(!rrserver_audio_routing_sink_snapshot(doc)) {g_free(doc);return 0;}
   rr_audio_graph_t *graph=rr_audio_route_document_message_graph(doc);
   if(!graph) {g_free(doc);return 0;}
   route_context_t ctx={.doc=doc,.origin=origin,.incoming=true};
   for(unsigned i=0;i<doc->addon_count;i++) {
      const rr_audio_route_addon_t *node=&doc->addons[i];
      rr_message_trunk_t binding={0};
      bool output=false;
      if(!rr_audio_route_message_trunk_config(node,&binding,&output) ||
         (!output && !binding.paired) ||
         !rr_audio_route_message_peer_ready(doc,origin,binding.endpoint,true))
         continue;
      rr_message_trunk_set_active(&binding,true);
      (void)rr_message_trunk_ingest(&binding,origin,topic,body,strlen(body),
                                    graph,receive,&ctx);
   }
   rr_audio_graph_free(graph);g_free(doc);
   return ctx.accepted;
}
