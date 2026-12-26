/* SPDX-License-Identifier: GPL-2.0-only */
/* Per-rig TCI listening role. This is a status-only transport until the
 * authenticated per-peer control broker and graph PCM/IQ pins are present.
 * Never invoke a rig backend or PTT operation from an unauthenticated
 * WebSocket, even when the listener is explicitly configured. */
#include <rrserver/tci.listener.h>
#include <rrserver/cfg.rig.h>
#include <rrserver/rig.registry.h>
#include <rrserver/rig.properties.h>
#include <rrserver/globalstate.h>
#include <librustyrig/tci.session.h>
#include <librustyaxe/core.h>
#include <gio/gio.h>
#include <stdio.h>
#include <string.h>

extern struct GlobalState rig;
#define TCI_MAX_LISTENERS 32u
typedef struct {
   GSocketService *service;
   GTlsCertificate *certificate;
   GSocketConnection *client;
   char alias[64], greeting[512];
   unsigned port;
   bool tls,stopping;
   unsigned sessions;
} tci_listener_t;
static tci_listener_t *listeners[TCI_MAX_LISTENERS];
static unsigned count;

typedef struct {
   GSocketConnection *conn;
   GTlsCertificate *certificate;
   tci_listener_t *listener;
   char greeting[512];
} tci_session_t;
static gboolean session_ended(gpointer data) {
   tci_session_t *session=data;
   tci_listener_t *owner=session->listener;
   if(owner->client==session->conn) {
      g_object_unref(owner->client);owner->client=NULL;
   }
   g_object_unref(session->conn);
   g_free(session);
   if(owner->sessions)owner->sessions--;
   if(owner->stopping && !owner->sessions)g_free(owner);
   return G_SOURCE_REMOVE;
}
static bool read_exact(GInputStream *stream,void *out,size_t len) {
   size_t n=0;
   return g_input_stream_read_all(stream,out,len,&n,NULL,NULL) && n==len;
}
static bool write_exact(GOutputStream *stream,const void *p,size_t len) {
   size_t n=0;
   return g_output_stream_write_all(stream,p,len,&n,NULL,NULL) && n==len;
}
static bool frame(GOutputStream *out,unsigned opcode,const char *payload) {
   const size_t size=strlen(payload);
   if(size>65535u)return false;
   uint8_t h[4]={(uint8_t)(0x80u|opcode),
        (uint8_t)(size<126u?size:126u),0,0};
   size_t head=2;
   if(size>=126u) {
      h[2]=(uint8_t)(size>>8);h[3]=(uint8_t)size;head=4;
   }
   return write_exact(out,h,head) && write_exact(out,payload,size);
}
/* Header names and Upgrade/Connection tokens are case-insensitive in HTTP.
 * Match a real header field rather than an arbitrary substring. */
