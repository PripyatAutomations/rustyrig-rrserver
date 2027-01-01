// SPDX-License-Identifier: GPL-2.0-only
/* Shared server-side cache for public FM-DX, UberSDR and SDR List feeds.
 * One bounded HTTPS fetch per source/TTL, never one per client or receiver.
 * Authenticated clients receive SHA256 verified, paged schema-1 snapshots.
 * This is catalog metadata, not an active SDR/room inventory. */
#include <glib.h>
#include <glib/gstdio.h>
#include <sqlite3.h>
#include <rrserver/receiver.http.h>

#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <math.h>
#include <librustyaxe/core.h>
#include <librustyaxe/json.h>
#include <librustyrig/directory.schema.h>
#include <librustyrig/directory.normalize.h>
#include <librrprotocol/rrprotocol.h>
#include <librrprotocol/receiver.catalog-wire.h>
#include <librustyaxe/transport.h>
#include <rrserver/srv.send.h>
#include <librrprotocol/server.events.h>
#include <librustyrig/directory.sources.h>
#include <rrserver/receiver.public.h>
#include <rrserver/resource.catalog.h>
#include <rrserver/link.h>

#define MAX_BODY (8u * 1024u * 1024u)
#define CHUNK 12000u
#define TTL (24 * 3600)
#define RETRY (3600)
typedef struct {
   const char *provider, *default_url;
   char *source, *payload;
   char digest[65];
   time_t fetched, next, last_attempt;
   guint64 generation;
   long http;
   int curl;
   struct {
      GThread *thread;
      gint done;
      char *url, *bytes;
      size_t size;
      long http;
      int result;
   } job;
} PublicSource;
static PublicSource sources[] = {
   {.provider="fmdx", .default_url="https://servers.fmdx.org/api/"},
   {.provider="ubersdr", .default_url="https://instances.ubersdr.org/api/instances"},
   {.provider="sdrlist", .default_url="https://sdr-list.xyz/api/v1/receivers"},
   {.provider="receiverbook", .default_url="https://www.receiverbook.de/map?type=openwebrx"},
   {.provider="sdrx", .default_url="https://sdrx.io/stations.json"},
   {.provider="cqdx", .default_url="https://cqdx.io/api/v1/receivers/kiwisdr"},
   {.provider="rbkiwi", .default_url="https://www.receiverbook.de/map?type=kiwisdr"}
};
static sqlite3 *db;
static gint fetch_cancelled;
static char *cache_path;

