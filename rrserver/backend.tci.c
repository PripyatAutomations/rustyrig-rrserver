// SPDX-License-Identifier: GPL-2.0-only
/* Expert Electronics TCI radio-control backend. All network operations are
 * owned by the existing per-rig CAT worker; no GTK, hidden PCM route or
 * independent PTT authority. Media/IQ are intentionally not consumed until
 * an explicit graph source is bound (see doc/tci.md). */
#include <rrserver/backend.h>
#include <rrserver/backend.worker.h>
#include <rrserver/rig.registry.h>
#include <rrserver/rig.properties.h>
#include <rrserver/media.h>
#include <librustyaxe/transport.wss.h>
#include <librustyrig/tci.session.h>
#include <librustyrig/tci.h>
#include <librustyrig/audio.engine.h>
#include <librustyaxe/core.h>
#include <glib.h>
#include <gio/gio.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <strings.h>
/* A 20ms graph-owned HQ stereo frame; copied before leaving the mixer.
 * Worker sends up to five frames per idle tick. The queue is bounded,
 * and old frames are discarded rather than silently growing TX latency. */
#define TCI_TX_QUEUE_LIMIT 12u
#define TCI_TX_MAX_FRAMES 3840u /* 20 ms at 192 kHz */
#define TCI_TX_PREPARED_LIMIT 12u
typedef struct {
   guint64 submitted_at_us;
   unsigned rate,lane_mask;
   size_t frames,offset;
   gint graph_epoch;
   int16_t stereo[TCI_TX_MAX_FRAMES*2u];
} tci_tx_item_t;
static GMutex tci_tx_lock;
static gint tci_tx_epoch; /* Incremented at every committed graph Apply. */
static GHashTable *tci_tx_peers; /* UUID -> tci_backend_t*, under tci_tx_lock */
typedef struct {
   rr_transport_t *socket;
   char *url,*pin,*ca_file;
   guint receiver,audio_channels,iq_rate,waterfall_fps;
   bool iq_enabled,iq_started,audio_enabled,audio_started;
   rr_server_rig_t *owner; /* only borrowed for existing backend RX graph gate */
   gint64 retry_at;
   bool open,closing,ptt,ptt_known,tx_granted,tx_enabled,tx_resample_enabled;
   rr_pcm_resampler_t *tx_resampler; /* backend worker thread only */
   unsigned tx_resample_source_rate;
   GQueue tx_prepared; /* 48 kHz output, backend worker only */
   gint tx_discontinuity; /* Mixer indicates a dropped block */
   gint tx_ready; /* Atomic: published only after verified PTT ON echo. */
   char rig_uuid[64];
   GQueue tx_queue; /* tci_tx_item_t*, guarded by tci_tx_lock */
   guint64 ptt_echo_count;
   rr_vfo_data_t state[MAX_VFOS];
   bool known[MAX_VFOS];
   guint64 rx_audio_frames,iq_samples,iq_center_hz;
   gint64 iq_last_spectrum_us;
   char last_error[160];
} tci_backend_t;
static tci_backend_t *tci(rr_backend_t *b) {
   return rr_backend_instance_data(b);
}
bool rr_backend_tci_tx_submit(const char *uuid,const int16_t *stereo,
                              size_t frames,unsigned rate,unsigned lane_mask) {
   if(!uuid || !*uuid || !stereo || !frames ||
      frames>TCI_TX_MAX_FRAMES || rate<8000u || rate>192000u ||
      rate%50u || frames!=rate/50u ||
      !(lane_mask&3u) || (lane_mask&~3u))return false;
   bool accepted=false;
   g_mutex_lock(&tci_tx_lock);
   tci_backend_t *peer=tci_tx_peers?
                        g_hash_table_lookup(tci_tx_peers,uuid):NULL;
   if(peer && g_atomic_int_get(&peer->tx_ready) &&
      g_queue_get_length(&peer->tx_queue)<TCI_TX_QUEUE_LIMIT) {
      tci_tx_item_t *item=g_new(tci_tx_item_t,1);
      if(item) {
         item->submitted_at_us=(guint64)g_get_monotonic_time();
         item->rate=rate;item->lane_mask=lane_mask;item->frames=frames;
         item->graph_epoch=g_atomic_int_get(&tci_tx_epoch);
         memcpy(item->stereo,stereo,frames*2u*sizeof(stereo[0]));
         g_queue_push_tail(&peer->tx_queue,item);
         accepted=true;
      }
   }
   if(!accepted && peer)g_atomic_int_set(&peer->tx_discontinuity,1);
   g_mutex_unlock(&tci_tx_lock);
   return accepted;
}
void rr_backend_tci_tx_route_epoch_changed(void) {
   g_mutex_lock(&tci_tx_lock);
   g_atomic_int_inc(&tci_tx_epoch);
   if(tci_tx_peers) {
      GHashTableIter iter;
      gpointer key,value;
      g_hash_table_iter_init(&iter,tci_tx_peers);
      while(g_hash_table_iter_next(&iter,&key,&value)) {
         tci_backend_t *t=value;
         while(!g_queue_is_empty(&t->tx_queue))
            g_free(g_queue_pop_head(&t->tx_queue));
         g_atomic_int_set(&t->tx_discontinuity,1);
      }
   }
   g_mutex_unlock(&tci_tx_lock);
}
static void tci_tx_clear(tci_backend_t *t) {
   g_mutex_lock(&tci_tx_lock);
   while(!g_queue_is_empty(&t->tx_queue))
      g_free(g_queue_pop_head(&t->tx_queue));
   g_mutex_unlock(&tci_tx_lock);
   while(!g_queue_is_empty(&t->tx_prepared))
      g_free(g_queue_pop_head(&t->tx_prepared));
   if(t->tx_resampler)rr_pcm_resampler_reset(t->tx_resampler);
   g_atomic_int_set(&t->tx_discontinuity,0);
}
/* Called exclusively from the CAT worker. Source frames arrive as 20ms
 * native-clock blocks; the existing shared bandlimited stereo FIR produces
 * a separate 48k transport clock. No DSP runs in the mixer callback.
 * Preserve L/R identity and avoid automatic mono duplication. */
