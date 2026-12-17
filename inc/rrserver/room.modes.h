// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_ROOM_MODES_H
#define RRSERVER_ROOM_MODES_H
#include <stdbool.h>
#include <librrprotocol/rrprotocol.h>
/* Ordinary-room moderation is independent of rig CAT/PTT permissions.
 * +m restricts speech/chat; +v grants voice; +o grants room operator.
 * Identity is username AND verified home node for mesh users. */
bool rrserver_room_moderated(const char *room);
bool rrserver_room_banned(const char *room, rrconn_t *client);
bool rrserver_room_operator(const char *room, rrconn_t *client);
/* +H is a media-quality preference, never a voice/PTT grant. */
bool rrserver_room_high_quality(const char *room);
bool rrserver_room_invite_only(const char *room);
bool rrserver_room_secret(const char *room);
/* +L excludes listener-only accounts; +N excludes noob accounts on JOIN. */
bool rrserver_room_join_excluded(const char *room,rrconn_t *client);
/* Password is configured on the owning rig backend, never a room MODE argument. */
bool rrserver_room_has_key(const char *room);
bool rrserver_room_key_matches(const char *room, const char *supplied);
bool rrserver_room_invited(const char *room, rrconn_t *client);
bool rrserver_room_invite(const char *room, rrconn_t *actor,
                          const char *username, const char *home);
void rrserver_room_invite_consumed(const char *room, rrconn_t *client);
bool rrserver_room_may_speak(const char *room, rrconn_t *client);
bool rrserver_room_mode_change(const char *room, rrconn_t *actor,
                               char mode, bool enabled, const char *subject);
void rrserver_room_mode_describe(const char *room, rrconn_t *client);
#endif