static bool source_allowed(const char *url) {
   if (!url || !g_str_has_prefix(url,"https://")) return false;
   GUri *uri = g_uri_parse(url,G_URI_FLAGS_NONE,NULL);
   if (!uri) return false;
   const char *host = g_uri_get_host(uri);
   bool okay = host && *host && !g_uri_get_userinfo(uri) && !g_uri_get_fragment(uri) &&
      !g_str_has_suffix(host,".kiwisdr.com") && strcmp(host,"kiwisdr.com");
   g_uri_unref(uri);
   return okay;
}
/* Raw upstream provider adapters are shared with standalone clients. */
static char *normalize(PublicSource *s, const char *raw) {
   return rr_directory_public_normalize(s->provider, raw);
}
static bool valid_snapshot(const PublicSource *s, const char *json) {
   return s && json && rr_directory_schema_valid(json, strlen(json), s->provider);
}
static void save(PublicSource *s) {
   sqlite3_stmt *stmt=NULL;
   if (sqlite3_prepare_v2(db,"INSERT INTO catalog(provider,source,payload,digest,generation,fetched,next)"
                           " VALUES(?,?,?,?,?,?,?) ON CONFLICT(provider) DO UPDATE SET "
                           "source=excluded.source,payload=excluded.payload,digest=excluded.digest,"
                           "generation=excluded.generation,fetched=excluded.fetched,next=excluded.next",
                           -1,&stmt,NULL)==SQLITE_OK) {
      sqlite3_bind_text(stmt,1,s->provider,-1,SQLITE_STATIC);
      sqlite3_bind_text(stmt,2,s->source?s->source:"",-1,SQLITE_TRANSIENT);
      sqlite3_bind_text(stmt,3,s->payload?s->payload:"",-1,SQLITE_TRANSIENT);
      sqlite3_bind_text(stmt,4,s->digest,-1,SQLITE_TRANSIENT);
      sqlite3_bind_int64(stmt,5,(sqlite3_int64)s->generation);
      sqlite3_bind_int64(stmt,6,s->fetched);
      sqlite3_bind_int64(stmt,7,s->next);
      if (sqlite3_step(stmt)!=SQLITE_DONE)
         Log(LOG_WARN,"receiver.public","Cannot persist %s SDR directory: %s",s->provider,sqlite3_errmsg(db));
   }
   sqlite3_finalize(stmt);
}
static gpointer fetch(gpointer user) {
   PublicSource *s = user;
   s->job.result = rr_receiver_http_fetch(s->job.url, NULL, NULL,
                                          &fetch_cancelled, &s->job.bytes,
                                          &s->job.size, &s->job.http);
   if (s->job.result == RR_RECEIVER_HTTP_OK && s->job.http == 200 && s->job.bytes) {
      /* Keep provider-specific parsing off the server event loop. */
      char *converted = normalize(s, s->job.bytes);
      g_clear_pointer(&s->job.bytes, g_free);
      s->job.bytes = converted;
      s->job.size = converted ? strlen(converted) : 0;
   }
   g_atomic_int_set(&s->job.done, 1);
   return NULL;
}
/* Count entries in a validated normalized snapshot, not unique radios
 * across providers. URL deduplication happens downstream. */