static void tci_tx_prepare(tci_backend_t *t) {
   const gint epoch=g_atomic_int_get(&tci_tx_epoch);
   if(g_atomic_int_compare_and_exchange(&t->tx_discontinuity,1,0)) {
      while(!g_queue_is_empty(&t->tx_prepared))
         g_free(g_queue_pop_head(&t->tx_prepared));
      if(t->tx_resampler)rr_pcm_resampler_reset(t->tx_resampler);
   }
   while(g_queue_get_length(&t->tx_prepared)<TCI_TX_PREPARED_LIMIT) {
      g_mutex_lock(&tci_tx_lock);
      tci_tx_item_t *item=g_queue_pop_head(&t->tx_queue);
      g_mutex_unlock(&tci_tx_lock);
      if(!item)break;
      if(item->graph_epoch!=epoch ||
         (guint64)g_get_monotonic_time()-item->submitted_at_us>200000u ||
         (item->rate!=48000u && !t->tx_resample_enabled)) {
         g_free(item);continue;
      }
      if(item->rate!=t->tx_resample_source_rate) {
         rr_pcm_resampler_free(t->tx_resampler);
         t->tx_resampler=rr_pcm_resampler_new(item->rate,48000u);
         t->tx_resample_source_rate=t->tx_resampler?item->rate:0u;
         /* A native clock change is a discontinuity, not a pitch shift. */
         while(!g_queue_is_empty(&t->tx_prepared))
            g_free(g_queue_pop_head(&t->tx_prepared));
      }
      if(!t->tx_resampler) {g_free(item);continue;}
      const size_t bound=rr_pcm_resampler_output_bound(t->tx_resampler,
                                                       item->frames);
      if(!bound || bound>TCI_TX_MAX_FRAMES) {g_free(item);continue;}
      tci_tx_item_t *prepared=g_new(tci_tx_item_t,1);
      size_t produced=0;
      if(!prepared ||
         !rr_pcm_resampler_process(t->tx_resampler,item->stereo,item->frames,
                                   prepared->stereo,TCI_TX_MAX_FRAMES,&produced)) {
         g_free(prepared);g_free(item);continue;
      }
      prepared->submitted_at_us=item->submitted_at_us;
      prepared->rate=48000u;
      prepared->lane_mask=item->lane_mask;
      prepared->frames=produced;
      prepared->offset=0;
      prepared->graph_epoch=epoch;
      g_free(item);
      if(!produced || epoch!=g_atomic_int_get(&tci_tx_epoch)) {
         g_free(prepared);continue;
      }
      g_queue_push_tail(&t->tx_prepared,prepared);
   }
}
/* ExpertSDR TCI drives TX timing: every TX_AUDIO_STREAM reply must
 * correspond to an inbound TX_CHRONO request of exactly this length.
 * PTT confirmation alone is not permission to send unsolicited frames. */
