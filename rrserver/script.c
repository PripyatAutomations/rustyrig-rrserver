/* Server-owned RustyScript integration; no client frontend bindings.
 * SPDX-License-Identifier: GPL-2.0-only */
#include <rrscript/host.h>
#include <librustyaxe/core.h>
#include <rrserver/rig.registry.h>
#include <rrserver/relay.h>
#include <librustyrig/rpc.message.h>
#include <librrprotocol/server.events.h>
#include "rpc.pending.h"
#include "message.routes.h"
#include <limits.h>
#include <rrserver/globalstate.h>
#include <rrserver/gpio.blocks.h>
#include <errno.h>
#include <glib.h>
#include <string.h>
#include "audio.routing.h"

#include "script.bindings.h"
extern struct GlobalState rig;
/* Scalar observation only: no implicit PTT or GPIO write. Stale or
 * disconnected signals are null rather than a retained HIGH. */
static rrs_value_t *rrserver_script_tone_detect(rrs_vm_t *vm, int argc,
   const rrs_value_t *const args[], void *unused) {
   (void)unused;
   if (argc != 1 || rrs_value_type(args[0]) != RRS_STRING) {
      rrs_vm_raise(vm, "routing.server.tone.detect(id)");
      return NULL;
   }
   bool valid, high;
   if (!rrserver_audio_routing_tone_status(rrs_value_string(args[0]), g_get_monotonic_time(), &valid, &high) || !valid) {
      return rrs_null();
   }
   return rrs_boolean(high);
}
/* Site-local automation inventory. There is exactly one hardware
 * authority for each rig; cached mesh catalogs must never be represented
 * as devices owned by this process. These natives are read-only and can
 * run with every remote client and mesh link disconnected. */
static bool site_put(rrs_value_t *dict,const char *key,rrs_value_t *value) {
   if(!value)return false;
   const bool ok=rrs_dict_put(dict,key,value);
   rrs_value_free(value);
   return ok;
}
typedef struct {
   rrs_value_t *items;
   bool failed;
   unsigned count;
} site_inventory_t;
static bool site_inventory_one(rr_server_rig_t *radio,void *opaque) {
   site_inventory_t *ctx=opaque;
   if(ctx->count>=256u) {
      ctx->failed=true;
      return true;
   }
   const char *uuid=rr_server_rig_id(radio);
   const char *alias=rr_rig_registry_alias(rig.rigs,radio);
   const char *room=rr_rig_registry_room(rig.rigs,radio);
   if(!uuid || !*uuid || !alias || !*alias) {
      ctx->failed=true;
      return true;
   }
   rrs_value_t *item=rrs_dictionary();
   if(!item) {
      ctx->failed=true;
      return true;
   }
   bool ok=site_put(item,"uuid",rrs_string(uuid)) &&
           site_put(item,"alias",rrs_string(alias)) &&
           site_put(item,"room",rrs_string(room?room:"")) &&
           site_put(item,"authority",rrs_string("local")) &&
           site_put(item,"control_scope",rrs_string("owner-only"));
   if(ok)ok=rrs_array_append(ctx->items,item);
   rrs_value_free(item);
   if(!ok)ctx->failed=true;
   else ctx->count++;
   return !ok;
}
static rrs_value_t *rrserver_script_site(rrs_vm_t *vm,int argc,
   const rrs_value_t *const argv[],void *user) {
   (void)argv;
   if(argc!=0) {
      rrs_vm_raise(vm,"cluster.site.info() or cluster.site.rigs(): no arguments");
      return NULL;
   }
   if(!rig.rigs)return rrs_null();
   if(GPOINTER_TO_INT(user)==0) {
      rrs_value_t *out=rrs_dictionary();
      if(!out)return NULL;
      const char *node=rr_rig_registry_node(rig.rigs);
      bool ok=site_put(out,"node_uuid",rrs_string(node?node:"")) &&
              site_put(out,"rig_count",
                 rrs_integer((int64_t)rr_rig_registry_count(rig.rigs))) &&
              site_put(out,"authority",rrs_string("site-local")) &&
              site_put(out,"mesh_required",rrs_boolean(false)) &&
              site_put(out,"catalog_scope",rrs_string("local-only"));
      if(!ok) {rrs_value_free(out);return NULL;}
      return out;
   }
   rrs_value_t *out=rrs_array();
   if(!out)return NULL;
   site_inventory_t inventory={.items=out};
   (void)rr_rig_registry_foreach(rig.rigs,site_inventory_one,&inventory);
   if(inventory.failed) {
      rrs_value_free(out);
      rrs_vm_raise(vm,"Unable to enumerate local site rigs");
      return NULL;
   }
   return out;
}
/* Delivers a data-only event to an explicitly opted-in destination.
 * No automatic remote script execution, method dispatch or PTT authority. */