static unsigned snapshot_entries(const char *json) {
   dict *d=json2dict(json);
   if (!d) return 0;
   unsigned count=0;
   for (; count<10000; ++count) {
      char key[64];
      g_snprintf(key,sizeof(key),"receivers[%u].url",count);
      if (dict_get_type(d,key)==VAL_END) break;
   }
   dict_free(d);
   return count;
}
static void offer_public_snapshot(const PublicSource *s) {
   if(!s || !s->payload || !s->fetched ||
      s->fetched+TTL<=time(NULL))return;
   char id[64];
   g_snprintf(id,sizeof(id),"sdr.%s.directory",s->provider);
   (void)rr_resource_catalog_offer(id,rrserver_links_node(),
       s->payload,strlen(s->payload),s->fetched,s->fetched+TTL);
}
static void collect_finished(PublicSource *s) {
   if (!s->job.thread || !g_atomic_int_get(&s->job.done)) return;
   g_thread_join(s->job.thread); s->job.thread=NULL;
   time_t now=time(NULL);
   s->last_attempt=now;s->http=s->job.http;s->curl=s->job.result;
   char *new_json=s->job.result==RR_RECEIVER_HTTP_OK && s->job.http==200 ?
      g_steal_pointer(&s->job.bytes) : NULL;
   if (new_json && valid_snapshot(s,new_json)) {
      g_free(s->payload);s->payload=new_json;
      g_free(s->source);s->source=g_strdup(s->job.url);
      char *hash=g_compute_checksum_for_string(G_CHECKSUM_SHA256,s->payload,-1);
      g_strlcpy(s->digest,hash?hash:"",sizeof(s->digest));g_free(hash);
      s->generation++;s->fetched=now;s->next=now+TTL;
      offer_public_snapshot(s);
      Log(LOG_INFO,"receiver.public","Directory fetch succeeded: provider=%s HTTP=200 generation=%llu entries=%u bytes=%zu next_refresh=%lld",s->provider,(unsigned long long)s->generation,snapshot_entries(s->payload),strlen(s->payload),(long long)s->next);
   } else {
      g_free(new_json);
      s->next=now+(!strcmp(s->provider,"sdrx")?TTL:RETRY);
      Log(LOG_WARN,"receiver.public","Directory fetch failed: provider=%s HTTP=%ld curl=%d (%s) cache=%s cached_entries=%u cache_age_sec=%lld%s",
          s->provider,s->job.http,s->job.result,rr_receiver_http_error(s->job.result),
          s->payload?"retained":"absent",s->payload?snapshot_entries(s->payload):0,
          s->payload && s->fetched ? (long long)(now-s->fetched) : -1LL,
          s->job.result==RR_RECEIVER_HTTP_OK && s->job.http==200?" (invalid payload)":"");
   }
   save(s);
   g_clear_pointer(&s->job.url,g_free);
   g_clear_pointer(&s->job.bytes,g_free);
   s->job.size=0;
}
static void start_fetch(PublicSource *s,bool force) {
   if (g_atomic_int_get(&fetch_cancelled)) return;
   if (!db || s->job.thread || (!force && time(NULL)<s->next)) return;
   g_autofree char *url=rr_directory_source_url(s->provider,s->default_url);
   if (!source_allowed(url)) {
      Log(LOG_WARN,"receiver.public","Directory fetch skipped: provider=%s disabled/invalid URL",s->provider);
      s->next=time(NULL)+RETRY;
      return;
   }
   if (!rr_receiver_http_available()) {
      Log(LOG_WARN,"receiver.public","Directory fetch deferred: provider=%s optional directory HTTP module not installed",s->provider);
      s->next=time(NULL)+RETRY;
      return;
   }
   s->job.url=g_strdup(url);
   s->job.http=0;s->job.result=RR_RECEIVER_HTTP_UNAVAILABLE;
   g_atomic_int_set(&s->job.done,0);
   Log(LOG_INFO,"receiver.public","Directory fetch start: provider=%s forced=%s",s->provider,force?"yes":"no");
   s->job.thread=g_thread_try_new("rr-public-sdr-catalog",fetch,s,NULL);
   if (!s->job.thread) {
      Log(LOG_WARN,"receiver.public","Directory fetch failed: provider=%s unable to start worker",s->provider);
      g_clear_pointer(&s->job.url,g_free);
      s->next=time(NULL)+RETRY;
   }
}
static void send_status(PublicSource *s,rrconn_t *client,const char *nonce,const char *cmd) {
   dict *d=dict_new();
   if (!d) return;
   dict_add(d,"msg.type","receiver-directory");
   dict_add(d,"directory.cmd",cmd);
   dict_add(d,"directory.provider",s->provider);
   dict_add(d,"directory.request",nonce);
   dict_add(d,"directory.digest",s->digest);
   dict_add(d,"directory.source",s->source?s->source:"");
   dict_add_ullong(d,"directory.generation",s->generation);
   dict_add_llong(d,"directory.fetched",s->fetched);
   dict_add_llong(d,"directory.published",s->fetched);
   dict_add_llong(d,"directory.published-age",s->fetched?time(NULL)-s->fetched:0);
   dict_add_llong(d,"directory.last-attempt",s->last_attempt);
   dict_add_llong(d,"directory.last-http",s->http);
   dict_add_llong(d,"directory.last-curl",s->curl);
   dict_add_llong(d,"directory.next-refresh",s->next);
   dict_add_bool(d,"directory.fetching",s->job.thread!=NULL);
   ws_send_dict(NULL,client,d,WEBSOCKET_OP_TEXT);
   dict_free(d);
}
static void on_request(const char *event,const void *data,size_t length,rrconn_t *client,void *user) {
   (void)event;(void)user;
   if (!client || !client->authenticated || length!=sizeof(rr_server_io_t)) return;
   rr_server_io_t *io=(rr_server_io_t *)data;
   if (strcmp(dict_get(io->message,"msg.type",""),"receiver-directory")) return;
   const char *provider=dict_get(io->message,"directory.provider","");
   PublicSource *s=NULL;
   for (guint i=0;i<G_N_ELEMENTS(sources);++i)
      if (!strcmp(provider,sources[i].provider)) {
         s=&sources[i];
         break;
      }
   if (!s) return;
   io->handled=true;io->result=true;
   const char *cmd=dict_get(io->message,"directory.cmd","");
   const char *nonce=dict_get(io->message,"directory.request","");
   if (strlen(nonce)>64) return;
   collect_finished(s);
   if (!strcmp(cmd,"status") || !strcmp(cmd,"list")) {
      start_fetch(s,false);
      send_status(s,client,nonce,"status");
      if (strcmp(cmd,"list") || !s->payload) return;
      size_t len=strlen(s->payload), chunks=(len+CHUNK-1)/CHUNK;
      if (!chunks || chunks>1024) return;
      unsigned page=dict_get_uint(io->message,"directory.page",0);
      if (page>127 || (size_t)page*8>=chunks) return;
      const bool binary = !strcmp(dict_get(io->message, "directory.encoding", ""), "binframe") &&
         client->native_transport &&
         (rr_transport_capabilities(client->native_transport) & RR_TRANSPORT_BINARY_MESSAGES);
      for (size_t i=(size_t)page*8;i<MIN((size_t)page*8+8,chunks);++i) {
         if (!rrserver_directory_chunk_ready(client)) break;
         size_t offset=i*CHUNK;
         if (binary) {
            uint8_t *frame = NULL;
            size_t bytes = MIN(CHUNK, len-offset);
            int frame_len = rr_catalog_wire_pack(&frame, s->provider, nonce, s->digest,
                                                  s->generation, (uint32_t)i, (uint32_t)chunks,
                                                  (const uint8_t *)s->payload + offset, bytes);
            int result = frame_len > 0
               ? rr_transport_send_binary_message(client->native_transport, frame, (size_t)frame_len)
               : RR_TRANSPORT_IO_ERROR;
            free(frame);
            if (result != RR_TRANSPORT_OK) {
               Log(LOG_WARN, "receiver.directory",
                   "Binary catalog chunk deferred: provider=%s seq=%zu status=%d", s->provider, i, result);
               break;
            }
            continue;
         }
         char *encoded=g_base64_encode((const guchar *)s->payload+offset,MIN(CHUNK,len-offset));
         dict *row=dict_new();
         if (!row) {
            g_free(encoded);
            break;
         }
         dict_add(row,"msg.type","receiver-directory");
         dict_add(row,"directory.cmd","chunk");
         dict_add(row,"directory.provider",s->provider);
         dict_add(row,"directory.request",nonce);
         dict_add(row,"directory.digest",s->digest);
         dict_add_ullong(row,"directory.generation",s->generation);
         dict_add_uint(row,"directory.sequence",(unsigned)i);
         dict_add_uint(row,"directory.total",(unsigned)chunks);
         dict_add_uint(row,"directory.page",page);
         dict_add(row,"directory.encoding","base64");
         dict_add(row,"directory.data",encoded);
         bool sent=ws_send_dict(NULL,client,row,WEBSOCKET_OP_TEXT);
         dict_free(row);
         g_free(encoded);
         if (!sent) break;
      }
   } else if (!strcmp(cmd,"refresh")) {
      if (!client->user || !has_priv(client->user->uid,"owner|admin|kiwi.dir.refresh")) {
         dict *denied=dict_new();
         dict_add(denied,"msg.type","receiver-directory");
         dict_add(denied,"directory.cmd","denied");
         dict_add(denied,"directory.provider",s->provider);
         dict_add(denied,"directory.request",nonce);
         dict_add(denied,"directory.error","Owner, admin or kiwi.dir.refresh privilege required");
         ws_send_dict(NULL,client,denied,WEBSOCKET_OP_TEXT);
         dict_free(denied);
         return;
      }
      if (!s->job.thread && time(NULL)-s->last_attempt>=60) start_fetch(s,true);
      send_status(s,client,nonce,"status");
   }
}
static void on_poll(const char *event,const char *data,rrconn_t *client,void *user) {
   (void)event;(void)data;(void)client;(void)user;
   for (guint i=0;i<G_N_ELEMENTS(sources);++i) {
      PublicSource *s=&sources[i];
      /* Poll only for worker completion. Upstream fetches are demand-driven. */
      collect_finished(s);
   }
}
bool rrserver_receiver_public_init(void) {
   g_atomic_int_set(&fetch_cancelled, 0);
   cache_path=g_build_filename(g_get_user_cache_dir(),"rustyrig","server-public-sdrs.sqlite3",NULL);
   char *dir=g_path_get_dirname(cache_path);
   bool okay=!g_mkdir_with_parents(dir,0700) && sqlite3_open(cache_path,&db)==SQLITE_OK;
   g_free(dir);
   if (!okay) return false;
   g_chmod(cache_path,0600);
   if (sqlite3_exec(db,"CREATE TABLE IF NOT EXISTS catalog(provider TEXT PRIMARY KEY,"
          "source TEXT,payload TEXT,digest TEXT,generation INTEGER,fetched INTEGER,next INTEGER)",
          NULL,NULL,NULL)!=SQLITE_OK) return false;
   sqlite3_stmt *stmt=NULL;
   for (guint i=0;i<G_N_ELEMENTS(sources);++i) {
      PublicSource *s=&sources[i];
      if (sqlite3_prepare_v2(db,"SELECT source,payload,digest,generation,fetched,next FROM catalog WHERE provider=?",
            -1,&stmt,NULL)!=SQLITE_OK) continue;
      sqlite3_bind_text(stmt,1,s->provider,-1,SQLITE_STATIC);
      if (sqlite3_step(stmt)==SQLITE_ROW) {
         s->source=g_strdup((const char *)sqlite3_column_text(stmt,0));
         s->payload=g_strdup((const char *)sqlite3_column_text(stmt,1));
         s->generation=sqlite3_column_int64(stmt,3);
         s->fetched=sqlite3_column_int64(stmt,4);
         s->next=sqlite3_column_int64(stmt,5);
         char *sum=s->payload?g_compute_checksum_for_string(G_CHECKSUM_SHA256,s->payload,-1):NULL;
         if (!sum || !valid_snapshot(s,s->payload) ||
             g_strcmp0(sum,(const char *)sqlite3_column_text(stmt,2))) {
            g_clear_pointer(&s->payload,g_free);s->next=0;
         } else g_strlcpy(s->digest,sum,sizeof(s->digest));
         g_free(sum);
      }
      sqlite3_finalize(stmt);stmt=NULL;
      g_autofree char *configured=rr_directory_source_url(s->provider,s->default_url);
      if (g_strcmp0(s->source,configured)) s->next=0;
      Log(LOG_INFO,"receiver.public","%s cached generation %llu; next upstream check %lld",
          s->provider,(unsigned long long)s->generation,(long long)s->next);
   }
   for(guint i=0;i<G_N_ELEMENTS(sources);i++)offer_public_snapshot(&sources[i]);
   event_on_binary(RR_SERVER_ROUTE_EVENT,on_request,NULL);
   event_on("server.poll",on_poll,NULL);
   return true;
}
void rrserver_receiver_public_cancel(void) {
   g_atomic_int_set(&fetch_cancelled, 1);
}

void rrserver_receiver_public_shutdown(void) {
   rrserver_receiver_public_cancel();
   for (guint i=0;i<G_N_ELEMENTS(sources);++i) {
      PublicSource *s=&sources[i];
      if (s->job.thread) g_thread_join(s->job.thread);
      s->job.thread=NULL;
      g_free(s->job.url);g_free(s->job.bytes);
      g_clear_pointer(&s->source,g_free);
      g_clear_pointer(&s->payload,g_free);
   }
   if (db) {
      sqlite3_close(db);
      db=NULL;
   }
   g_clear_pointer(&cache_path,g_free);
}