static void tci_tx_on_chrono(tci_backend_t *t,
                             const rr_tci_stream_t *chrono) {
   if(!t || !chrono || !t->socket || !t->open || !t->tx_enabled ||
      !t->tx_granted || !t->ptt_known || !t->ptt ||
      !g_atomic_int_get(&t->tx_ready) ||
      chrono->receiver!=t->receiver ||
      chrono->sample_rate!=48000u ||
      (chrono->channels!=1u && chrono->channels!=2u) ||
      !chrono->length || chrono->length>RR_TCI_MAX_SAMPLES ||
      chrono->length%chrono->channels)return;
   const size_t frames=chrono->length/chrono->channels;
   float pcm[RR_TCI_MAX_SAMPLES];
   bool complete=false;
   const guint64 now=(guint64)g_get_monotonic_time();
   tci_tx_prepare(t);
   g_mutex_lock(&tci_tx_lock);
   /* Old queued audio cannot be sent on a newly initiated keyed epoch. */
   while(!g_queue_is_empty(&t->tx_prepared)) {
      tci_tx_item_t *item=g_queue_peek_head(&t->tx_prepared);
      if(now-item->submitted_at_us<=200000u)break;
      g_free(g_queue_pop_head(&t->tx_prepared));
   }
   const gint assembled_epoch=g_atomic_int_get(&tci_tx_epoch);
   size_t available=0;
   unsigned expected_mask=0;
   for(GList *p=t->tx_prepared.head;p;p=p->next) {
      const tci_tx_item_t *item=p->data;
      const unsigned channels=(item->lane_mask&3u)==3u?2u:1u;
      if(item->graph_epoch!=assembled_epoch ||
         item->rate!=48000u || channels!=chrono->channels ||
         (expected_mask && expected_mask!=item->lane_mask) ||
         now-item->submitted_at_us>200000u)break;
      expected_mask=item->lane_mask;
      available+=item->frames-item->offset;
      if(available>=frames)break;
   }
   if(available>=frames) {
      size_t used=0;
      while(used<frames) {
         tci_tx_item_t *item=g_queue_peek_head(&t->tx_prepared);
         const size_t take=MIN(frames-used,item->frames-item->offset);
         for(size_t i=0;i<take;i++) {
            const int16_t *s=&item->stereo[(item->offset+i)*2u];
            if(chrono->channels==2u) {
               pcm[(used+i)*2u]=(float)s[0]/32768.f;
               pcm[(used+i)*2u+1u]=(float)s[1]/32768.f;
            } else
               pcm[used+i]=(float)s[(item->lane_mask&2u)?1u:0u]/32768.f;
         }
         used+=take;
         item->offset+=take;
         if(item->offset==item->frames)
            g_free(g_queue_pop_head(&t->tx_prepared));
      }
      complete=true;
   }
   g_mutex_unlock(&tci_tx_lock);
   if(!complete || assembled_epoch!=g_atomic_int_get(&tci_tx_epoch))
      return; /* A graph Apply revoked these input samples. */
   uint8_t packet[RR_TCI_HEADER_SIZE+RR_TCI_MAX_SAMPLES*2u];
   const size_t bytes=rr_tci_tx_audio_packet(t->receiver,48000u,
                              chrono->channels,pcm,frames,
                              packet,sizeof(packet));
   if(!bytes || rr_transport_queued_bytes(t->socket)>128u*1024u ||
      rr_transport_send_binary_message(t->socket,packet,bytes)!=
       RR_TRANSPORT_OK)tci_tx_clear(t);
}
static rr_mode_t decode_mode(const char *mode) {
   if(!strcasecmp(mode,"LSB"))return MODE_LSB;
   if(!strcasecmp(mode,"USB"))return MODE_USB;
   if(!strcasecmp(mode,"AM"))return MODE_AM;
   if(!strcasecmp(mode,"FM") || !strcasecmp(mode,"NFM"))return MODE_FM;
   if(!strcasecmp(mode,"CW") || !strcasecmp(mode,"CWR"))return MODE_CW;
   if(!strcasecmp(mode,"DIGL") || !strcasecmp(mode,"LSB-D"))return MODE_DL;
   if(!strcasecmp(mode,"DIGU") || !strcasecmp(mode,"USB-D"))return MODE_DU;
   return MODE_NONE;
}
static const char *encode_mode(rr_mode_t mode) {
   switch(mode) {
      case MODE_LSB:case MODE_ML:return "LSB";
      case MODE_USB:case MODE_MU:return "USB";
      case MODE_AM:return "AM";
      case MODE_FM:case MODE_MFM:case MODE_DFM:return "NFM";
      case MODE_CW:return "CW";
      case MODE_DL:return "DIGL";
      case MODE_DU:return "DIGU";
      default:return NULL;
   }
}
static void received(rr_transport_t *socket,enum rr_transport_event ev,
                     rr_transport_channel_t *channel,const uint8_t *data,
                     size_t length,void *context) {
   (void)socket;(void)channel;
   tci_backend_t *t=context;
   if(ev==RR_TRANSPORT_EVENT_OPEN) {
      t->open=true;t->closing=false;t->tx_granted=false;
      t->iq_center_hz=0;t->iq_last_spectrum_us=0;
      t->iq_started=false;t->audio_started=false;
      g_atomic_int_set(&t->tx_ready,0);
      tci_tx_clear(t);
      /* The reference TCI implementations support 48 kHz, not 16 kHz.
       * Request mono S16 explicitly; float32 mono is also accepted if
       * the peer retains its default audio format. The graph's own FIR
       * converts to the 16 kHz RX bus without a hidden media route. */
      const char *rate="audio_samplerate:48000;";
      char channels[48];
      g_snprintf(channels,sizeof(channels),"audio_stream_channels:%u;",
                 t->audio_channels);
      const char *format="audio_stream_sample_type:int16;";
      /* A connected CAT socket is not an RX media subscription.
       * Graph-demand workers issue AUDIO_START only when actually wired. */
      rr_transport_send_message(socket,rate,strlen(rate));
      rr_transport_send_message(socket,channels,strlen(channels));
      rr_transport_send_message(socket,format,strlen(format));
      return;
   }
   if(ev==RR_TRANSPORT_EVENT_ERROR) {
      g_snprintf(t->last_error,sizeof(t->last_error),"%.*s",
                 (int)MIN(length,sizeof(t->last_error)-1u),
                 data?(const char*)data:"");
      t->open=false;t->ptt_known=false;t->ptt=false;
      t->iq_started=false;t->audio_started=false;
      t->tx_granted=false;
      g_atomic_int_set(&t->tx_ready,0);
      tci_tx_clear(t);
      memset(t->known,0,sizeof(t->known));
      return;
   }
   if(ev==RR_TRANSPORT_EVENT_CLOSE) {
      t->open=false;t->closing=true;t->ptt_known=false;t->ptt=false;
      t->iq_started=false;
      t->tx_granted=false;
      tci_tx_clear(t);
      memset(t->known,0,sizeof(t->known));
      return;
   }
   if(ev==RR_TRANSPORT_EVENT_BINARY_MESSAGE) {
      rr_tci_stream_t stream;
      if(rr_tci_stream_parse(data,length,&stream) &&
         stream.receiver==t->receiver) {
         if(stream.type==RR_TCI_TX_CHRONO) {
            tci_tx_on_chrono(t,&stream);
         } else if(stream.type==RR_TCI_IQ_STREAM) {
            /* TCI length is a count of scalar I and Q samples.
             * Counters show complex frames, never double the rate. */
            if(stream.channels==2u && !(stream.payload_samples&1u)) {
               t->iq_samples+=stream.payload_samples/2u;
               const gint64 now=g_get_monotonic_time();
               /* The core context owns the actual FFT and network event.
                * A 10 Hz ceiling keeps all downstream allocations bounded
                * independently of the source IQ sample clock. */
               if(t->iq_center_hz &&
                  (!t->iq_last_spectrum_us ||
                   now-t->iq_last_spectrum_us>=
                       (gint64)(1000000u/t->waterfall_fps))) {
                  t->iq_last_spectrum_us=now;
                  rrserver_media_tci_iq_frame(t->rig_uuid,
                       t->iq_center_hz,data,length);
               }
            }
         } else if(stream.type==RR_TCI_RX_AUDIO_STREAM) {
            t->rx_audio_frames+=stream.channels?
               stream.payload_samples/stream.channels:0u;
            /* Mono float or int16 is converted by the existing graph
             * engine, never by a second bespoke TCI mixer. Other stream
             * formats are counted but not silently interpreted as PCM. */
            if(t->owner && (stream.channels==1u || stream.channels==2u) &&
               stream.payload_samples)
               rrserver_media_rx_pcm_tci(t->owner,stream.payload,
                  stream.payload_size,stream.sample_rate,stream.format,
                  stream.channels);
         }
      }
      return;
   }
   if(ev!=RR_TRANSPORT_EVENT_MESSAGE || !data || length>RR_TCI_MAX_TEXT)
      return;
   size_t start=0;
   while(start<length) {
      const uint8_t *end=memchr(data+start,';',length-start);
      if(!end)break;
      size_t n=(size_t)(end-data)+1u-start;
      rr_tci_command_t cmd;
      rr_tci_request_t req;
      if(rr_tci_command_parse((const char*)data+start,n,&cmd)) {
         rr_tci_operation_t op=rr_tci_request_decode(&cmd,&req);
         if(req.receiver==t->receiver) {
            if(op==RR_TCI_SET_DDS && req.frequency_hz)
               t->iq_center_hz=req.frequency_hz;
            if(op==RR_TCI_SET_VFO && req.channel<MAX_VFOS) {
               t->state[req.channel].freq=(long)req.frequency_hz;
               t->state[req.channel].id=(rr_vfo_t)req.channel;
               t->known[req.channel]=true;
            } else if(op==RR_TCI_SET_MODE && req.receiver<8) {
               rr_mode_t mode=decode_mode(req.modulation);
               if(mode!=MODE_NONE) {
                  for(unsigned k=0;k<MAX_VFOS;k++)
                     t->state[k].mode=mode;
               }
            } else if(op==RR_TCI_REQUEST_TRX) {
               t->ptt=req.transmit;t->ptt_known=true;
               ++t->ptt_echo_count;
               /* Remote watchdogs and other operators may unkey without
                * our local PTT callback. Revoke the audio grant immediately;
                * a later spontaneous remote ON cannot restore it. */
               if(!req.transmit) {
                  t->tx_granted=false;
                  g_atomic_int_set(&t->tx_ready,0);
                  tci_tx_clear(t);
               }
            }
         }
      }
      start+=(size_t)n;
   }
}
/* Keep the insecure-remote exception scoped to WebSocket transport.
 * A configured override must not turn arbitrary URI schemes into a backend.
 * Refuse credentials embedded in URLs; TCI endpoint authentication is not
 * equivalent to the rig's existing authorization policy. */