static rrs_value_t *rrserver_script_node_send(rrs_vm_t *vm,int argc,
       const rrs_value_t *const args[],void *unused) {
   (void)unused;
   if((argc!=3 && argc!=4) || rrs_value_type(args[0])!=RRS_STRING ||
      rrs_value_type(args[1])!=RRS_STRING ||
      rrs_value_type(args[2])!=RRS_STRING ||
      (argc==4 && rrs_value_type(args[3])!=RRS_BOOL)) {
      rrs_vm_raise(vm,"cluster.node.send(node_uuid, user.topic, body, secure=false)");
      return NULL;
   }
   return rrs_boolean(rrserver_relay_node_message_ex(
      rrs_value_string(args[0]),rrs_value_string(args[1]),
      rrs_value_string(args[2]),
      argc==4 && rrs_value_bool(args[3])));
}
/* RPC wire transport only. The receiving site's script/event handler must
 * explicitly register/authorize each method; this API never invokes it.
 * A successful send means queued to the mesh, NOT remote execution/ACK. */
static rrs_value_t *rrserver_script_rpc_request(rrs_vm_t *vm,int argc,
       const rrs_value_t *const args[],void *unused) {
   (void)unused;
   if((argc!=4 && argc!=5) || rrs_value_type(args[0])!=RRS_STRING ||
      rrs_value_type(args[1])!=RRS_STRING ||
      rrs_value_type(args[2])!=RRS_STRING ||
      rrs_value_type(args[3])!=RRS_INT ||
      (argc==5 && rrs_value_type(args[4])!=RRS_BOOL) ||
      rrs_value_int(args[3])<100 ||
      rrs_value_int(args[3])>60000) {
      rrs_vm_raise(vm,
         "cluster.rpc.request(node_uuid, method, body, timeout_ms_100_to_60000, secure=false)");
      return NULL;
   }
   gchar *id=g_uuid_string_random();
   if(!id)return NULL;
   rr_rpc_message_t *msg=g_new0(rr_rpc_message_t,1);
   char wire[RR_RPC_MAX_WIRE+1u];
   if(!msg) {g_free(id);return NULL;}
   g_strlcpy(msg->correlation,id,sizeof(msg->correlation));
   g_strlcpy(msg->method,rrs_value_string(args[1]),sizeof(msg->method));
   g_strlcpy(msg->body,rrs_value_string(args[2]),sizeof(msg->body));
   msg->expires_utc_ms=(uint64_t)(g_get_real_time()/1000)+
                        (uint64_t)rrs_value_int(args[3]);
   bool valid=strlen(rrs_value_string(args[1]))<sizeof(msg->method) &&
              strlen(rrs_value_string(args[2]))<sizeof(msg->body) &&
              rr_rpc_message_encode(msg,wire);
   const bool secure=argc==5 && rrs_value_bool(args[4]);
   if(valid)valid=rrserver_rpc_pending_add_for_client_ex(
      id,rrs_value_string(args[0]),NULL,msg->expires_utc_ms,secure);
   if(valid && !rrserver_relay_node_message_ex(rrs_value_string(args[0]),
                                             "user.rpc.request",wire,secure)) {
      rrserver_rpc_pending_remove(id);
      valid=false;
   }
   rrs_value_t *ret=valid?rrs_string(id):rrs_null();
   g_free(msg);
   g_free(id);
   return ret;
}
/* Requires the original, authenticated request body and origin from the
 * cluster.node.message event. A script cannot reply to expired requests. */
