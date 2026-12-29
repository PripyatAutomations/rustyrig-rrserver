/* SPDX-License-Identifier: GPL-2.0-only */
#include "rpc.services.h"
#include "audio.routing.h"
#include <librustyrig/message.route.h>
#include <rrserver/globalstate.h>
#include <rrserver/rig.registry.h>
#include <librustyaxe/core.h>
#include <glib.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
extern struct GlobalState rig;
static rr_rpc_service_registry_t *registry;
/* The handshake is a READ-ONLY readiness probe. It NEVER edits another
 * host's graph, confers a lock, or grants a new transport permission. The
 * destination graph must already contain a committed, correctly wired IN
 * block with this authenticated calling node's UUID. */
/* Read-only receiver-side graph readiness. "Wired" is not "live":
 * neither a signed packet nor a saved wire proves the far end is online.
 * No RPC may acquire either editor's lock or mutate either document. */
static bool trunk_pair_probe(const char *origin,const char *method,
   const char *body,char *out,size_t capacity,void *unused) {
   (void)method;(void)unused;
   if(!cfg_get_bool("mesh.node-messages.enabled",false) ||
      !cfg_get_bool("mesh.message-trunks.enabled",false) ||
      !origin || !g_uuid_string_is_valid(origin) ||
      !body || !*body || strlen(body)>64u || !out)
      return false;
   rr_audio_route_document_t *doc=g_new0(rr_audio_route_document_t,1);
   if(!doc)return false;
   bool available=rrserver_audio_routing_sink_snapshot(doc);
   bool rx=false,tx=false;
   if(available) {
      rx=rr_audio_route_trunk_peer_ready(doc,origin,body,true);
      tx=rr_audio_route_trunk_peer_ready(doc,origin,body,false);
   }
   g_free(doc);
   /* A peer not named in either half of the saved graph cannot inspect
    * unrelated site topology. This still only authorizes a READ. */
   if(!available || (!rx && !tx))return false;
   int n=g_snprintf(out,capacity,
      "{\"schema\":1,\"kind\":\"snapshot\",\"observed_utc_ms\":%llu,"
      "\"rx_wired\":%s,\"tx_wired\":%s,\"live\":null}",
      (unsigned long long)(g_get_real_time()/1000),
      rx?"true":"false",tx?"true":"false");
   return n>0 && (size_t)n<capacity;
}
static bool allowed(const char *origin,const char *method,void *unused) {
   (void)unused;
   if(!strcmp(method,"cluster.trunk.pair"))
      return cfg_get_bool("mesh.message-trunks.enabled",false);
   const bool inventory=!strcmp(method,"cluster.site.rigs");
   if(!cfg_get_bool(inventory?"mesh.rpc.inventory.enabled":
                              "mesh.rpc.site-info.enabled",false))return false;
   const char *list=cfg_get(inventory?"mesh.rpc.inventory.allowed-nodes":
                                      "mesh.rpc.site-info.allowed-nodes");
   if(!list || !*list)return false;
   /* '*' is an explicit opt-in for any already authenticated/enrolled
    * rrserver. Default is deny; an empty allowlist never means all. */
   if(!strcmp(list,"*"))return true;
   bool match=false;
   gchar **nodes=g_strsplit(list,",",0);
   if(!nodes)return false;
   for(unsigned i=0;nodes[i];i++) {
      gchar *trim=g_strstrip(nodes[i]);
      if(g_uuid_string_is_valid(trim) && !g_ascii_strcasecmp(trim,origin)) {
         match=true;break;
      }
   }
   g_strfreev(nodes);
   return match;
}
static bool site_info(const char *origin,const char *method,const char *body,
                      char *out,size_t cap,void *unused) {
   (void)origin;(void)method;(void)unused;
   if(!rig.rigs || !out || !cap || !body || *body)return false;
   const char *node=rr_rig_registry_node(rig.rigs);
   if(!node || !g_uuid_string_is_valid(node))return false;
   int n=g_snprintf(out,cap,
      "{\"schema\":1,\"kind\":\"snapshot\",\"observed_utc_ms\":%llu,"
      "\"node_uuid\":\"%s\",\"rig_count\":%zu}",
      (unsigned long long)(g_get_real_time()/1000),
      node,rr_rig_registry_count(rig.rigs));
   return n>0 && (size_t)n<cap;
}
/* Bounded page of authoritative local resource DESCRIPTORS only.
 * No VFO/PTT state, sample streams, timestamps or implicit subscriptions.
 * A caller provides optional ASCII decimal offset (0..128). */
