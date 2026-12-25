// SPDX-License-Identifier: GPL-2.0-only
/* Registry-only fixture: room/database/media integration is tested separately.
 * These minimal boundary hooks let the real backend lifecycle run without a
 * live room catalog, transport peers, or media-channel allocator. */
#include <stdbool.h>
#include <stddef.h>
#include <sqlite3.h>
#include <rrserver/rig.rooms.h>
#include <rrserver/media.h>
#include <rrserver/database.h>
#include <librrprotocol/ws.mediachan.h>

struct rr_mediachan media_channels[MAX_MEDIA_CHANNELS];

bool rrserver_rig_room_add(struct rr_server_rig *radio) {
   (void)radio;
   return false;
}
bool rrserver_rig_room_refresh_capabilities(struct rr_server_rig *radio) {
   (void)radio;
   return false;
}
__attribute__((weak)) bool db_room_detach_vfo_and_prune(sqlite3 *db, const char *binding) {
   (void)db;
   (void)binding;
   return true;
}
void media_send_chan_removed_all(struct rr_mediachan *cp) {
   (void)cp;
}
bool media_chan_remove(const char *uuid) {
   (void)uuid;
   return false;
}
void rrserver_media_audio_attach_rig(struct rr_server_rig *radio) {
   (void)radio;
}
void rrserver_media_audio_detach_rig(struct rr_server_rig *radio) {
   (void)radio;
}