static rrs_value_t *rrserver_script_rpc_reply(rrs_vm_t *vm,int argc,
       const rrs_value_t *const args[],void *unused) {
   (void)unused;
   if(argc!=4 || rrs_value_type(args[0])!=RRS_STRING ||
      rrs_value_type(args[1])!=RRS_STRING ||
      rrs_value_type(args[2])!=RRS_STRING ||
      rrs_value_type(args[3])!=RRS_STRING) {
      rrs_vm_raise(vm,
         "cluster.rpc.reply(origin_node_uuid, request_wire, ok_or_error, body)");
      return NULL;
   }
   rr_rpc_message_t *msg=g_new0(rr_rpc_message_t,1);
   if(!msg)return NULL;
   const char *request=rrs_value_string(args[1]);
   bool valid=rr_rpc_message_decode(request,strlen(request),msg) &&
              !msg->reply &&
              !rr_rpc_message_expired(msg,(uint64_t)(g_get_real_time()/1000));
   if(valid) {
      const char *status=rrs_value_string(args[2]);
      valid=(!strcmp(status,"ok") || !strcmp(status,"error")) &&
         strlen(rrs_value_string(args[3]))<sizeof(msg->body);
      if(valid) {
         msg->reply=true;
         g_strlcpy(msg->method,status,sizeof(msg->method));
         g_strlcpy(msg->body,rrs_value_string(args[3]),sizeof(msg->body));
         char wire[RR_RPC_MAX_WIRE+1u];
         bool secure=false;
         /* A caller-provided RPC wire is never proof of an admitted
          * request. Unknown/expired correlations must not turn a private
          * reply into a plaintext message (or authorize a forged reply). */
         valid=rrserver_rpc_request_security(
                  rrs_value_string(args[0]),msg->correlation,
                  (uint64_t)(g_get_real_time()/1000),&secure) &&
               rr_rpc_message_encode(msg,wire) &&
               rrserver_relay_node_message_ex(rrs_value_string(args[0]),
                  "user.rpc.reply",wire,secure);
      }
   }
   g_free(msg);
   return rrs_boolean(valid);
}
/* Pure decoder for an authenticated node-message body's RPC envelope.
 * A parsed envelope is NOT proof of sender identity: event.origin,
 * event.authenticated and method-specific authorization remain mandatory. */
static rrs_value_t *rrserver_script_rpc_parse(rrs_vm_t *vm,int argc,
       const rrs_value_t *const args[],void *unused) {
   (void)unused;
   if(argc!=1 || rrs_value_type(args[0])!=RRS_STRING) {
      rrs_vm_raise(vm,"cluster.rpc.parse(wire_body)");
      return NULL;
   }
   const char *wire=rrs_value_string(args[0]);
   rr_rpc_message_t *msg=g_new0(rr_rpc_message_t,1);
   if(!msg)return NULL;
   bool ok=rr_rpc_message_decode(wire,strlen(wire),msg);
   if(!ok) {g_free(msg);return rrs_null();}
   rrs_value_t *v=rrs_dictionary();
   if(!v) {g_free(msg);return NULL;}
   ok=site_put(v,"reply",rrs_boolean(msg->reply)) &&
      site_put(v,"correlation",rrs_string(msg->correlation)) &&
      site_put(v,"method",rrs_string(msg->method)) &&
      site_put(v,"body",rrs_string(msg->body)) &&
      site_put(v,"expires_utc_ms",rrs_integer(
           msg->expires_utc_ms>INT64_MAX?INT64_MAX:(int64_t)msg->expires_utc_ms)) &&
      site_put(v,"expired",rrs_boolean(
           rr_rpc_message_expired(msg,(uint64_t)(g_get_real_time()/1000))));
   g_free(msg);
   if(!ok) {rrs_value_free(v);return NULL;}
   return v;
}
/* On-demand observation only. Never stream RPC health to every mesh
 * peer; consumers subscribe to higher-level metrics explicitly. */
