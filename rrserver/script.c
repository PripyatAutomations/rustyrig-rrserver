/* Server-owned RustyScript integration; no client frontend bindings.
 * SPDX-License-Identifier: GPL-2.0-only */
#include <rrscript/host.h>
#include <librustyaxe/core.h>
#include <rrserver/rig.registry.h>
#include <rrserver/relay.h>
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
   if(argc!=3 || rrs_value_type(args[0])!=RRS_STRING ||
      rrs_value_type(args[1])!=RRS_STRING ||
      rrs_value_type(args[2])!=RRS_STRING) {
      rrs_vm_raise(vm,"cluster.node.send(node_uuid, user.topic, body)");
      return NULL;
   }
   return rrs_boolean(rrserver_relay_node_message(
      rrs_value_string(args[0]),rrs_value_string(args[1]),
      rrs_value_string(args[2])));
}
static bool rrserver_script_register_all(rrs_vm_t *vm) {
   return rrserver_script_register_graph(vm) && rrserver_script_register_gpio(vm) &&
          rrs_vm_register_native(vm, "routing.server.tone.detect", rrserver_script_tone_detect, NULL) &&
          rrs_vm_register_native(vm,"cluster.site.info",rrserver_script_site,GINT_TO_POINTER(0)) &&
          rrs_vm_register_native(vm,"cluster.site.rigs",rrserver_script_site,GINT_TO_POINTER(1)) &&
          rrs_vm_register_native(vm,"cluster.node.send",rrserver_script_node_send,NULL);
}

rrscript_host_t *rrserver_script_host;
void rrserver_script_init(void) {
   const char *path = cfg_get("security.scripting.path");
   rrserver_script_host = rrscript_host_open(path && *path ? path : "/etc/rustyrig/scripts", false, rrserver_script_register_all);
}
void rrserver_script_shutdown(void) {
   rrscript_host_close(rrserver_script_host);
   rrserver_script_host = NULL;
}
