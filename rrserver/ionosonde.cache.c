// SPDX-License-Identifier: GPL-2.0-only
/* Server-shared ionosonde observations. The server polls KC2G at most once
 * per TTL regardless of client count. The snapshot is raw KC2G JSON,
 * validated by the shared librustyrig parser; consumers cannot mistake
 * retrieval time for individual station observation time. */
#include <rrserver/ionosonde.cache.h>
#include <rrserver/receiver.http.h>
#include <rrserver/relay.h>
#include <rrserver/link.h>
#include <rrserver/resource.catalog.h>
#include <rrserver/resource.source-trust.h>
#include <rrserver/database.h>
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
#define IONO_MESH_CHUNK 1800u
#define IONO_MESH_MAX_CHUNKS ((IONO_MAX+IONO_MESH_CHUNK-1)/IONO_MESH_CHUNK)
#define IONO_MESH_TIMEOUT 20
static char *body,*cache_path;
static char digest[65];
static gint64 fetched_at,next_attempt;
static guint64 generation;
static gint cancelled;
/* Exactly one active transfer per receiving rrserver. Pull one bounded
 * chunk at a time, preserving the mesh's node-message rate limit. */
static struct {
   char from[37],nonce[37],checksum[65];
   guint next,total;
   gint64 deadline,fetched;
   GByteArray *bytes;
} mesh_pull;
static gint64 mesh_last_try;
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
static void persist(void);
static void mesh_pull_reset(void) {
   if(mesh_pull.bytes)g_byte_array_unref(mesh_pull.bytes);
   memset(&mesh_pull,0,sizeof(mesh_pull));
}
static bool mesh_peer_usable(const char *uuid) {
   return uuid && g_uuid_string_is_valid(uuid) &&
          masterdb && rr_resource_source_trusted(masterdb,cfg_get("domain"),uuid);
}
static bool mesh_request_chunk(void) {
   if(!mesh_pull.from[0] || !mesh_pull.nonce[0] ||
      mesh_pull.next>IONO_MESH_MAX_CHUNKS)return false;
   gchar *request=g_strdup_printf("%s|%u",mesh_pull.nonce,mesh_pull.next);
   bool ok=rrserver_relay_node_message(mesh_pull.from,
                                       "user.resource.iono.get",request);
   g_free(request);
   if(ok)mesh_pull.deadline=time(NULL)+IONO_MESH_TIMEOUT;
   return ok;
}
static bool mesh_pull_start(void) {
   const char *source=cfg_get("resources.snapshot-source-node");
   if(!cfg_get_bool("mesh.node-messages.enabled",false) ||
      !mesh_peer_usable(source) || mesh_pull.nonce[0])return false;
   /* Rechecks failed/missing neighbors no more than once per minute. */
   if(mesh_last_try && time(NULL)-mesh_last_try<60)return false;
   mesh_last_try=time(NULL);
   char *nonce=g_uuid_string_random();
   if(!nonce)return false;
   g_strlcpy(mesh_pull.from,source,sizeof(mesh_pull.from));
   g_strlcpy(mesh_pull.nonce,nonce,sizeof(mesh_pull.nonce));
   g_free(nonce);
   mesh_pull.bytes=g_byte_array_sized_new(IONO_MESH_CHUNK*2);
   mesh_pull.next=0;
   if(mesh_request_chunk())return true;
   mesh_pull_reset();
   return false;
}
/* Simple strict decimal parser for mesh messages; no atof/atoi fallback. */
static bool parse_uint(const char *s,guint64 max,guint64 *value) {
   if(!s || !*s || strlen(s)>20)return false;
   for(const char *p=s;*p;p++)if(!g_ascii_isdigit(*p))return false;
   char *end=NULL;
   guint64 v=g_ascii_strtoull(s,&end,10);
   if(!end || *end || v>max)return false;
   *value=v;
   return true;
}
static void mesh_reply_chunk(const char *origin,const char *payload) {
   if(!cfg_get_bool("resources.authoritative",false) ||
      !cfg_get_bool("mesh.node-messages.enabled",false) ||
      !body || !digest[0] || !payload)return;
   gchar **parts=g_strsplit(payload,"|",3);
   guint64 seq=0;
   if(g_strv_length(parts)!=2 || !g_uuid_string_is_valid(parts[0]) ||
      !parse_uint(parts[1],IONO_MESH_MAX_CHUNKS,&seq))goto done;
   const size_t size=strlen(body);
   const size_t total=(size+IONO_MESH_CHUNK-1)/IONO_MESH_CHUNK;
   if(seq>=total || !total || total>IONO_MESH_MAX_CHUNKS)goto done;
   const size_t offset=seq*IONO_MESH_CHUNK;
   gchar *encoded=g_base64_encode((const guchar *)body+offset,
                                    MIN(IONO_MESH_CHUNK,size-offset));
   gchar *reply=g_strdup_printf("%s|%" G_GUINT64_FORMAT "|%" G_GINT64_FORMAT
      "|%s|%" G_GUINT64_FORMAT "|%zu|%s",
      parts[0],(guint64)generation,fetched_at,digest,seq,total,encoded);
   (void)rrserver_relay_node_message(origin,"user.resource.iono.chunk",reply);
   g_free(reply);g_free(encoded);
done:
   g_strfreev(parts);
}
static void mesh_receive_chunk(const char *origin,const char *payload) {
   if(!mesh_pull.nonce[0] || strcmp(origin,mesh_pull.from) ||
      !mesh_peer_usable(origin) || !payload ||
      time(NULL)>mesh_pull.deadline)return;
   if(strlen(payload)>4096)return;
   gchar **parts=g_strsplit(payload,"|",8);
   guint64 generation_remote=0,seen=0,count=0;
   guint64 fetched_remote=0;
   bool valid=g_strv_length(parts)==7 &&
      !strcmp(parts[0],mesh_pull.nonce) &&
      parse_uint(parts[1],G_MAXUINT64,&generation_remote) &&
      parse_uint(parts[2],G_MAXINT64,&fetched_remote) &&
      strlen(parts[3])==64 &&
      parse_uint(parts[4],IONO_MESH_MAX_CHUNKS,&seen) &&
      parse_uint(parts[5],IONO_MESH_MAX_CHUNKS,&count) &&
      count>0 && seen==mesh_pull.next &&
      (!mesh_pull.total || count==mesh_pull.total) &&
      (!mesh_pull.checksum[0] || !strcmp(mesh_pull.checksum,parts[3]));
   if(!valid)goto done;
   if(!mesh_pull.next) {
      mesh_pull.total=(guint)count;
      mesh_pull.fetched=(gint64)fetched_remote;
      g_strlcpy(mesh_pull.checksum,parts[3],sizeof(mesh_pull.checksum));
   }
   size_t textlen=strlen(parts[6]);
   if(!textlen || textlen>4*((IONO_MESH_CHUNK+2)/3) ||
      (textlen%4)!=0)goto done;
   gsize len=0;
   guchar *decoded=g_base64_decode(parts[6],&len);
   if(!decoded || !len || len>IONO_MESH_CHUNK ||
      mesh_pull.bytes->len+len>IONO_MAX) {
      g_free(decoded);
      goto done;
   }
   g_byte_array_append(mesh_pull.bytes,decoded,len);
   g_free(decoded);
   mesh_pull.next++;
   if(mesh_pull.next<mesh_pull.total) {
      if(!mesh_request_chunk())mesh_pull_reset();
      goto done;
   }
   /* Verify uncompressed content before replacing last-good snapshot.
    * Neither a remote generation counter nor a claim of freshness is proof. */
   gchar *hash=g_compute_checksum_for_data(G_CHECKSUM_SHA256,
       mesh_pull.bytes->data,mesh_pull.bytes->len);
   bool hash_ok=hash && !strcmp(hash,mesh_pull.checksum);
   g_free(hash);
   if(hash_ok && mesh_pull.fetched+IONO_TTL>time(NULL) &&
      mesh_pull.fetched>fetched_at &&
      mesh_pull.fetched<=time(NULL)+300 &&
      validate((const char *)mesh_pull.bytes->data,
               mesh_pull.bytes->len)) {
      char *copy=g_strndup((const char *)mesh_pull.bytes->data,
                          mesh_pull.bytes->len);
      g_free(body);
      body=copy;
      g_strlcpy(digest,mesh_pull.checksum,sizeof(digest));
      fetched_at=mesh_pull.fetched;
      generation++;
      next_attempt=mesh_pull.fetched+IONO_TTL;
      persist();
      (void)rr_resource_catalog_offer("ionosphere.kc2g.stations",
          origin,body,strlen(body),fetched_at,next_attempt);
      Log(LOG_INFO,"space.ionosonde",
          "Adopted validated mesh station snapshot from %s (%u bytes)",
          origin,mesh_pull.bytes->len);
   } else Log(LOG_WARN,"space.ionosonde",
              "Rejected invalid mesh station snapshot from %s",origin);
   mesh_pull_reset();
done:
   g_strfreev(parts);
}
bool rrserver_ionosonde_cache_mesh_ingest(const char *origin,
                                         const char *topic,
                                         const char *payload) {
   if(!topic || !g_str_has_prefix(topic,"user.resource.iono."))return false;
   /* Called ONLY by the authenticated/signed/replay-checked relay ingress.
    * Ordinary clients cannot inject this path. */
   if(!origin || !g_uuid_string_is_valid(origin))return true;
   if(!strcmp(topic,"user.resource.iono.get"))
      mesh_reply_chunk(origin,payload);
   else if(!strcmp(topic,"user.resource.iono.chunk"))
      mesh_receive_chunk(origin,payload);
   return true; /* Never forward resource protocol frames to scripts. */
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
      (void)rr_resource_catalog_offer("ionosphere.kc2g.stations",
          rrserver_links_node(),body,strlen(body),fetched_at,
          fetched_at+IONO_TTL);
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
   if(mesh_pull.nonce[0])return;
   if(mesh_pull_start())return;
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
   if(mesh_pull.nonce[0] && time(NULL)>mesh_pull.deadline) {
      Log(LOG_WARN,"space.ionosonde","Timed out mesh snapshot transfer from %s",mesh_pull.from);
      mesh_pull_reset();
      /* Peer unresponsive: retain last-good data and fall back to direct HTTP. */
      mesh_last_try=time(NULL);
      if(time(NULL)>=next_attempt)request_fetch();
   }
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
   mesh_pull_reset();
}
