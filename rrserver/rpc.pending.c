/* SPDX-License-Identifier: GPL-2.0-only */
#include "rpc.pending.h"
#include <librustyrig/rpc.message.h>
#include <glib.h>
#include <string.h>
typedef struct {
   char correlation[37],peer[37],client_id[96];
   uint64_t expires;
   bool secure;
} rpc_slot;
static rpc_slot slots[RR_SERVER_RPC_MAX_PENDING];
static size_t used;
static rrserver_rpc_stats_t stats;
bool rrserver_rpc_pending_add_for_client_ex(const char *id,const char *peer,
   const char *client,uint64_t expires,bool secure) {
   if(client && (!*client || strlen(client)>=sizeof(slots[0].client_id))) {
      stats.outbound_rejected++;
      return false;
   }
   if(!id || !peer || !g_uuid_string_is_valid(id) ||
      !g_uuid_string_is_valid(peer) || !expires || used>=RR_SERVER_RPC_MAX_PENDING) {
      stats.outbound_rejected++;
      return false;
   }
   for(size_t i=0;i<used;i++)
      if(!g_ascii_strcasecmp(slots[i].correlation,id)) {
         stats.outbound_rejected++;
         return false;
      }
   rpc_slot *s=&slots[used++];
   g_strlcpy(s->correlation,id,sizeof(s->correlation));
   g_strlcpy(s->peer,peer,sizeof(s->peer));
   if(client)g_strlcpy(s->client_id,client,sizeof(s->client_id));
   s->expires=expires;
   s->secure=secure;
   stats.outbound_registered++;
   return true;
}
bool rrserver_rpc_pending_add_for_client(const char *id,const char *peer,
   const char *client,uint64_t expires) {
   return rrserver_rpc_pending_add_for_client_ex(id,peer,client,expires,false);
}
bool rrserver_rpc_pending_add(const char *id,const char *peer,uint64_t expires) {
   return rrserver_rpc_pending_add_for_client_ex(id,peer,NULL,expires,false);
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
bool rrserver_rpc_pending_mark_send_failed(const char *id) {
   if(!rrserver_rpc_pending_remove(id))return false;
   stats.outbound_send_failed++;
   return true;
}
bool rrserver_rpc_pending_accept_for_client_ex(const char *origin,
                                 const char *client,const char *wire,
                                 size_t length,uint64_t now,bool secure) {
   if(!origin || !wire || !g_uuid_string_is_valid(origin))return false;
   rr_rpc_message_t *m=g_new0(rr_rpc_message_t,1);
   if(!m)return false;
   bool valid=rr_rpc_message_decode(wire,length,m) && m->reply &&
              !rr_rpc_message_expired(m,now);
   if(valid) {
      valid=false;
      for(size_t i=0;i<used;i++) {
         if(g_ascii_strcasecmp(slots[i].correlation,m->correlation) ||
            g_ascii_strcasecmp(slots[i].peer,origin) ||
            strcmp(slots[i].client_id,client?client:"") ||
            slots[i].secure!=secure)continue;
         if(slots[i].expires!=m->expires_utc_ms || slots[i].expires<=now)
            break;
         valid=true;
         stats.outbound_completed++;
         slots[i]=slots[--used];
         memset(&slots[used],0,sizeof(slots[used]));
         break;
      }
   }
   g_free(m);
   if(!valid)stats.outbound_rejected++;
   return valid;
}
bool rrserver_rpc_pending_accept_for_client(const char *origin,
   const char *client,const char *wire,size_t length,uint64_t now) {
   return rrserver_rpc_pending_accept_for_client_ex(origin,client,wire,length,now,false);
}
bool rrserver_rpc_pending_accept(const char *origin,const char *wire,
                                 size_t length,uint64_t now) {
   return rrserver_rpc_pending_accept_for_client_ex(origin,NULL,wire,length,now,false);
}
/* Snapshot expired slots before notifying RustyScript listeners.
 * A callback may enqueue or cancel requests; it must not perturb this sweep
 * or cause newly queued already-expired requests to loop indefinitely. */
static size_t pending_detach_expired(uint64_t now,rpc_slot *removed) {
   size_t count=0;
   for(size_t i=0;i<used;) {
      if(slots[i].expires>now) {i++;continue;}
      removed[count++]=slots[i];
      slots[i]=slots[--used];
      memset(&slots[used],0,sizeof(slots[used]));
      stats.outbound_expired++;
   }
   return count;
}
size_t rrserver_rpc_pending_expire(uint64_t now,
                     rrserver_rpc_expired_fn cb,void *user) {
   if(!used)return 0;
   rpc_slot *removed=g_new(rpc_slot,used);
   size_t count=pending_detach_expired(now,removed);
   for(size_t i=0;cb && i<count;i++)
      cb(removed[i].correlation,removed[i].peer,user);
   g_free(removed);
   return count;
}
size_t rrserver_rpc_pending_expire_clients(uint64_t now,
                     rrserver_rpc_expired_client_fn cb,void *user) {
   if(!used)return 0;
   rpc_slot *removed=g_new(rpc_slot,used);
   size_t count=pending_detach_expired(now,removed);
   for(size_t i=0;cb && i<count;i++)
      cb(removed[i].correlation,removed[i].peer,removed[i].client_id,user);
   g_free(removed);
   return count;
}
typedef struct {
   char origin[37],correlation[37];
   uint64_t expires;
   bool secure,secure_known;
} rpc_seen;
static rpc_seen seen[RR_SERVER_RPC_MAX_REQUEST_SEEN];
static size_t seen_used;
bool rrserver_rpc_request_admit_ex(const char *origin,const char *id,
                                uint64_t expires,uint64_t now,bool *retry) {
   if(retry)*retry=false;
   if(!origin || !id || !g_uuid_string_is_valid(origin) ||
      !g_uuid_string_is_valid(id) || expires<=now ||
      expires-now>60000u) {
      stats.inbound_rejected++;
      return false;
   }
   /* Always reap expired entries before enforcing capacity. */
   for(size_t i=0;i<seen_used;) {
      if(seen[i].expires>now) {i++;continue;}
      seen[i]=seen[--seen_used];
      memset(&seen[seen_used],0,sizeof(seen[seen_used]));
   }
   for(size_t i=0;i<seen_used;i++)
      if(!g_ascii_strcasecmp(seen[i].origin,origin) &&
         !g_ascii_strcasecmp(seen[i].correlation,id)) {
         /* A retransmission must reach the service's bounded replay cache
          * to recover its original reply. That cache checks the complete
          * request wire and refuses changed payloads with the same UUID.
          * Never count retries as distinct accepted operations. */
         if(seen[i].expires!=expires) {
            stats.inbound_rejected++;
            return false;
         }
         if(retry)*retry=true;
         return true;
      }
   if(seen_used>=RR_SERVER_RPC_MAX_REQUEST_SEEN) {
      stats.inbound_rejected++;
      return false;
   }
   rpc_seen *entry=&seen[seen_used++];
   g_strlcpy(entry->origin,origin,sizeof(entry->origin));
   g_strlcpy(entry->correlation,id,sizeof(entry->correlation));
   entry->expires=expires;
   stats.inbound_accepted++;
   return true;
}
bool rrserver_rpc_request_mark_secure(const char *origin,
                                      const char *id,bool secure) {
   if(!origin || !id)return false;
   for(size_t i=0;i<seen_used;i++) {
      if(g_ascii_strcasecmp(seen[i].origin,origin) ||
         g_ascii_strcasecmp(seen[i].correlation,id))continue;
      if(seen[i].secure_known)return seen[i].secure==secure;
      seen[i].secure=secure;
      seen[i].secure_known=true;
      return true;
   }
   return false;
}
bool rrserver_rpc_request_security(const char *origin,
    const char *id,uint64_t now,bool *secure) {
   if(secure)*secure=false;
   if(!origin || !id || !secure)return false;
   for(size_t i=0;i<seen_used;i++) {
      if(!g_ascii_strcasecmp(seen[i].origin,origin) &&
         !g_ascii_strcasecmp(seen[i].correlation,id) &&
         seen[i].secure_known && seen[i].expires>now) {
         *secure=seen[i].secure;
         return true;
      }
   }
   return false;
}
bool rrserver_rpc_request_is_secure(const char *origin,const char *id) {
   if(!origin || !id)return false;
   for(size_t i=0;i<seen_used;i++)
      if(!g_ascii_strcasecmp(seen[i].origin,origin) &&
         !g_ascii_strcasecmp(seen[i].correlation,id) &&
         seen[i].secure_known)return seen[i].secure;
   return false;
}
bool rrserver_rpc_request_admit(const char *origin,const char *id,
                                uint64_t expires,uint64_t now) {
   return rrserver_rpc_request_admit_ex(origin,id,expires,now,NULL);
}
void rrserver_rpc_stats_snapshot(rrserver_rpc_stats_t *out) {
   if(!out)return;
   *out=stats;
   out->pending=used;
}
size_t rrserver_rpc_pending_count(void) {return used;}
void rrserver_rpc_pending_clear(void) {
   memset(slots,0,sizeof(slots));used=0;
   memset(seen,0,sizeof(seen));seen_used=0;
   memset(&stats,0,sizeof(stats));
}
