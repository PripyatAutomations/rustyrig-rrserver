// SPDX-License-Identifier: GPL-2.0-only
/* Backend worker/target tests have no published rooms. The worker still
 * calls its capability notification boundary. Real room/database tests
 * link rig.rooms.c instead of this fixture. */
#include <rrserver/rig.rooms.h>
bool rrserver_rig_room_refresh_capabilities(struct rr_server_rig *radio) {
   (void)radio;
   return false;
}
