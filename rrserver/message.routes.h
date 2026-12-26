/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RRSERVER_MESSAGE_ROUTES_H
#define RRSERVER_MESSAGE_ROUTES_H
#include <stdbool.h>
/* Called only on rrserver control/event-loop context. Both paths reconstruct
 * exact authorized pins from the current revisioned routing document.
 * Neither runs from an audio callback. */
/* Drop cached graph ownership; active dispatchers keep their snapshot
 * until returning. Safe on relay shutdown or explicit routing reset. */
void rrserver_message_routes_reset(void);
bool rrserver_message_routes_emit(const char *source_id,const char *body);
unsigned rrserver_message_routes_ingest(const char *authenticated_origin,
                                       const char *topic,const char *body);
#endif
