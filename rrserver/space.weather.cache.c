// SPDX-License-Identifier: GPL-2.0-only
/* Low-frequency, server-owned NOAA space weather snapshot fetcher.
 * Main-loop completion publishes validated JSON into the same resource
 * catalog as SDR directories; worker threads never modify the registry. */
#include <rrserver/space.weather.cache.h>
#include <rrserver/resource.catalog.h>
#include <rrserver/receiver.http.h>
#include <rrserver/link.h>
#include <librustyaxe/core.h>
#include <librustyaxe/json.h>
#include <glib.h>
#include <string.h>
#include <time.h>
typedef struct {
   const char *id,*url;
   guint max_bytes,ttl;
   gint64 next,fetched;
   GThread *worker;
   gint finished;
   char *data;
   size_t length;
   long http;
   int result;
} WeatherSource;
static WeatherSource sources[]={
   {"hf.noaa.kp","https://services.swpc.noaa.gov/products/noaa-planetary-k-index.json",
      256*1024u,15*60u},
   {"hf.noaa.xray","https://services.swpc.noaa.gov/json/goes/primary/xrays-6-hour.json",
      2*1024*1024u,5*60u},
   {"hf.noaa.sfi","https://services.swpc.noaa.gov/products/summary/10cm-flux.json",
      64*1024u,15*60u}
};
static gint stopped;
static gboolean payload_valid(const WeatherSource *s,const char *body,size_t len) {
   if(!s || !body || len<20 || len>s->max_bytes || memchr(body,0,len) ||
      !g_utf8_validate(body,len,NULL))return FALSE;
   const char *p=body;
   while(p<body+len && g_ascii_isspace(*p))p++;
   if(p==body+len || *p!='[')return FALSE;
   /* Validate syntax and require an observation row with the same key
    * families as the client decoder. A naked [] is not usable weather. */
   dict *json=json2dict(body);
   if(!json)return FALSE;
   gboolean valid=FALSE;
   for(guint i=0;i<2048u;i++) {
      char key[96];
      g_snprintf(key,sizeof(key),"[%u].time_tag",i);
      if(dict_get_type(json,key)==VAL_END)break;
      const char *timestamp=dict_get(json,key,NULL);
      if(!timestamp || strlen(timestamp)<19 || strlen(timestamp)>70)continue;
      const char *metric=!strcmp(s->id,"hf.noaa.kp")?"Kp":
                         !strcmp(s->id,"hf.noaa.xray")?"flux":"flux";
      g_snprintf(key,sizeof(key),"[%u].%s",i,metric);
      if(dict_get_type(json,key)!=VAL_END) {valid=TRUE;break;}
      if(!strcmp(s->id,"hf.noaa.kp")) {
         g_snprintf(key,sizeof(key),"[%u].kp",i);
         if(dict_get_type(json,key)!=VAL_END) {valid=TRUE;break;}
      }
   }
   dict_free(json);
   return valid;
}
static gpointer fetch_worker(gpointer ptr) {
   WeatherSource *s=ptr;
   s->result=rr_receiver_http_fetch(s->url,NULL,NULL,&stopped,
                                    &s->data,&s->length,&s->http);
   g_atomic_int_set(&s->finished,1);
   return NULL;
}
static void collect(WeatherSource *s) {
   if(!s->worker || !g_atomic_int_get(&s->finished))return;
   g_thread_join(s->worker);
   s->worker=NULL;
   gint64 now=time(NULL);
   gboolean valid=s->result==RR_RECEIVER_HTTP_OK && s->http==200 &&
      payload_valid(s,s->data,s->length);
   if(valid) {
      s->fetched=now;
      s->next=now+s->ttl;
      (void)rr_resource_catalog_offer(s->id,rrserver_links_node(),
                                     s->data,s->length,now,s->next);
      Log(LOG_INFO,"space.weather","Shared NOAA %s snapshot (%zu bytes; expires=%lld)",
          s->id,s->length,(long long)s->next);
   } else {
      s->next=now+MAX(60u,s->ttl/2u);
      Log(LOG_WARN,"space.weather",
          "NOAA %s refresh unavailable (HTTP=%ld result=%d); retaining last good",
          s->id,s->http,s->result);
   }
   g_clear_pointer(&s->data,g_free);
   s->length=0;
}
static void on_poll(const char *event,const char *data,
                    rrconn_t *client,void *user) {
   (void)event;(void)data;(void)client;(void)user;
   if(g_atomic_int_get(&stopped))return;
   gint64 now=time(NULL);
   for(guint i=0;i<G_N_ELEMENTS(sources);i++) {
      WeatherSource *s=&sources[i];
      collect(s);
      if(s->worker || now<s->next ||
         !cfg_get_bool("resources.publish",true) ||
         !cfg_get_bool("resources.authoritative",true))continue;
      if(!rr_receiver_http_available()) {
         s->next=now+300;
         continue;
      }
      g_atomic_int_set(&s->finished,0);
      s->worker=g_thread_try_new("rr-swpc",fetch_worker,s,NULL);
      if(!s->worker)s->next=now+300;
   }
}
bool rrserver_space_weather_cache_init(void) {
   g_atomic_int_set(&stopped,0);
   /* Distribute sources over the first minutes of startup to avoid a burst.
    * Later checks remain source-specific. */
   gint64 now=time(NULL);
   for(guint i=0;i<G_N_ELEMENTS(sources);i++)
      sources[i].next=now+15*i;
   event_on("server.poll",on_poll,NULL);
   return true;
}
void rrserver_space_weather_cache_cancel(void) {
   g_atomic_int_set(&stopped,1);
}
void rrserver_space_weather_cache_shutdown(void) {
   rrserver_space_weather_cache_cancel();
   for(guint i=0;i<G_N_ELEMENTS(sources);i++) {
      WeatherSource *s=&sources[i];
      if(s->worker)g_thread_join(s->worker);
      s->worker=NULL;
      g_clear_pointer(&s->data,g_free);
   }
}
