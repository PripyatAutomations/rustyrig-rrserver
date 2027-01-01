// SPDX-License-Identifier: GPL-2.0-only
/* Server-shared ionosonde observations. The server polls KC2G at most once
 * per TTL regardless of client count. The snapshot is raw KC2G JSON,
 * validated by the shared librustyrig parser; consumers cannot mistake
 * retrieval time for individual station observation time. */
#include <rrserver/ionosonde.cache.h>
#include <rrserver/receiver.http.h>
#include <rrserver/srv.send.h>
#include <librustyrig/ionosonde.h>
#include <librustyaxe/core.h>
#include <librustyaxe/json.h>
#include <librrprotocol/rrprotocol.h>
#include <librrprotocol/server.events.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <time.h>

#define IONO_URL "https://prop.kc2g.com/api/stations.json"
#define IONO_TTL (15*60)
#define IONO_RETRY (5*60)
#define IONO_MAX (2u*1024u*1024u)
#define IONO_CHUNK 12000u
static char *body,*cache_path;
static char digest[65];
static gint64 fetched_at,next_attempt;
static guint64 generation;
static gint cancelled;
static struct {
   GThread *thread;
   gint done;
   char *data;
   size_t length;
   long status;
   int result;
} fetch_job;
static gboolean validate(const char *payload,size_t length) {
   if(!payload || !length || length>IONO_MAX)return FALSE;
   rr_iono_snapshot *snapshot=rr_iono_parse_kc2g(payload,length);
   if(!snapshot)return FALSE;
   rr_iono_snapshot_free(snapshot);
   return TRUE;
}
static void persist(void) {
   if(!cache_path || !body)return;
   gchar *dir=g_path_get_dirname(cache_path);
   if(g_mkdir_with_parents(dir,0700)==0)
      (void)g_file_set_contents_full(cache_path,body,-1,
          G_FILE_SET_CONTENTS_CONSISTENT,0600,NULL);
   g_free(dir);
}
static gpointer worker(gpointer unused) {
   (void)unused;
   fetch_job.result=rr_receiver_http_fetch(IONO_URL,NULL,NULL,
       &cancelled,&fetch_job.data,&fetch_job.length,&fetch_job.status);
   g_atomic_int_set(&fetch_job.done,1);
   return NULL;
}
static void finish_fetch(void) {
   if(!fetch_job.thread || !g_atomic_int_get(&fetch_job.done))return;
   g_thread_join(fetch_job.thread);
   fetch_job.thread=NULL;
   gint64 now=time(NULL);
   if(fetch_job.result==RR_RECEIVER_HTTP_OK && fetch_job.status==200 &&
      validate(fetch_job.data,fetch_job.length)) {
      g_free(body);
      body=g_steal_pointer(&fetch_job.data);
      char *hash=g_compute_checksum_for_string(G_CHECKSUM_SHA256,body,-1);
      g_strlcpy(digest,hash?hash:"",sizeof(digest));g_free(hash);
      fetched_at=now;generation++;
      next_attempt=now+IONO_TTL;
      persist();
      Log(LOG_INFO,"space.ionosonde",
          "Cached GIRO observations: generation=%llu bytes=%zu next=%lld",
          (unsigned long long)generation,strlen(body),(long long)next_attempt);
   } else {
      next_attempt=now+IONO_RETRY;
      Log(LOG_WARN,"space.ionosonde",
          "Observation refresh failed: status=%ld result=%d last_good=%s",
          fetch_job.status,fetch_job.result,body?"yes":"no");
   }
   g_clear_pointer(&fetch_job.data,g_free);
   fetch_job.length=0;
}
static void request_fetch(void) {
   if(g_atomic_int_get(&cancelled) || fetch_job.thread ||
      time(NULL)<next_attempt)return;
   if(!rr_receiver_http_available()) {
      next_attempt=time(NULL)+IONO_RETRY;
      return;
   }
   g_atomic_int_set(&fetch_job.done,0);
   fetch_job.thread=g_thread_try_new("rr-ionsonde",worker,NULL,NULL);
   if(!fetch_job.thread)next_attempt=time(NULL)+IONO_RETRY;
}
static void status(rrconn_t *client,const char *request) {
   dict *d=dict_new();
   if(!d)return;
   dict_add(d,"msg.type","ionosonde-cache");
   dict_add(d,"iono.cmd","status");
   dict_add(d,"iono.request",request);
   dict_add(d,"iono.provider","kc2g-giro");
   dict_add(d,"iono.url",IONO_URL);
   dict_add(d,"iono.digest",digest);
   dict_add_ullong(d,"iono.generation",generation);
   dict_add_llong(d,"iono.fetched",fetched_at);
   dict_add_llong(d,"iono.next-refresh",next_attempt);
   dict_add_bool(d,"iono.fetching",fetch_job.thread!=NULL);
   dict_add_uint(d,"iono.bytes",body?(unsigned)strlen(body):0);
   ws_send_dict(NULL,client,d,WEBSOCKET_OP_TEXT);
   dict_free(d);
}
static void on_request(const char *event,const void *data,size_t len,
                       rrconn_t *client,void *user) {
   (void)event;(void)user;
   if(!client || !client->authenticated || len!=sizeof(rr_server_io_t))return;
   rr_server_io_t *io=(rr_server_io_t *)data;
   if(strcmp(dict_get(io->message,"msg.type",""),"ionosonde-cache"))return;
   io->handled=true;io->result=true;
   const char *cmd=dict_get(io->message,"iono.cmd","");
   const char *nonce=dict_get(io->message,"iono.request","");
   if(strlen(nonce)>64)return;
   finish_fetch();
   if(strcmp(cmd,"status") && strcmp(cmd,"list"))return;
   request_fetch();
   status(client,nonce);
   if(strcmp(cmd,"list") || !body)return;
   size_t size=strlen(body),chunks=(size+IONO_CHUNK-1)/IONO_CHUNK;
   if(!chunks || chunks>256)return;
   unsigned page=dict_get_uint(io->message,"iono.page",0);
   if(page>31 || (size_t)page*8>=chunks)return;
   for(size_t i=(size_t)page*8;i<MIN(chunks,(size_t)page*8+8);i++) {
      size_t offset=i*IONO_CHUNK;
      char *encoded=g_base64_encode((const guchar *)body+offset,
                                    MIN(IONO_CHUNK,size-offset));
      dict *row=dict_new();
      if(!row){g_free(encoded);break;}
      dict_add(row,"msg.type","ionosonde-cache");
      dict_add(row,"iono.cmd","chunk");
      dict_add(row,"iono.provider","kc2g-giro");
      dict_add(row,"iono.request",nonce);
      dict_add(row,"iono.digest",digest);
      dict_add_ullong(row,"iono.generation",generation);
      dict_add_uint(row,"iono.sequence",(unsigned)i);
      dict_add_uint(row,"iono.total",(unsigned)chunks);
      dict_add_uint(row,"iono.page",page);
      dict_add(row,"iono.encoding","base64");
      dict_add(row,"iono.data",encoded);
      gboolean ok=ws_send_dict(NULL,client,row,WEBSOCKET_OP_TEXT);
      dict_free(row);g_free(encoded);
      if(!ok)break;
   }
}
static void on_poll(const char *event,const char *data,
                    rrconn_t *client,void *unused) {
   (void)event;(void)data;(void)client;(void)unused;
   finish_fetch();
}
bool rrserver_ionosonde_cache_init(void) {
   g_atomic_int_set(&cancelled,0);
   cache_path=g_build_filename(g_get_user_cache_dir(),"rustyrig",
                              "server-ionosonde-kc2g.json",NULL);
   gsize len=0;
   char *saved=NULL;
   if(g_file_get_contents(cache_path,&saved,&len,NULL) &&
      validate(saved,len)) {
      body=saved;
      char *hash=g_compute_checksum_for_string(G_CHECKSUM_SHA256,body,-1);
      g_strlcpy(digest,hash?hash:"",sizeof(digest));g_free(hash);
      generation=1;
      Log(LOG_INFO,"space.ionosonde","Loaded last-good station snapshot (%zu bytes)",len);
   } else g_free(saved);
   /* Warm only when first authenticated client asks for status/list.
    * Cluster peers can elect one serving node with this endpoint. */
   event_on_binary(RR_SERVER_ROUTE_EVENT,on_request,NULL);
   event_on("server.poll",on_poll,NULL);
   return true;
}
void rrserver_ionosonde_cache_cancel(void) {
   g_atomic_int_set(&cancelled,1);
}
void rrserver_ionosonde_cache_shutdown(void) {
   rrserver_ionosonde_cache_cancel();
   if(fetch_job.thread)g_thread_join(fetch_job.thread);
   fetch_job.thread=NULL;
   g_clear_pointer(&fetch_job.data,g_free);
   g_clear_pointer(&body,g_free);
   g_clear_pointer(&cache_path,g_free);
}