static bool ws_header_value(const char *request,const char *name,
                            const char **value,size_t *length) {
   const char *line=strstr(request,"\r\n");
   if(!line)return false;
   line+=2;
   const size_t name_len=strlen(name);
   while(*line && strncmp(line,"\r\n",2)) {
      const char *end=strstr(line,"\r\n");
      if(!end)return false;
      const char *colon=memchr(line,':',(size_t)(end-line));
      if(colon && (size_t)(colon-line)==name_len &&
         !g_ascii_strncasecmp(line,name,name_len)) {
         const char *start=colon+1;
         while(start<end && (*start==' ' || *start=='\t'))start++;
         while(end>start && (end[-1]==' ' || end[-1]=='\t'))end--;
         *value=start;*length=(size_t)(end-start);
         return true;
      }
      line=end+2;
   }
   return false;
}
static bool ws_header_token(const char *request,const char *header,
                            const char *token) {
   const char *value=NULL;
   size_t len=0;
   if(!ws_header_value(request,header,&value,&len))return false;
   const size_t toklen=strlen(token);
   const char *end=value+len;
   while(value<end) {
      while(value<end && (*value==',' || *value==' ' || *value=='\t'))
         value++;
      const char *next=memchr(value,',',(size_t)(end-value));
      if(!next)next=end;
      const char *last=next;
      while(last>value && (last[-1]==' ' || last[-1]=='\t'))last--;
      if((size_t)(last-value)==toklen &&
         !g_ascii_strncasecmp(value,token,toklen))return true;
      value=next<end?next+1:end;
   }
   return false;
}
static bool handshake(GInputStream *in,GOutputStream *out) {
   char request[4097]={0};
   size_t i=0;
   for(;i<4096u;i++) {
      if(!read_exact(in,request+i,1))return false;
      if(i>=3u && !memcmp(request+i-3,"\r\n\r\n",4))break;
   }
   if(i==4096u || strncmp(request,"GET /",5) ||
      !ws_header_token(request,"Upgrade","websocket") ||
      !ws_header_token(request,"Connection","Upgrade"))return false;
   const char *key=NULL;
   size_t key_len=0;
   if(!ws_header_value(request,"Sec-WebSocket-Key",&key,&key_len) ||
      key_len!=24u)return false;
   const char *end=key+key_len;
   char input[96];
   g_snprintf(input,sizeof(input),"%.*s258EAFA5-E914-47DA-95CA-C5AB0DC85B11",
              (int)(end-key),key);
   GChecksum *hash=g_checksum_new(G_CHECKSUM_SHA1);
   if(!hash)return false;
   g_checksum_update(hash,(const guchar*)input,strlen(input));
   uint8_t digest[20];
   gsize digest_length=sizeof(digest);
   g_checksum_get_digest(hash,digest,&digest_length);
   g_checksum_free(hash);
   char *accept=g_base64_encode(digest,digest_length);
   char response[256];
   const int n=g_snprintf(response,sizeof(response),
      "HTTP/1.1 101 Switching Protocols\r\n"
      "Upgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Accept: %s\r\n\r\n",accept);
   g_free(accept);
   return n>0 && (size_t)n<sizeof(response) &&
      write_exact(out,response,(size_t)n);
}
static gpointer serve(gpointer data) {
   tci_session_t *session=data;
   GIOStream *stream=G_IO_STREAM(session->conn);
   GTlsServerConnection *tls=NULL;
   GSocket *sock=g_socket_connection_get_socket(session->conn);
   g_socket_set_timeout(sock,10);
   if(session->certificate) {
      GError *error=NULL;
      tls=G_TLS_SERVER_CONNECTION(g_tls_server_connection_new(stream,
          session->certificate,&error));
      g_object_unref(session->certificate);
      g_clear_error(&error);
      if(!tls || !g_tls_connection_handshake(G_TLS_CONNECTION(tls),
                                            NULL,&error)) {
         g_clear_error(&error);
         if(tls)g_object_unref(tls);
         g_io_stream_close(stream,NULL,NULL);
         g_main_context_invoke(NULL,session_ended,session);
         return NULL;
      }
      stream=G_IO_STREAM(tls);
   }
   GInputStream *in=g_io_stream_get_input_stream(stream);
   GOutputStream *out=g_io_stream_get_output_stream(stream);
   if(handshake(in,out)) {
      frame(out,1,session->greeting);
      for(;;) {
         uint8_t h[2];
         if(!read_exact(in,h,2))break;
         unsigned opcode=h[0]&15u;
         size_t size=h[1]&127u;
         if(!(h[0]&0x80u) || !(h[1]&0x80u))break;
         if(size==126u) {
            uint8_t ex[2];if(!read_exact(in,ex,2))break;
            size=((size_t)ex[0]<<8)|ex[1];
         } else if(size==127u)break;
         if(size>RR_TCI_MAX_TEXT)break;
         uint8_t mask[4];
         if(!read_exact(in,mask,4))break;
         char *payload=g_malloc(size+1u);
         if(!payload)break;
         bool ok=read_exact(in,payload,size);
         for(size_t i=0;ok && i<size;i++)payload[i]^=mask[i%4u];
         payload[size]=0;
         if(ok && opcode==1u) {
            size_t begin=0;
            while(begin<size) {
               char *end=memchr(payload+begin,';',size-begin);
               if(!end)break;
               size_t n=(size_t)(end-(payload+begin))+1u;
               rr_tci_command_t command;
               rr_tci_request_t request={0};
               if(rr_tci_command_parse(payload+begin,n,&command)) {
                  rr_tci_operation_t action=
                     rr_tci_request_decode(&command,&request);
                  /* Snapshot queries are safe; unauthenticated control
                   * never reaches rig backend, graph or PTT broker. */
                  if(action==RR_TCI_NOOP) {
                     if(!frame(out,1,session->greeting)){ok=false;break;}
                  } else if(action==RR_TCI_REQUEST_TRX) {
                     if(!frame(out,1,"trx:0,false;")){ok=false;break;}
                  }
               }
               begin+=n;
            }
         }
         if(ok && opcode==9u) {
            /* Reply to ping without treating it as CAT control. */
            uint8_t head[2]={0x8au,(uint8_t)size};
            ok=size<=125u && write_exact(out,head,2) &&
               write_exact(out,payload,size);
         }
         g_free(payload);
         if(!ok || opcode==8u)break;
      }
   }
   g_io_stream_close(stream,NULL,NULL);
   if(tls)g_object_unref(tls);
   g_main_context_invoke(NULL,session_ended,session);
   return NULL;
}
static gboolean tci_listener_accept(GSocketService *svc,GSocketConnection *conn,
                       GObject *source,gpointer data) {
   (void)svc;(void)source;
   tci_listener_t *owner=data;
   if(owner->stopping || owner->client)return FALSE;
   tci_session_t *session=g_new0(tci_session_t,1);
   session->listener=owner;
   session->conn=g_object_ref(conn);
   session->certificate=owner->certificate?
      g_object_ref(owner->certificate):NULL;
   g_strlcpy(session->greeting,owner->greeting,sizeof(session->greeting));
   owner->client=g_object_ref(conn);
   owner->sessions++;
   GThread *worker=g_thread_new("rr-tci-listener",serve,session);
   g_thread_unref(worker);
   return TRUE;
}
static bool add_rig_listener(rr_server_rig_t *radio,void *unused) {
   (void)unused;
   if(count>=TCI_MAX_LISTENERS)return true;
   const char *alias=rr_rig_registry_alias(rig.rigs,radio);
   const char *url=alias?rr_rig_config_get(alias,"tci.listen.url"):NULL;
   if(!url || !*url)return false;
   GError *error=NULL;
   GUri *uri=g_uri_parse(url,G_URI_FLAGS_NONE,&error);
   g_clear_error(&error);
   if(!uri)return true;
   const char *scheme=g_uri_get_scheme(uri),*hostname=g_uri_get_host(uri);
   const int port=g_uri_get_port(uri);
   GInetAddress *ip=hostname?g_inet_address_new_from_string(hostname):NULL;
   /* localhost is the normal advertised form of a loopback TCI URL. */
   if(!ip && hostname && !g_ascii_strcasecmp(hostname,"localhost"))
      ip=g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
   bool tls=scheme && !g_ascii_strcasecmp(scheme,"wss");
   const bool valid=ip &&
      scheme && (tls || !g_ascii_strcasecmp(scheme,"ws")) &&
      port>=1024 && port<=65535 &&
      !g_uri_get_userinfo(uri) && !g_uri_get_query(uri) &&
      !g_uri_get_fragment(uri) &&
      (!g_uri_get_path(uri) || !*g_uri_get_path(uri) ||
       !strcmp(g_uri_get_path(uri),"/"));
   if(!valid) {
      Log(LOG_WARN,"tci.listener",
          "%s: invalid TCI listener URL; listener disabled",
          alias?alias:"(unknown)");
      if(ip)g_object_unref(ip);
      g_uri_unref(uri);
      return true;
   }
   GTlsCertificate *certificate=NULL;
   if(tls) {
      const char *cert=rr_rig_config_get(alias,"tci.listen.cert-file");
      const char *key=rr_rig_config_get(alias,"tci.listen.key-file");
      if(cert && key)
         certificate=g_tls_certificate_new_from_files(cert,key,&error);
      if(!certificate) {
         Log(LOG_WARN,"tci.listener","%s: missing/invalid TLS certificate/key",alias);
         g_clear_error(&error);
         g_object_unref(ip);g_uri_unref(uri);
         return true;
      }
   }
   GSocketService *service=g_socket_service_new();
   GSocketAddress *addr=g_inet_socket_address_new(ip,(guint16)port);
   bool ok=g_socket_listener_add_address(G_SOCKET_LISTENER(service),addr,
          G_SOCKET_TYPE_STREAM,G_SOCKET_PROTOCOL_TCP,NULL,NULL,&error);
   g_object_unref(addr);g_object_unref(ip);g_uri_unref(uri);
   if(!ok) {
      Log(LOG_WARN,"tci.listener","%s: TCI port unavailable: %s",
          alias,error?error->message:"unknown");
      g_clear_error(&error);
      if(certificate)g_object_unref(certificate);
      g_object_unref(service);
      return true;
   }
   tci_listener_t *owner=g_new0(tci_listener_t,1);
   owner->service=service;owner->certificate=certificate;
   owner->port=(unsigned)port;owner->tls=tls;
   g_strlcpy(owner->alias,alias,sizeof(owner->alias));
   rr_server_vfo_t *vfo=rr_server_vfo_find_alias(radio,"A");
   rr_property_snapshot_t freq={0},mode={0};
   uint64_t hz=0;
   char modulation[40]="USB";
   if(vfo && rr_vfo_property_read(vfo,RR_PROP_VFO_FREQUENCY,&freq) &&
      freq.available && freq.observed)
      hz=freq.value_type==VAL_LONG?(uint64_t)freq.value.l:0;
   if(vfo && rr_vfo_property_read(vfo,RR_PROP_VFO_MODE,&mode) &&
      mode.available && mode.observed && mode.value_type==VAL_STR &&
      mode.value.s && strlen(mode.value.s)<sizeof(modulation))
      g_strlcpy(modulation,mode.value.s,sizeof(modulation));
   g_snprintf(owner->greeting,sizeof(owner->greeting),
      "protocol:ExpertSDR3,1.9;device:RustyRig-%s;vfo:0,0,%llu;"
      "modulation:0,%s;trx:0,false;",alias,
      (unsigned long long)hz,modulation);
   g_signal_connect(service,"incoming",G_CALLBACK(tci_listener_accept),owner);
   g_socket_service_start(service);
   listeners[count++]=owner;
   Log(LOG_INFO,"tci.listener","TCI %s listener enabled on configured interface port %u for rig %s (read-only until peer authentication; do not expose to WAN)",
       tls?"WSS":"WS",owner->port,alias);
   return false;
}
bool rrserver_tci_listeners_init(void) {
   if(!rig.rigs)return false;
   return !rr_rig_registry_foreach(rig.rigs,add_rig_listener,NULL);
}
void rrserver_tci_listeners_shutdown(void) {
   for(unsigned i=0;i<count;i++) {
      tci_listener_t *owner=listeners[i];
      owner->stopping=true;
      g_socket_service_stop(owner->service);
      g_socket_listener_close(G_SOCKET_LISTENER(owner->service));
      if(owner->client)g_io_stream_close(G_IO_STREAM(owner->client),NULL,NULL);
      g_object_unref(owner->service);owner->service=NULL;
      if(owner->certificate) {
         g_object_unref(owner->certificate);
         owner->certificate=NULL;
      }
      listeners[i]=NULL;
      if(!owner->sessions)g_free(owner);
      /* Remaining owner is freed by the last WebSocket worker's
       * completion on the GLib main context. */
   }
   count=0;
}
bool rrserver_tci_listeners_reload(void) {
   rrserver_tci_listeners_shutdown();
   return rrserver_tci_listeners_init();
}
