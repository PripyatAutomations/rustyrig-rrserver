/* SPDX-License-Identifier: GPL-2.0-only */
#include "rpc.pending.h"
#include <librustyrig/rpc.message.h>
#include <glib.h>
#include <string.h>
typedef struct {
   char correlation[37],peer[37];
   uint64_t expires;
} rpc_slot;
static rpc_slot slots[RR_SERVER_RPC_MAX_PENDING];
static size_t used;
bool rrserver_rpc_pending_add(const char *id,const char *peer,uint64_t expires) {
   if(!id || !peer || !g_uuid_string_is_valid(id) ||
      !g_uuid_string_is_valid(peer) || !expires || used>=RR_SERVER_RPC_MAX_PENDING)
      return false;
   for(size_t i=0;i<used;i++)
      if(!g_ascii_strcasecmp(slots[i].correlation,id))return false;
   rpc_slot *s=&slots[used++];
   g_strlcpy(s->correlation,id,sizeof(s->correlation));
   g_strlcpy(s->peer,peer,sizeof(s->peer));
   s->expires=expires;
   return true;
}
bool rrserver_rpc_pending_remove(const char *id) {
   if(!id)return false;
   for(size_t i=0;i<used;i++) {
      if(g_ascii_strcasecmp(slots[i].correlation,id))continue;
      slots[i]=slots[--used];memset(&slots[used],0,sizeof(slots[used]));
      return true;
   }
   return false;
}
bool rrserver_rpc_pending_accept(const char *origin,const char *wire,
                                 size_t length,uint64_t now) {
   if(!origin || !wire || !g_uuid_string_is_valid(origin))return false;
   rr_rpc_message_t *m=g_new0(rr_rpc_message_t,1);
   if(!m)return false;
   bool valid=rr_rpc_message_decode(wire,length,m) && m->reply &&
              !rr_rpc_message_expired(m,now);
   if(valid) {
      valid=false;
      for(size_t i=0;i<used;i++) {
         if(g_ascii_strcasecmp(slots[i].correlation,m->correlation) ||
            g_ascii_strcasecmp(slots[i].peer,origin))continue;
         if(slots[i].expires!=m->expires_utc_ms || slots[i].expires<=now)
            break;
         valid=true;
         slots[i]=slots[--used];
         memset(&slots[used],0,sizeof(slots[used]));
         break;
      }
   }
   g_free(m);
   return valid;
}
size_t rrserver_rpc_pending_expire(uint64_t now,
                     rrserver_rpc_expired_fn cb,void *user) {
   size_t expired=0;
   for(size_t i=0;i<used;) {
      if(slots[i].expires>now) {i++;continue;}
      if(cb)cb(slots[i].correlation,slots[i].peer,user);
      slots[i]=slots[--used];memset(&slots[used],0,sizeof(slots[used]));
      expired++;
   }
   return expired;
}
typedef struct {
   char origin[37],correlation[37];
   uint64_t expires;
} rpc_seen;
static rpc_seen seen[RR_SERVER_RPC_MAX_REQUEST_SEEN];
static size_t seen_used;
bool rrserver_rpc_request_admit(const char *origin,const char *id,
                                uint64_t expires,uint64_t now) {
   if(!origin || !id || !g_uuid_string_is_valid(origin) ||
      !g_uuid_string_is_valid(id) || expires<=now ||
      expires-now>60000u)return false;
   /* Always reap expired entries before enforcing capacity. */
   for(size_t i=0;i<seen_used;) {
      if(seen[i].expires>now) {i++;continue;}
      seen[i]=seen[--seen_used];
      memset(&seen[seen_used],0,sizeof(seen[seen_used]));
   }
   for(size_t i=0;i<seen_used;i++)
      if(!g_ascii_strcasecmp(seen[i].origin,origin) &&
         !g_ascii_strcasecmp(seen[i].correlation,id))return false;
   if(seen_used>=RR_SERVER_RPC_MAX_REQUEST_SEEN)return false;
   rpc_seen *entry=&seen[seen_used++];
   g_strlcpy(entry->origin,origin,sizeof(entry->origin));
   g_strlcpy(entry->correlation,id,sizeof(entry->correlation));
   entry->expires=expires;
   return true;
}
size_t rrserver_rpc_pending_count(void) {return used;}
void rrserver_rpc_pending_clear(void) {
   memset(slots,0,sizeof(slots));used=0;
   memset(seen,0,sizeof(seen));seen_used=0;
}