static rrs_value_t *rrserver_script_rpc_stats(rrs_vm_t *vm,int argc,
       const rrs_value_t *const args[],void *unused) {
   (void)args;(void)unused;
   if(argc!=0) {
      rrs_vm_raise(vm,"cluster.rpc.stats()");
      return NULL;
   }
   rrserver_rpc_stats_t stats={0};
   rrserver_rpc_stats_snapshot(&stats);
   rrs_value_t *v=rrs_dictionary();
   if(!v)return NULL;
   bool ok=site_put(v,"pending",rrs_integer((int64_t)stats.pending)) &&
      site_put(v,"outbound_registered",rrs_integer((int64_t)stats.outbound_registered)) &&
      site_put(v,"outbound_completed",rrs_integer((int64_t)stats.outbound_completed)) &&
      site_put(v,"outbound_rejected",rrs_integer((int64_t)stats.outbound_rejected)) &&
      site_put(v,"outbound_expired",rrs_integer((int64_t)stats.outbound_expired)) &&
      site_put(v,"inbound_accepted",rrs_integer((int64_t)stats.inbound_accepted)) &&
      site_put(v,"inbound_rejected",rrs_integer((int64_t)stats.inbound_rejected));
   if(!ok) {rrs_value_free(v);return NULL;}
   return v;
}
/* Local-only lifecycle operations: cancel removes the pending reply
 * expectation; it does not send a remote cancellation request. */
static rrs_value_t *rrserver_script_rpc_pending(rrs_vm_t *vm,int argc,
       const rrs_value_t *const args[],void *user) {
   bool cancel=GPOINTER_TO_INT(user)!=0;
   if(argc!=(cancel?1:0) ||
      (cancel && rrs_value_type(args[0])!=RRS_STRING)) {
      rrs_vm_raise(vm,cancel?
         "cluster.rpc.cancel(correlation_uuid)":"cluster.rpc.pending()");
      return NULL;
   }
   if(cancel)return rrs_boolean(rrserver_rpc_pending_remove(
                                    rrs_value_string(args[0])));
   return rrs_integer((int64_t)rrserver_rpc_pending_count());
}
/* Inject only through an explicitly saved local MESSAGE Source pin.
 * No destination string, network route, or hardware action can bypass the
 * authoritative graph. Returns false when no downstream sink accepted. */
static rrs_value_t *rrserver_script_message_emit(rrs_vm_t *vm,int argc,
      const rrs_value_t *const args[],void *unused) {
   (void)unused;
   if((argc!=2 && argc!=3) || rrs_value_type(args[0])!=RRS_STRING ||
      rrs_value_type(args[1])!=RRS_STRING ||
      (argc==3 && rrs_value_type(args[2])!=RRS_BOOL)) {
      rrs_vm_raise(vm,"routing.server.message.emit(source_id, body, secure=false)");
      return NULL;
   }
   return rrs_boolean(rrserver_message_routes_emit_ex(
      rrs_value_string(args[0]),rrs_value_string(args[1]),
      argc==3 && rrs_value_bool(args[2])));
}
/* Graph-bound RPC: caller selects its existing RPC Client block, never a
 * freely supplied network peer. A unique wired Remote Trunk controls the
 * destination, and only the server's registered/allowlisted services run.
 * A returned correlation means queued, not acknowledged or executed. */
