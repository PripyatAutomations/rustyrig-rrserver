// SPDX-License-Identifier: GPL-2.0-only
/* Shared external-resource registry. The control thread owns all entries.
 * External fetch workers MUST publish only from their completion handlers.
 * Mesh advertising is metadata-only and follows existing signed catalogs. */
#include <rrserver/resource.catalog.h>
#include <rrserver/relay.internal.h>
#include <rrserver/srv.send.h>
#include <librrprotocol/rrprotocol.h>
#include <librrprotocol/server.events.h>
#include <librustyaxe/core.h>
#include <glib.h>
#include <string.h>
#include <time.h>

#define MAX_RESOURCES 32u
#define MAX_RESOURCE_SIZE (8u*1024u*1024u)
#define CHUNK 12000u
typedef struct {
   char id[64],origin[37],sha256[65];
   GBytes *bytes;
   gint64 fetched,expires;
} Entry;
static GHashTable *entries;
static GHashTable *subscribers; /* authenticated rrconn_t* -> id set */
static bool supported_id(const char *id) {
   /* Only known, non-secret external data families are publishable.
    * Do not treat remote strings as filesystem paths or URLs. */
   static const char *const types[]={
     "ionosphere.kc2g.stations","sdr.kiwi.directory",
     "sdr.openwebrx.directory","sdr.spyserver.directory",
     "sdr.fmdx.directory","sdr.ubersdr.directory",
     "sdr.sdrlist.directory","sdr.receiverbook.directory",
     "sdr.sdrx.directory","sdr.cqdx.directory","sdr.rbkiwi.directory",
     "map.kc2g.mufd","map.kc2g.fof2",
     "hf.noaa.drap","hf.noaa.glotec","hf.noaa.solar",
     "hf.noaa.kp","hf.noaa.xray","hf.noaa.sfi",
     "map.noaa.aurora"
   };
   if(!id || !*id || strlen(id)>63u)return false;
   for(unsigned i=0;i<G_N_ELEMENTS(types);i++)
      if(!strcmp(id,types[i]))return true;
   /* Operator-configured API-key providers are eligible to share their
    * RESULTS within a personal, authenticated cluster. Never publish API
    * keys, authenticated fetch URLs or request headers as payload metadata.
    * Accept only canonical, bounded provider namespaces: no arbitrary
    * endpoint name, path traversal or user-controlled URL injection. */
   static const char *const credentialed[]={
      "map.wunderground.","map.weatherwise.",
      "map.weatherapi.","hf.premium."
   };
   for(unsigned i=0;i<G_N_ELEMENTS(credentialed);i++) {
      const char *prefix=credentialed[i];
      if(!g_str_has_prefix(id,prefix) || !id[strlen(prefix)])continue;
      gboolean safe=TRUE;
      for(const char *p=id+strlen(prefix);*p;p++) {
         if(!(g_ascii_islower(*p) || g_ascii_isdigit(*p) ||
              *p=='-' || *p=='.')){safe=FALSE;break;}
      }
      if(safe)return true;
   }
   return false;
}
static void free_entry(gpointer item) {
   Entry *e=item;
   if(!e)return;
   if(e->bytes)g_bytes_unref(e->bytes);
   g_free(e);
}
static void send_status(rrconn_t *client,const Entry *e,const char *cmd) {
   if(!client || !client->authenticated || !e)return;
   dict *d=dict_new();
   if(!d)return;
   dict_add(d,"msg.type","resource-snapshot");
   dict_add(d,"resource.cmd",cmd);
   dict_add(d,"resource.id",e->id);
   dict_add(d,"resource.origin",e->origin);
   dict_add(d,"resource.digest",e->sha256);
   dict_add_llong(d,"resource.fetched",e->fetched);
   dict_add_llong(d,"resource.expires",e->expires);
   dict_add_uint(d,"resource.bytes",(unsigned)g_bytes_get_size(e->bytes));
   dict_add(d,"resource.codec","none");
   (void)ws_send_dict(NULL,client,d,WEBSOCKET_OP_TEXT);
   dict_free(d);
}
static void send_page(rrconn_t *client,const Entry *e,unsigned page) {
   if(!client || !client->authenticated || !e ||
      e->expires<=time(NULL))return;
   gsize len=0;
   const guchar *data=g_bytes_get_data(e->bytes,&len);
   size_t count=(len+CHUNK-1)/CHUNK;
   if(!count || count>MAX_RESOURCE_SIZE/CHUNK+1 ||
      page>127 || page*8u>=count)return;
   for(size_t i=page*8u;i<MIN(page*8u+8u,count);i++) {
      char *encoded=g_base64_encode(data+i*CHUNK,MIN(CHUNK,len-i*CHUNK));
      dict *d=dict_new();
      if(!d){g_free(encoded);break;}
      dict_add(d,"msg.type","resource-snapshot");
      dict_add(d,"resource.cmd","chunk");
      dict_add(d,"resource.id",e->id);
      dict_add(d,"resource.origin",e->origin);
      dict_add(d,"resource.digest",e->sha256);
      dict_add_llong(d,"resource.expires",e->expires);
      dict_add_uint(d,"resource.sequence",(unsigned)i);
      dict_add_uint(d,"resource.total",(unsigned)count);
      dict_add(d,"resource.encoding","base64");
      dict_add(d,"resource.codec","none");
      dict_add(d,"resource.data",encoded);
      gboolean ok=ws_send_dict(NULL,client,d,WEBSOCKET_OP_TEXT);
      dict_free(d);g_free(encoded);
      if(!ok)break;
   }
}
static void push_update(const Entry *e) {
   if(!subscribers || !e || e->expires<=time(NULL))return;
   GHashTableIter it;gpointer client,set;
   g_hash_table_iter_init(&it,subscribers);
   while(g_hash_table_iter_next(&it,&client,&set)) {
      if(!g_hash_table_contains((GHashTable *)set,e->id))continue;
      rrconn_t *c=client;
      if(!c->authenticated)continue;
      send_status(c,e,"updated");
      /* Push the first 96KiB immediately. Consumers page the rest by GET,
       * preventing one slow client from flooding the control queue. */
      send_page(c,e,0);
   }
}
bool rr_resource_catalog_offer(const char *id,const char *origin,
 const void *payload,size_t length,int64_t fetched,int64_t expires) {
   if(!entries || !cfg_get_bool("resources.publish",true) ||
      !supported_id(id) || !origin || !g_uuid_string_is_valid(origin) ||
      !payload || !length || length>MAX_RESOURCE_SIZE ||
      fetched<=0 || fetched>time(NULL)+300 ||
      expires<=time(NULL) || expires<=fetched ||
      expires>fetched+7*24*3600)return false;
   Entry *old=g_hash_table_lookup(entries,id);
   /* Retain the publisher's original expiry when a replica republishes. */
   if(old && old->fetched>fetched && old->expires>time(NULL))return false;
   char *digest=g_compute_checksum_for_data(G_CHECKSUM_SHA256,payload,length);
   if(!digest)return false;
   if(old && !strcmp(old->sha256,digest) &&
      old->expires==expires && !strcmp(old->origin,origin)) {
      g_free(digest);return true;
   }
   if(!old && g_hash_table_size(entries)>=MAX_RESOURCES) {
      g_free(digest);return false;
   }
   Entry *entry=g_new0(Entry,1);
   g_strlcpy(entry->id,id,sizeof(entry->id));
   g_strlcpy(entry->origin,origin,sizeof(entry->origin));
   g_strlcpy(entry->sha256,digest,sizeof(entry->sha256));
   g_free(digest);
   entry->bytes=g_bytes_new(payload,length);
   entry->fetched=fetched;entry->expires=expires;
   g_hash_table_replace(entries,g_strdup(entry->id),entry);
   /* Source changes must be re-signed and advertised, not wait until
    * unrelated hardware discovery triggers a catalog rebuild. */
   rr_relay_catalog_dirty=true;
   push_update(entry);
   return true;
}
void rr_resource_catalog_visit(rr_resource_catalog_visit_fn callback,void *user) {
   if(!entries || !callback || !cfg_get_bool("resources.publish",true))return;
   GHashTableIter it;gpointer k,v;
   g_hash_table_iter_init(&it,entries);
   while(g_hash_table_iter_next(&it,&k,&v)) {
      Entry *e=v;
      if(e->expires<=time(NULL))continue;
      callback(e->id,e->origin,e->sha256,g_bytes_get_size(e->bytes),
               e->fetched,e->expires,user);
   }
}
static void on_request(const char *event,const void *data,size_t length,
                       rrconn_t *client,void *unused) {
   (void)event;(void)unused;
   if(!entries || !client || !client->authenticated ||
      length!=sizeof(rr_server_io_t))return;
   rr_server_io_t *io=(rr_server_io_t *)data;
   if(strcmp(dict_get(io->message,"msg.type",""),"resource-snapshot"))return;
   io->handled=true;io->result=true;
   const char *cmd=dict_get(io->message,"resource.cmd","");
   const char *id=dict_get(io->message,"resource.id","");
   if(!strcmp(cmd,"list")) {
      GHashTableIter it;gpointer key,value;
      g_hash_table_iter_init(&it,entries);
      while(g_hash_table_iter_next(&it,&key,&value)) {
         Entry *e=value;
         if(e->expires>time(NULL))send_status(client,e,"status");
      }
      return;
   }
   if(!supported_id(id))return;
   Entry *e=g_hash_table_lookup(entries,id);
   if(!strcmp(cmd,"subscribe")) {
      GHashTable *set=g_hash_table_lookup(subscribers,client);
      if(!set) {
         set=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,NULL);
         g_hash_table_insert(subscribers,client,set);
      }
      g_hash_table_add(set,g_strdup(id));
      if(e && e->expires>time(NULL)) {
         send_status(client,e,"status");
         send_page(client,e,0);
      }
   } else if(!strcmp(cmd,"unsubscribe")) {
      GHashTable *set=g_hash_table_lookup(subscribers,client);
      if(set) {
         g_hash_table_remove(set,id);
         if(!g_hash_table_size(set))g_hash_table_remove(subscribers,client);
      }
   } else if(!strcmp(cmd,"get") && e && e->expires>time(NULL)) {
      guint page=dict_get_uint(io->message,"resource.page",G_MAXUINT);
      send_page(client,e,page);
   }
}
static void disconnected(const char *event,const char *data,
                         rrconn_t *client,void *unused) {
   (void)event;(void)data;(void)unused;
   if(subscribers && client)g_hash_table_remove(subscribers,client);
}
static void poll_expiry(const char *event,const char *data,
                        rrconn_t *client,void *unused) {
   (void)event;(void)data;(void)client;(void)unused;
   if(!entries)return;
   /* Once per minute, not once per 20ms server.poll tick. Expiry removes
    * the published descriptor and invalidates the payload atomically. */
   static gint64 next_scan;
   gint64 now=time(NULL);
   if(now<next_scan)return;
   next_scan=now+60;
   GHashTableIter it;gpointer key,value;
   gboolean changed=FALSE;
   g_hash_table_iter_init(&it,entries);
   while(g_hash_table_iter_next(&it,&key,&value)) {
      Entry *e=value;
      if(e->expires>now)continue;
      g_hash_table_iter_remove(&it);
      changed=TRUE;
   }
   if(changed)rr_relay_catalog_dirty=true;
}
bool rr_resource_catalog_init(void) {
   if(entries)return true;
   entries=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,free_entry);
   subscribers=g_hash_table_new_full(g_direct_hash,g_direct_equal,NULL,
                                     (GDestroyNotify)g_hash_table_unref);
   event_on_binary(RR_SERVER_ROUTE_EVENT,on_request,NULL);
   event_on("disconnected",disconnected,NULL);
   event_on("server.poll",poll_expiry,NULL);
   return true;
}
void rr_resource_catalog_shutdown(void) {
   if(subscribers){g_hash_table_unref(subscribers);subscribers=NULL;}
   if(entries){g_hash_table_unref(entries);entries=NULL;}
}