typedef struct {
   GString *json;
   size_t visited,offset,count;
   bool failed;
} inventory_ctx_t;
static bool json_string(GString *out,const char *value) {
   if(!value || !g_utf8_validate(value,-1,NULL))return false;
   g_string_append_c(out,'"');
   for(const unsigned char *p=(const unsigned char *)value;*p;p++) {
      if(*p=='"' || *p=='\\') {
         g_string_append_c(out,'\\');g_string_append_c(out,*p);
      } else if(*p<32u) {
         g_string_append_printf(out,"\\u%04x",(unsigned)*p);
      } else g_string_append_c(out,*p);
   }
   g_string_append_c(out,'"');
   return true;
}
static bool inventory_one(rr_server_rig_t *radio,void *userdata) {
   inventory_ctx_t *ctx=userdata;
   if(ctx->visited++<ctx->offset)return false;
   if(ctx->count>=8u)return true;
   const char *uuid=rr_server_rig_id(radio);
   const char *alias=rr_rig_registry_alias(rig.rigs,radio);
   const char *room=rr_rig_registry_room(rig.rigs,radio);
   if(!uuid || !g_uuid_string_is_valid(uuid)) {
      ctx->failed=true;return true;
   }
   if(ctx->count)g_string_append_c(ctx->json,',');
   g_string_append(ctx->json,"{\"uuid\":");
   if(!json_string(ctx->json,uuid))ctx->failed=true;
   g_string_append(ctx->json,",\"alias\":");
   if(!json_string(ctx->json,alias?alias:""))ctx->failed=true;
   g_string_append(ctx->json,",\"room\":");
   if(!json_string(ctx->json,room?room:""))ctx->failed=true;
   g_string_append_c(ctx->json,'}');
   ctx->count++;
   if(ctx->json->len>3500u)ctx->failed=true;
   return ctx->failed || ctx->count>=8u;
}
static bool inventory(const char *origin,const char *method,
                      const char *body,char *out,size_t cap,void *unused) {
   (void)origin;(void)method;(void)unused;
   if(!rig.rigs || !out || cap<128u || !body)return false;
   size_t offset=0;
   if(*body) {
      if(strlen(body)>3u)return false;
      for(const char *p=body;*p;p++)
         if(!g_ascii_isdigit(*p))return false;
      offset=(size_t)g_ascii_strtoull(body,NULL,10);
      if(offset>128u)return false;
   }
   size_t total=rr_rig_registry_count(rig.rigs);
   GString *json=g_string_sized_new(1024);
   if(!json)return false;
   const char *node=rr_rig_registry_node(rig.rigs);
   bool ok=node && g_uuid_string_is_valid(node);
   if(ok) {
      g_string_append_printf(json,
         "{\"schema\":1,\"kind\":\"snapshot\",\"observed_utc_ms\":%llu,"
         "\"node_uuid\":",
         (unsigned long long)(g_get_real_time()/1000));
      ok=json_string(json,node);
      g_string_append_printf(json,",\"total\":%zu,\"offset\":%zu,\"rigs\":[",
                             total,offset);
   }
   inventory_ctx_t ctx={.json=json,.offset=offset};
   if(ok)(void)rr_rig_registry_foreach(rig.rigs,inventory_one,&ctx);
   g_string_append_printf(json,"],\"next\":%zu}",
                          offset+ctx.count<total?offset+ctx.count:total);
   ok=ok && !ctx.failed && json->len<cap &&
      json->len<=RR_RPC_MAX_WIRE &&
      g_utf8_validate(json->str,json->len,NULL);
   if(ok)memcpy(out,json->str,json->len+1u);
   g_string_free(json,TRUE);
   return ok;
}
void rrserver_rpc_services_init(void) {
   if(registry)return;
   registry=rr_rpc_service_registry_new();
   if(!registry)return;
   /* The built-in services are read-only and explicitly registered.
    * It is read-only, disabled by default, and caller-allowlisted. */
   (void)rr_rpc_service_register(registry,"cluster.site.info",
         allowed,site_info,NULL);
   (void)rr_rpc_service_register(registry,"cluster.site.rigs",
         allowed,inventory,NULL);
   (void)rr_rpc_service_register(registry,"cluster.trunk.pair",
         allowed,trunk_pair_probe,NULL);
}
void rrserver_rpc_services_fini(void) {
   rr_rpc_service_registry_free(registry);registry=NULL;
}
rr_rpc_service_registry_t *rrserver_rpc_services_registry(void) {
   return registry;
}
bool rrserver_rpc_services_has_method(const char *method) {
   return rr_rpc_service_has_method(registry,method);
}
bool rrserver_rpc_services_dispatch(const char *origin,
     const rr_rpc_message_t *request,uint64_t now,
     char wire[RR_RPC_MAX_WIRE+1u]) {
   return rr_rpc_service_dispatch(registry,origin,request,now,wire);
}
