/* SPDX-License-Identifier: GPL-2.0-only */
#include "rpc.services.h"
#include <rrserver/globalstate.h>
#include <rrserver/rig.registry.h>
#include <librustyaxe/core.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>
extern struct GlobalState rig;
static rr_rpc_service_registry_t *registry;
static bool allowed(const char *origin,const char *method,void *unused) {
   (void)method;(void)unused;
   if(!cfg_get_bool("mesh.rpc.site-info.enabled",false))return false;
   const char *list=cfg_get("mesh.rpc.site-info.allowed-nodes");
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
   int n=g_snprintf(out,cap,"{\"node_uuid\":\"%s\",\"rig_count\":%zu}",
      node,rr_rig_registry_count(rig.rigs));
   return n>0 && (size_t)n<cap;
}
void rrserver_rpc_services_init(void) {
   if(registry)return;
   registry=rr_rpc_service_registry_new();
   if(!registry)return;
   /* This is the ONLY built-in service in the first implementation.
    * It is read-only, disabled by default, and caller-allowlisted. */
   (void)rr_rpc_service_register(registry,"cluster.site.info",
         allowed,site_info,NULL);
}
void rrserver_rpc_services_fini(void) {
   rr_rpc_service_registry_free(registry);registry=NULL;
}
rr_rpc_service_registry_t *rrserver_rpc_services_registry(void) {
   return registry;
}
bool rrserver_rpc_services_dispatch(const char *origin,
     const rr_rpc_message_t *request,uint64_t now,
     char wire[RR_RPC_MAX_WIRE+1u]) {
   return rr_rpc_service_dispatch(registry,origin,request,now,wire);
}