static bool tci_endpoint_valid(const char *url,bool allow_remote_ws) {
   if(!url || !*url || strlen(url)>1024u)return false;
   GError *error=NULL;
   GUri *uri=g_uri_parse(url,G_URI_FLAGS_NONE,&error);
   g_clear_error(&error);
   if(!uri)return false;
   const char *scheme=g_uri_get_scheme(uri);
   const char *host=g_uri_get_host(uri);
   const char *path=g_uri_get_path(uri);
   int port=g_uri_get_port(uri);
   const bool secure=scheme && !g_ascii_strcasecmp(scheme,"wss");
   const bool plaintext=scheme && !g_ascii_strcasecmp(scheme,"ws");
   bool local=host && !g_ascii_strcasecmp(host,"localhost");
   GInetAddress *ip=host?g_inet_address_new_from_string(host):NULL;
   if(ip) {
      local=g_inet_address_get_is_loopback(ip);
      g_object_unref(ip);
   }
   const bool valid=(secure || plaintext) && host && *host &&
      port>0 && port<=65535 &&
      !g_uri_get_userinfo(uri) && !g_uri_get_query(uri) &&
      !g_uri_get_fragment(uri) &&
      (!path || (!strchr(path,'\r') && !strchr(path,'\n'))) &&
      (!plaintext || local || allow_remote_ws);
   g_uri_unref(uri);
   return valid;
}
static bool create(rr_backend_t *b) {
   tci_backend_t *t=g_new0(tci_backend_t,1);
   if(!t)return true;
   const char *url=rr_backend_config_get(b,"tci.url");
   const char *pin=rr_backend_config_get(b,"tci.pin-sha256");
   const char *ca=rr_backend_config_get(b,"tci.ca-file");
   int receiver=rr_backend_config_get_int(b,"tci.receiver",0);
   int audio_channels=rr_backend_config_get_int(b,"tci.audio-channels",1);
   int iq_rate=rr_backend_config_get_int(b,"tci.iq-rate",48000);
   int waterfall_fps=rr_backend_config_get_int(b,"tci.waterfall-fps",5);
   if(receiver<0 || receiver>7 ||
      (audio_channels!=1 && audio_channels!=2) ||
      (iq_rate!=48000 && iq_rate!=96000 &&
       iq_rate!=192000 && iq_rate!=384000) ||
      waterfall_fps<1 || waterfall_fps>20 ||
      !tci_endpoint_valid(url,rr_backend_config_get_bool(
         b,"tci.allow-insecure-remote",true))) {
      rr_backend_log(b,LOG_WARN,"backend.tci",
         "TCI needs a valid ws:// or wss:// URL (plaintext remote WS can be disabled in backend properties)");
      g_free(t);
      return true;
   }
   t->url=g_strdup(url);
   t->pin=g_strdup(pin?pin:"");
   t->ca_file=g_strdup(ca?ca:"");
   t->receiver=(guint)receiver;
   t->audio_channels=(guint)audio_channels;
   t->iq_rate=(guint)iq_rate;
   t->waterfall_fps=(guint)waterfall_fps;
   t->iq_enabled=rr_backend_config_get_bool(b,"tci.iq-enabled",true);
   t->audio_enabled=rr_backend_config_get_bool(b,"tci.audio-enabled",true);
   t->tx_enabled=rr_backend_config_get_bool(b,"tci.tx-enabled",true);
   t->tx_resample_enabled=rr_backend_config_get_bool(b,"tci.tx-resample",true);
   t->owner=b->owner;
   const char *uuid=rr_server_rig_id(b->owner);
   if(!uuid || strlen(uuid)>=sizeof(t->rig_uuid)) {
      g_free(t->url);g_free(t->pin);g_free(t->ca_file);g_free(t);
      return true;
   }
   g_strlcpy(t->rig_uuid,uuid,sizeof(t->rig_uuid));
   if(!t->url || !t->pin || !t->ca_file) {
      g_free(t->url);g_free(t->pin);g_free(t->ca_file);g_free(t);
      return true;
   }
   g_mutex_lock(&tci_tx_lock);
   if(!tci_tx_peers)
      tci_tx_peers=g_hash_table_new(g_str_hash,g_str_equal);
   const bool duplicate=g_hash_table_contains(tci_tx_peers,t->rig_uuid);
   if(!duplicate)g_hash_table_insert(tci_tx_peers,t->rig_uuid,t);
   g_mutex_unlock(&tci_tx_lock);
   if(duplicate) {
      g_free(t->url);g_free(t->pin);g_free(t->ca_file);g_free(t);
      return true;
   }
   rr_backend_instance_set_data(b,t);
   return false;
}
/* IQ OUT is a native complex sample source, independent of TCI's
 * separately negotiated RX_AUDIO_STREAM. Any explicitly connected IQ
 * consumer can request IQ; waterfall and demodulators are downstream
 * processors and never silently convert IQ into speaker PCM. */