static rrs_value_t *rrserver_script_graph_rpc_request(rrs_vm_t *vm,int argc,
       const rrs_value_t *const args[],void *unused) {
   (void)unused;
   if((argc!=3 && argc!=4) || rrs_value_type(args[0])!=RRS_STRING ||
      rrs_value_type(args[1])!=RRS_STRING ||
      rrs_value_type(args[2])!=RRS_STRING ||
      (argc==4 && rrs_value_type(args[3])!=RRS_BOOL)) {
      rrs_vm_raise(vm,
         "routing.server.rpc.request(client_id, method, body, secure=false)");
      return NULL;
   }
   char correlation[37]={0};
   if(!rrserver_message_routes_rpc_request_ex(
         rrs_value_string(args[0]),rrs_value_string(args[1]),
         rrs_value_string(args[2]),
         argc==4 && rrs_value_bool(args[3]),correlation))
      return rrs_null();
   return rrs_string(correlation);
}
static bool rrserver_script_register_all(rrs_vm_t *vm) {
   return rrserver_script_register_graph(vm) && rrserver_script_register_gpio(vm) &&
          rrs_vm_register_native(vm, "routing.server.tone.detect", rrserver_script_tone_detect, NULL) &&
          rrs_vm_register_native(vm,"cluster.site.info",rrserver_script_site,GINT_TO_POINTER(0)) &&
          rrs_vm_register_native(vm,"cluster.site.rigs",rrserver_script_site,GINT_TO_POINTER(1)) &&
          rrs_vm_register_native(vm,"cluster.node.send",rrserver_script_node_send,NULL) &&
          rrs_vm_register_native(vm,"cluster.rpc.request",rrserver_script_rpc_request,NULL) &&
          rrs_vm_register_native(vm,"cluster.rpc.reply",rrserver_script_rpc_reply,NULL) &&
          rrs_vm_register_native(vm,"cluster.rpc.parse",rrserver_script_rpc_parse,NULL) &&
          rrs_vm_register_native(vm,"cluster.rpc.pending",rrserver_script_rpc_pending,GINT_TO_POINTER(0)) &&
          rrs_vm_register_native(vm,"cluster.rpc.cancel",rrserver_script_rpc_pending,GINT_TO_POINTER(1)) &&
          rrs_vm_register_native(vm,"cluster.rpc.stats",rrserver_script_rpc_stats,NULL) &&
          rrs_vm_register_native(vm,"routing.server.message.emit",rrserver_script_message_emit,NULL) &&
          rrs_vm_register_native(vm,"routing.server.rpc.request",rrserver_script_graph_rpc_request,NULL);
}

/* Timeout is a terminal outcome. Expired calls are removed even if
 * the node is unreachable; a reconnect must never resurrect them. */
static guint rpc_timeout_source;
static void rpc_timeout_notify(const char *correlation,const char *peer,
                               void *unused) {
   (void)unused;
   dict *notice=dict_new();
   if(!notice)return;
   dict_add(notice,"correlation",correlation);
   dict_add(notice,"destination",peer);
   dict_add(notice,"status","timeout");
   event_emit_dict("cluster.rpc.timeout",NULL,notice);
   dict_free(notice);
}
static gboolean rpc_timeout_tick(gpointer unused) {
   (void)unused;
   (void)rrserver_rpc_pending_expire(
      (uint64_t)(g_get_real_time()/1000),rpc_timeout_notify,NULL);
   return G_SOURCE_CONTINUE;
}
rrscript_host_t *rrserver_script_host;
void rrserver_script_init(void) {
   const char *path = cfg_get("security.scripting.path");
   rrserver_script_host = rrscript_host_open(path && *path ? path : "/etc/rustyrig/scripts", false, rrserver_script_register_all);
   if(rrserver_script_host && !rpc_timeout_source)
      rpc_timeout_source=g_timeout_add_seconds(1,rpc_timeout_tick,NULL);
}
void rrserver_script_shutdown(void) {
   if(rpc_timeout_source) {
      g_source_remove(rpc_timeout_source);
      rpc_timeout_source=0;
   }
   rrserver_rpc_pending_clear();
   rrscript_host_close(rrserver_script_host);
   rrserver_script_host = NULL;
}