static void tci_iq_subscription(rr_backend_t *b,tci_backend_t *t) {
   if(!t->open || !t->socket)return;
   const bool demand=t->iq_enabled &&
      rrserver_audio_routing_tci_iq_connected(t->rig_uuid);
   if(demand==t->iq_started)return;
   char command[64];
   if(demand) {
      g_snprintf(command,sizeof(command),"iq_samplerate:%u;",t->iq_rate);
      if(rr_transport_send_message(t->socket,command,strlen(command))!=
          RR_TRANSPORT_OK)return;
   }
   g_snprintf(command,sizeof(command),demand?"iq_start:%u;":"iq_stop:%u;",
              t->receiver);
   if(rr_transport_send_message(t->socket,command,strlen(command))==
       RR_TRANSPORT_OK)t->iq_started=demand;
}
/* Independent remote RX audio subscription. Unlike CAT state queries,
 * 48 kHz PCM can consume appreciable upstream bandwidth on LTE links.
 * Persist the graph cable while the network is idle; do not subscribe
 * until at least one explicitly patched RX L/R lane can consume it. */
static void tci_audio_subscription(rr_backend_t *b,tci_backend_t *t) {
   if(!t->open || !t->socket)return;
   const bool demand=t->audio_enabled &&
      (rrserver_audio_routing_tci_rx_channel(t->rig_uuid,0) ||
       rrserver_audio_routing_tci_rx_channel(t->rig_uuid,1));
   if(demand==t->audio_started)return;
   char command[48];
   g_snprintf(command,sizeof(command),demand?"audio_start:%u;":
                                          "audio_stop:%u;",t->receiver);
   if(rr_transport_send_message(t->socket,command,strlen(command))==
       RR_TRANSPORT_OK)t->audio_started=demand;
}
static void idle(rr_backend_t *b) {
   tci_backend_t *t=tci(b);
   if(!t)return;
   if(t->socket) {
      (void)rr_transport_poll(t->socket,0);
      if(t->open) {
         tci_audio_subscription(b,t);
         tci_iq_subscription(b,t);
      }
      if(t->closing || rr_transport_state(t->socket)==RR_TRANSPORT_CLOSED) {
         if(rr_transport_state(t->socket)==RR_TRANSPORT_CLOSED) {
            rr_transport_wss_release(t->socket);
            t->socket=NULL;t->closing=false;
            t->retry_at=g_get_monotonic_time()+3*G_USEC_PER_SEC;
         }
      }
      return;
   }
   if(g_get_monotonic_time()<t->retry_at)return;
   t->retry_at=g_get_monotonic_time()+3*G_USEC_PER_SEC;
   const rr_wss_client_options_secure_t opts={
      .user_agent="RustyRig TCI",
      .tls_peer_spki_sha256=t->pin[0]?t->pin:NULL,
      .ca_file=t->ca_file[0]?t->ca_file:NULL
   };
   t->socket=rr_transport_wss_connect_secure(t->url,&opts,received,t);
   if(!t->socket)
      rr_backend_log(b,LOG_WARN,"backend.tci",
         "%s: failed connecting to TCI endpoint",rr_backend_instance_alias(b));
}
static bool send_text(rr_backend_t *b,const char *command) {
   tci_backend_t *t=tci(b);
   if(!t || !t->socket || !t->open || !command)return false;
   return rr_transport_send_message(t->socket,command,strlen(command))==
      RR_TRANSPORT_OK;
}
static bool vfo_index(rr_server_vfo_t *v,rr_vfo_t *index) {
   return v && rr_server_vfo_native_index(v,index) &&
      (*index==VFO_A || *index==VFO_B);
}
static rr_vfo_data_t *poll_state(rr_backend_t *b,rr_server_vfo_t *v) {
   tci_backend_t *t=tci(b);
   rr_vfo_t index=VFO_NONE;
   if(!t || !vfo_index(v,&index))return NULL;
   idle(b);
   if(!t->open || !t->known[index])return NULL;
   rr_vfo_data_t *result=malloc(sizeof(*result));
   if(result)*result=t->state[index];
   return result;
}
static bool vfo_supported(rr_backend_t *b,rr_server_vfo_t *v) {
   rr_vfo_t index=VFO_NONE;
   return tci(b) && vfo_index(v,&index);
}
static bool freq_set(rr_backend_t *b,rr_server_vfo_t *v,int hz) {
   rr_vfo_t index=VFO_NONE;char msg[80];
   tci_backend_t *t=tci(b);
   if(!t || !vfo_index(v,&index) || hz<=0)return true;
   g_snprintf(msg,sizeof(msg),"vfo:%u,%u,%d;",t->receiver,
              index==VFO_B?1u:0u,hz);
   return !send_text(b,msg);
}
static float freq_get(rr_backend_t *b,rr_server_vfo_t *v) {
   rr_vfo_t index=VFO_NONE;tci_backend_t *t=tci(b);
   return t && vfo_index(v,&index) && t->known[index]?
      (float)t->state[index].freq:0.f;
}
static bool mode_set(rr_backend_t *b,rr_server_vfo_t *v,rr_mode_t mode) {
   rr_vfo_t index=VFO_NONE;tci_backend_t *t=tci(b);
   const char *name=encode_mode(mode);char msg[80];
   if(!t || !vfo_index(v,&index) || !name)return true;
   g_snprintf(msg,sizeof(msg),"modulation:%u,%s;",t->receiver,name);
   return !send_text(b,msg);
}
static rr_mode_t mode_get(rr_backend_t *b,rr_server_vfo_t *v) {
   rr_vfo_t index=VFO_NONE;tci_backend_t *t=tci(b);
   return t && vfo_index(v,&index) && t->known[index]?
      t->state[index].mode:MODE_NONE;
}
static bool ptt_set(rr_backend_t *b,rr_server_vfo_t *v,bool on) {
   rr_vfo_t index=VFO_NONE;tci_backend_t *t=tci(b);
   char msg[80];
   if(!t || !vfo_index(v,&index) || !t->open ||
      (on && !rr_backend_config_get_bool(b,"tci.tx-enabled",true)))return true;
   /* Fail-closed. A command transport is not an RF TX grant. The server's
    * ordinary PTT manager must authorize before invoking this callback. */
   g_snprintf(msg,sizeof(msg),on?"trx:%u,true,tci;":"trx:%u,false;",
              t->receiver);
   const guint64 before=t->ptt_echo_count;
   /* Fresh authorization is required for every PTT transition.
    * In particular a timed-out ON request never inherits a prior echo. */
   t->tx_granted=false;
   g_atomic_int_set(&t->tx_ready,0);
   tci_tx_clear(t);
   if(!send_text(b,msg))return true;
   /* The remote echo is authoritative; don't report a successful keying
    * request merely because the WebSocket accepted a write. */
   const gint64 until=g_get_monotonic_time()+1000000;
   while(g_get_monotonic_time()<until && t->open) {
      (void)rr_transport_poll(t->socket,10);
      if(t->ptt_known && t->ptt_echo_count!=before &&
         t->ptt==on) {
         if(on) {
            t->tx_granted=true;
            g_atomic_int_set(&t->tx_ready,1);
         }
         return false;
      }
   }
   return true;
}
static bool ptt_get(rr_backend_t *b,rr_server_vfo_t *v) {
   rr_vfo_t index=VFO_NONE;tci_backend_t *t=tci(b);
   return t && vfo_index(v,&index) && t->open &&
      t->ptt_known && t->ptt;
}
static void destroy(rr_backend_t *b) {
   tci_backend_t *t=tci(b);
   if(!t)return;
   t->tx_granted=false;
   g_atomic_int_set(&t->tx_ready,0);
   tci_tx_clear(t);
   rr_pcm_resampler_free(t->tx_resampler);
   g_mutex_lock(&tci_tx_lock);
   if(tci_tx_peers)g_hash_table_remove(tci_tx_peers,t->rig_uuid);
   while(!g_queue_is_empty(&t->tx_queue))
      g_free(g_queue_pop_head(&t->tx_queue));
   g_mutex_unlock(&tci_tx_lock);
   if(t->socket) {
      rr_transport_close(t->socket);
      for(unsigned i=0;i<100 &&
          rr_transport_state(t->socket)!=RR_TRANSPORT_CLOSED;i++)
         (void)rr_transport_poll(t->socket,10);
      if(rr_transport_state(t->socket)==RR_TRANSPORT_CLOSED)
         rr_transport_wss_release(t->socket);
   }
   g_free(t->url);g_free(t->pin);g_free(t->ca_file);g_free(t);
   rr_backend_instance_set_data(b,NULL);
}
static const rr_backend_funcs_t api={
   .create=create,.destroy=destroy,.idle=idle,
   .poll_state=poll_state,.vfo_supported=vfo_supported,
   .freq_set=freq_set,.freq_get=freq_get,
   .mode_set=mode_set,.mode_get=mode_get,
   .ptt_set=ptt_set,.ptt_get=ptt_get
};
static const rr_backend_type_t type={
   .name="tci",.description="TCI WebSocket rig (ExpertSDR compatible)",
   .uses_property_state=true,.api=&api
};
void rr_backend_tci_register(void) {
   rr_backend_type_register(&type);
}
