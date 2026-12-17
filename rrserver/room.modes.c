// SPDX-License-Identifier: GPL-2.0-only
/* IRC-like room privileges, deliberately NOT rig/serial/tx privileges. */
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <regex.h>
#include <sqlite3.h>
#include <librustyaxe/core.h>
#include <librrprotocol/rrprotocol.h>
#include <rrserver/database.h>
#include <rrserver/relay.h>
#include <rrserver/rig.rooms.h>
#include <rrserver/room.modes.h>

static bool room_mode_tables(void) {
#ifdef USE_SQLITE
   if (!masterdb) {
      return false;
   }
   static sqlite3 *initialized_database;
   if (initialized_database == masterdb) {
      return true;
   }
   const char *sql =
      "CREATE TABLE IF NOT EXISTS room_chat_modes ("
      " room TEXT PRIMARY KEY COLLATE NOCASE,"
      " moderated INTEGER NOT NULL DEFAULT 0 CHECK(moderated IN (0,1)),"
       " hq INTEGER NOT NULL DEFAULT 0 CHECK(hq IN (0,1)),"
       " invite_only INTEGER NOT NULL DEFAULT 0 CHECK(invite_only IN (0,1)),"
       " secret INTEGER NOT NULL DEFAULT 0 CHECK(secret IN (0,1)),"
       " exclude_listeners INTEGER NOT NULL DEFAULT 0 CHECK(exclude_listeners IN (0,1)),"
       " exclude_noobs INTEGER NOT NULL DEFAULT 0 CHECK(exclude_noobs IN (0,1)))"
      "; CREATE TABLE IF NOT EXISTS room_chat_members ("
      " room TEXT NOT NULL COLLATE NOCASE,"
      " username TEXT NOT NULL COLLATE NOCASE,"
      " home TEXT NOT NULL DEFAULT '' COLLATE NOCASE,"
      " voice INTEGER NOT NULL DEFAULT 0 CHECK(voice IN (0,1)),"
      " operator INTEGER NOT NULL DEFAULT 0 CHECK(operator IN (0,1)),"
      " PRIMARY KEY(room,username,home))"
      "; CREATE TABLE IF NOT EXISTS room_chat_bans ("
      " room TEXT NOT NULL COLLATE NOCASE,"
      " pattern TEXT NOT NULL,"
      " PRIMARY KEY(room,pattern))"
      "; CREATE TABLE IF NOT EXISTS room_chat_invites ("
      " room TEXT NOT NULL COLLATE NOCASE,"
      " username TEXT NOT NULL COLLATE NOCASE,"
      " home TEXT NOT NULL DEFAULT '' COLLATE NOCASE,"
      " PRIMARY KEY(room,username,home))";
   if (sqlite3_exec(masterdb, sql, NULL, NULL, NULL) != SQLITE_OK) {
      return false;
   }
   /* Add +H only to older databases. Ignore neither failed migrations
    * nor malformed schemas; otherwise MODE could report a false success. */
   sqlite3_stmt *columns = NULL;
   if (sqlite3_prepare_v2(masterdb, "PRAGMA table_info(room_chat_modes)",
                          -1, &columns, NULL) != SQLITE_OK) return false;
   bool has_hq = false, has_invite = false, has_secret = false;
   bool has_exclude_listeners=false,has_exclude_noobs=false;
   int rc;
   while ((rc = sqlite3_step(columns)) == SQLITE_ROW) {
      const char *name = (const char *)sqlite3_column_text(columns, 1);
      if (name && !strcmp(name, "hq")) {
         has_hq = true;
      }
      if (name && !strcmp(name, "invite_only")) {
         has_invite = true;
      }
      if (name && !strcmp(name, "secret")) has_secret=true;
      if (name && !strcmp(name,"exclude_listeners")) has_exclude_listeners=true;
      if (name && !strcmp(name,"exclude_noobs")) has_exclude_noobs=true;
   }
   sqlite3_finalize(columns);
   if (rc != SQLITE_DONE) return false;
   if (!has_hq && sqlite3_exec(masterdb,
       "ALTER TABLE room_chat_modes ADD COLUMN hq INTEGER NOT NULL DEFAULT 0"
       " CHECK(hq IN (0,1))", NULL, NULL, NULL) != SQLITE_OK) return false;
   if (!has_invite && sqlite3_exec(masterdb,
       "ALTER TABLE room_chat_modes ADD COLUMN invite_only INTEGER NOT NULL DEFAULT 0"
       " CHECK(invite_only IN (0,1))", NULL, NULL, NULL) != SQLITE_OK) {
      return false;
   }
   if (!has_secret && sqlite3_exec(masterdb,
       "ALTER TABLE room_chat_modes ADD COLUMN secret INTEGER NOT NULL DEFAULT 0"
       " CHECK(secret IN (0,1))", NULL, NULL, NULL) != SQLITE_OK) {
      return false;
   }
   if (!has_exclude_listeners && sqlite3_exec(masterdb,
       "ALTER TABLE room_chat_modes ADD COLUMN exclude_listeners INTEGER NOT NULL DEFAULT 0"
       " CHECK(exclude_listeners IN (0,1))",NULL,NULL,NULL)!=SQLITE_OK) return false;
   if (!has_exclude_noobs && sqlite3_exec(masterdb,
       "ALTER TABLE room_chat_modes ADD COLUMN exclude_noobs INTEGER NOT NULL DEFAULT 0"
       " CHECK(exclude_noobs IN (0,1))",NULL,NULL,NULL)!=SQLITE_OK) return false;
   initialized_database = masterdb;
   return true;
#else
   return false;
#endif
}
static const char *room_user_home(rrconn_t *client) {
   const char *remote = client ? rrserver_relay_client_server(client) : NULL;
   return remote && *remote ? remote : "";
}
static bool member_mode(const char *room, rrconn_t *client, bool want_operator) {
#ifdef USE_SQLITE
   if (!client || !client->user || !room || !room_mode_tables()) {
      return false;
   }
   sqlite3_stmt *stmt = NULL;
   const char *sql = want_operator ?
      "SELECT operator FROM room_chat_members WHERE room=? AND username=? AND home=?" :
      "SELECT voice OR operator FROM room_chat_members WHERE room=? AND username=? AND home=?";
   bool granted = false;
   if (sqlite3_prepare_v2(masterdb, sql, -1, &stmt, NULL) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, room, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(stmt, 2, client->user->name, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(stmt, 3, room_user_home(client), -1, SQLITE_TRANSIENT);
      granted = sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0);
   }
   sqlite3_finalize(stmt);
   return granted;
#else
   (void)room; (void)client; (void)want_operator;
   return false;
#endif
}
/* Match stable authenticated account names, not display nicknames. */
bool rrserver_room_banned(const char *room, rrconn_t *client) {
#ifdef USE_SQLITE
   if (!room || !client || !client->user ||
       !*client->user->name || !room_mode_tables()) {
      return false;
   }
   sqlite3_stmt *stmt = NULL;
   bool banned = false;
   if (sqlite3_prepare_v2(masterdb,
       "SELECT pattern FROM room_chat_bans WHERE room=?", -1,
       &stmt, NULL) != SQLITE_OK) {
      return false;
   }
   sqlite3_bind_text(stmt, 1, room, -1, SQLITE_TRANSIENT);
   while (!banned && sqlite3_step(stmt) == SQLITE_ROW) {
      const char *pattern = (const char *)sqlite3_column_text(stmt, 0);
      regex_t expression;
      if (pattern && regcomp(&expression, pattern,
                             REG_EXTENDED | REG_NOSUB | REG_ICASE) == 0) {
         banned = regexec(&expression, client->user->name, 0, NULL, 0) == 0;
         regfree(&expression);
      }
   }
   sqlite3_finalize(stmt);
   return banned;
#else
   (void)room; (void)client;
   return false;
#endif
}
bool rrserver_room_operator(const char *room, rrconn_t *client) {
   return client && client->authenticated && client->user &&
          !rrserver_room_banned(room, client) &&
          ((client->user->uid >= 0 &&
            has_priv(client->user->uid, "admin|owner")) ||
           member_mode(room, client, true));
}
/* Durable room access policy; authorization uses verified account+home. */
static bool room_mode_flag(const char *room, const char *sql) {
#ifdef USE_SQLITE
   if (!room || !room_mode_tables()) {
      return false;
   }
   sqlite3_stmt *stmt = NULL;
   bool result = false;
   if (sqlite3_prepare_v2(masterdb, sql, -1, &stmt, NULL) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, room, -1, SQLITE_TRANSIENT);
      result = sqlite3_step(stmt) == SQLITE_ROW &&
               sqlite3_column_int(stmt, 0) != 0;
   }
   sqlite3_finalize(stmt);
   return result;
#else
   (void)room; (void)sql;
   return false;
#endif
}
bool rrserver_room_has_key(const char *room) {
   const char *key = rrserver_rig_room_key(room);
   return key && *key;
}
/* Read only at the authoritative home server. Never include the key or
 * a hash of it in catalog or MODE frames. */
bool rrserver_room_key_matches(const char *room, const char *supplied) {
   const char *key = rrserver_rig_room_key(room);
   if (!key || !*key) {
      return true;
   }
   if (!supplied || !*supplied) {
      return false;
   }
   size_t expected = strlen(key), received = strlen(supplied);
   if (expected > 128 || received > 128) {
      return false;
   }
   unsigned diff = (unsigned)(expected ^ received);
   for (size_t i = 0; i < 128; i++) {
      unsigned char a = i < expected ? (unsigned char)key[i] : 0;
      unsigned char b = i < received ? (unsigned char)supplied[i] : 0;
      diff |= (unsigned)(a ^ b);
   }
   return diff == 0;
}
bool rrserver_room_invite_only(const char *room) {
   return room_mode_flag(room, "SELECT invite_only FROM room_chat_modes WHERE room=?");
}
bool rrserver_room_secret(const char *room) {
   return room_mode_flag(room, "SELECT secret FROM room_chat_modes WHERE room=?");
}
/* These channel JOIN restrictions are independent of +m chat moderation.
 * Classifications derive only from authenticated server-issued privileges. */
bool rrserver_room_join_excluded(const char *room,rrconn_t *client) {
   if (!room || !client) return true;
   /* Never change ordinary guest JOIN behavior when both modes are off. */
   if (!client->user)
      return room_mode_flag(room,
                 "SELECT exclude_listeners FROM room_chat_modes WHERE room=?") ||
             room_mode_flag(room,
                 "SELECT exclude_noobs FROM room_chat_modes WHERE room=?");
   int uid=client->user->uid;
   bool staff=uid>=0 && has_priv(uid,"admin|owner");
   if (staff) return false;
   if (room_mode_flag(room,
       "SELECT exclude_noobs FROM room_chat_modes WHERE room=?") &&
       uid>=0 && has_priv(uid,"noob")) return true;
   if (room_mode_flag(room,
       "SELECT exclude_listeners FROM room_chat_modes WHERE room=?") &&
       (uid<0 || !has_priv(uid,"chat|tx|elmer"))) return true;
   return false;
}
bool rrserver_room_invited(const char *room, rrconn_t *client) {
#ifdef USE_SQLITE
   if (!room || !client || !client->user || !room_mode_tables()) {
      return false;
   }
   sqlite3_stmt *stmt = NULL;
   bool invited = false;
   if (sqlite3_prepare_v2(masterdb,
       "SELECT 1 FROM room_chat_invites WHERE room=? AND username=? AND home=?",
       -1, &stmt, NULL) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, room, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(stmt, 2, client->user->name, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(stmt, 3, room_user_home(client), -1, SQLITE_TRANSIENT);
      invited = sqlite3_step(stmt) == SQLITE_ROW;
   }
   sqlite3_finalize(stmt);
   return invited;
#else
   (void)room; (void)client;
   return false;
#endif
}
bool rrserver_room_invite(const char *room, rrconn_t *actor,
                           const char *username, const char *home) {
#ifdef USE_SQLITE
   if (!room || !actor || !username || !*username || strlen(username) > 63 ||
       !home || strlen(home) > 36 || strpbrk(username, " \t\r\n,;@") ||
       strpbrk(home, " \t\r\n,;@") || !room_mode_tables() ||
       !ws_client_in_room(actor, room) || !rrserver_room_operator(room, actor)) {
      return false;
   }
   sqlite3_stmt *stmt = NULL;
   bool success = false;
   if (sqlite3_prepare_v2(masterdb,
       "INSERT OR IGNORE INTO room_chat_invites(room,username,home)"
       " VALUES(?,?,?)", -1, &stmt, NULL) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, room, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(stmt, 2, username, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(stmt, 3, home, -1, SQLITE_TRANSIENT);
      success = sqlite3_step(stmt) == SQLITE_DONE;
   }
   sqlite3_finalize(stmt);
   if (success) {
      char detail[240];
      snprintf(detail, sizeof(detail), "%s %s%s%s", room, username,
               *home ? "@" : "", home);
      db_add_audit_event(masterdb, actor->user->name, "room.invite", detail);
   }
   return success;
#else
   (void)room; (void)actor; (void)username; (void)home;
   return false;
#endif
}
void rrserver_room_invite_consumed(const char *room, rrconn_t *client) {
#ifdef USE_SQLITE
   if (!room || !client || !client->user || !room_mode_tables()) {
      return;
   }
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(masterdb,
       "DELETE FROM room_chat_invites WHERE room=? AND username=? AND home=?",
       -1, &stmt, NULL) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, room, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(stmt, 2, client->user->name, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(stmt, 3, room_user_home(client), -1, SQLITE_TRANSIENT);
      sqlite3_step(stmt);
   }
   sqlite3_finalize(stmt);
#else
   (void)room; (void)client;
#endif
}
bool rrserver_room_moderated(const char *room) {
#ifdef USE_SQLITE
   if (!room || !room_mode_tables()) {
      return false;
   }
   sqlite3_stmt *stmt = NULL;
   bool value = false;
   if (sqlite3_prepare_v2(masterdb,
       "SELECT moderated FROM room_chat_modes WHERE room=?", -1, &stmt, NULL) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, room, -1, SQLITE_TRANSIENT);
      value = sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0);
   }
   sqlite3_finalize(stmt);
   return value;
#else
   (void)room;
   return false;
#endif
}
bool rrserver_room_high_quality(const char *room) {
#ifdef USE_SQLITE
   if (!room || !room_mode_tables()) return false;
   sqlite3_stmt *stmt = NULL;
   bool high_quality = false;
   if (sqlite3_prepare_v2(masterdb,
       "SELECT hq FROM room_chat_modes WHERE room=?", -1, &stmt, NULL) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, room, -1, SQLITE_TRANSIENT);
      high_quality = sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0);
   }
   sqlite3_finalize(stmt);
   return high_quality;
#else
   (void)room;
   return false;
#endif
}
bool rrserver_room_may_speak(const char *room, rrconn_t *client) {
   if (!room || !client || !client->authenticated || !client->user ||
       !client->user->enabled || client->user->is_muted) {
      return false;
   }
   /* Only membership in an ordinary chat room is relevant here.
    * No rig TX or PTT permission is inspected. */
   if (rrserver_room_banned(room, client) ||
       !ws_client_in_room(client, room)) {
      return false;
   }
   if (!rrserver_room_moderated(room)) {
      return true;
   }
   return (client->user->uid >= 0 &&
           has_priv(client->user->uid, "admin|owner")) ||
          member_mode(room, client, false);
}
bool rrserver_room_mode_change(const char *room, rrconn_t *actor,
                               char mode, bool enabled, const char *subject) {
#ifdef USE_SQLITE
   if (!room || !ws_room_name_valid(room) || !actor || !actor->user ||
       !ws_client_in_room(actor, room) || !room_mode_tables() ||
       rrserver_room_banned(room, actor)) {
      return false;
   }
   bool staff = actor->user->uid >= 0 && has_priv(actor->user->uid, "admin|owner");
   if (!staff && !member_mode(room, actor, true)) {
      return false;
   }
   /* Only server staff may create/revoke operators; an operator can
    * moderate a room and grant/revoke +v. */
   if (mode == 'o' && !staff) {
      return false;
   }
   sqlite3_stmt *stmt = NULL;
   const char *sql;
   if (mode == 'm' || mode == 'H' || mode == 'i' || mode == 's' || mode == 'L' || mode == 'N') {
      if (subject && *subject) {
         return false;
      }
      switch (mode) {
         case 'L':
            sql="INSERT INTO room_chat_modes(room,exclude_listeners) VALUES(?,?) "
                "ON CONFLICT(room) DO UPDATE SET exclude_listeners=excluded.exclude_listeners";
            break;
         case 'N':
            sql="INSERT INTO room_chat_modes(room,exclude_noobs) VALUES(?,?) "
                "ON CONFLICT(room) DO UPDATE SET exclude_noobs=excluded.exclude_noobs";
            break;
         case 'H':
            sql = "INSERT INTO room_chat_modes(room,hq) VALUES(?,?) "
                  "ON CONFLICT(room) DO UPDATE SET hq=excluded.hq";
            break;
         case 'i':
            sql = "INSERT INTO room_chat_modes(room,invite_only) VALUES(?,?) "
                  "ON CONFLICT(room) DO UPDATE SET invite_only=excluded.invite_only";
            break;
         case 's':
            sql = "INSERT INTO room_chat_modes(room,secret) VALUES(?,?) "
                  "ON CONFLICT(room) DO UPDATE SET secret=excluded.secret";
            break;
         default:
            sql = "INSERT INTO room_chat_modes(room,moderated) VALUES(?,?) "
                  "ON CONFLICT(room) DO UPDATE SET moderated=excluded.moderated";
            break;
      }
   } else if (mode == 'b') {
      if (!subject || !*subject || strlen(subject) > 96 ||
          strpbrk(subject, "\r\n")) {
         return false;
      }
      regex_t expression;
      if (regcomp(&expression, subject,
                  REG_EXTENDED | REG_NOSUB | REG_ICASE) != 0) {
         return false;
      }
      bool self_ban = regexec(&expression, actor->user->name, 0, NULL, 0) == 0;
      regfree(&expression);
      if (enabled && self_ban) {
         return false;
      }
      sql = enabled ?
          "INSERT OR IGNORE INTO room_chat_bans(room,pattern) VALUES(?,?)" :
          "DELETE FROM room_chat_bans WHERE room=? AND pattern=?";
   } else if (mode == 'v' || mode == 'o') {
      if (!subject || !*subject || strlen(subject) > 96 ||
          strpbrk(subject, " \t\r\n,;")) {
         return false;
      }
      /* Local: /mode #room +v USER
       * Mesh:  /mode #room +v USER@home-site
       * Do not collapse remote identities into a local nickname. */
      const char *separator = strchr(subject, '@');
      if (separator && (separator == subject || !separator[1] ||
                        strchr(separator + 1, '@') ||
                        (size_t)(separator - subject) >= 64 ||
                        strlen(separator + 1) >= 37)) {
         return false;
      }
      sql = mode == 'v' ?
         "INSERT INTO room_chat_members(room,username,home,voice) VALUES(?,?,?,?) "
         "ON CONFLICT(room,username,home) DO UPDATE SET voice=excluded.voice" :
         "INSERT INTO room_chat_members(room,username,home,operator) VALUES(?,?,?,?) "
         "ON CONFLICT(room,username,home) DO UPDATE SET operator=excluded.operator";
   } else {
      return false;
   }
   bool success = false;
   if (sqlite3_prepare_v2(masterdb, sql, -1, &stmt, NULL) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, room, -1, SQLITE_TRANSIENT);
      if (mode == 'm' || mode == 'H' || mode == 'i' || mode == 's' || mode == 'L' || mode == 'N') {
         sqlite3_bind_int(stmt, 2, enabled);
      } else if (mode == 'b') {
         sqlite3_bind_text(stmt, 2, subject, -1, SQLITE_TRANSIENT);
      } else {
         /* This first interface grants users of the current local site.
          * Remote grants require an explicit home identity, never a guess. */
         const char *separator = strchr(subject, '@');
         if (separator) {
            sqlite3_bind_text(stmt, 2, subject, (int)(separator - subject), SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 3, separator + 1, -1, SQLITE_TRANSIENT);
         } else {
            sqlite3_bind_text(stmt, 2, subject, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 3, "", -1, SQLITE_STATIC);
         }
         sqlite3_bind_int(stmt, 4, enabled);
      }
      success = sqlite3_step(stmt) == SQLITE_DONE;
   }
   sqlite3_finalize(stmt);
   if (success) {
      char audit[320];
      snprintf(audit, sizeof(audit), "%s %c%c %s", room,
               enabled ? '+' : '-', mode, subject ? subject : "");
      db_add_audit_event(masterdb, actor->user->name, "room.mode", audit);
   }
   return success;
#else
   (void)room; (void)actor; (void)mode; (void)enabled; (void)subject;
   return false;
#endif
}
/* Replay durable room flags and grants to a newly joined client, or
 * answer /mode. JOIN/PART and disconnect never modify these tables. */
static void room_mode_send(rrconn_t *client, const char *room,
                           const char *data) {
   dict *reply = dict_new();
   if (!reply) {
      return;
   }
   dict_add(reply, "msg.type", "talk");
   dict_add(reply, "talk.cmd", "mode");
   dict_add(reply, "talk.room", room);
   dict_add(reply, "talk.data", data);
   dict_add_bool(reply, "talk.snapshot", true);
   ws_send_dict(NULL, client, reply, WEBSOCKET_OP_TEXT);
   dict_free(reply);
}
void rrserver_room_mode_describe(const char *room, rrconn_t *client) {
   if (!client || !room) {
      return;
   }
#ifdef USE_SQLITE
   if (!room_mode_tables()) {
      return;
   }
#endif
   char modes[40];
   snprintf(modes,sizeof(modes),"%cm %cH %ci %cs %ck %cL %cN",
            rrserver_room_moderated(room)?'+':'-',
            rrserver_room_high_quality(room)?'+':'-',
            rrserver_room_invite_only(room)?'+':'-',
            rrserver_room_secret(room)?'+':'-',
            rrserver_room_has_key(room)?'+':'-',
            room_mode_flag(room,
                "SELECT exclude_listeners FROM room_chat_modes WHERE room=?")?'+':'-',
            room_mode_flag(room,
                "SELECT exclude_noobs FROM room_chat_modes WHERE room=?")?'+':'-');
   room_mode_send(client, room, modes);
#ifdef USE_SQLITE
   /* Named grants are independent of online presence. Replay them even
    * when their holders are offline, so clients rebuild the actual room
    * policy after reconnect/restart. Only enabled grants are announced. */
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(masterdb,
       "SELECT username,home,voice,operator FROM room_chat_members "
       "WHERE room=? AND (voice=1 OR operator=1) "
       "ORDER BY username,home", -1, &stmt, NULL) != SQLITE_OK) {
      return;
   }
   sqlite3_bind_text(stmt, 1, room, -1, SQLITE_TRANSIENT);
   while (sqlite3_step(stmt) == SQLITE_ROW) {
      const char *username = (const char *)sqlite3_column_text(stmt, 0);
      const char *home = (const char *)sqlite3_column_text(stmt, 1);
      if (!username || !*username || !home) {
         continue;
      }
      char identity[160];
      snprintf(identity, sizeof(identity), "%s%s%s",
               username, *home ? "@" : "", home);
      char mode[180];
      if (sqlite3_column_int(stmt, 2)) {
         snprintf(mode, sizeof(mode), "+v %s", identity);
         room_mode_send(client, room, mode);
      }
      if (sqlite3_column_int(stmt, 3)) {
         snprintf(mode, sizeof(mode), "+o %s", identity);
         room_mode_send(client, room, mode);
      }
   }
   sqlite3_finalize(stmt);
   if (sqlite3_prepare_v2(masterdb,
       "SELECT pattern FROM room_chat_bans WHERE room=? ORDER BY pattern",
       -1, &stmt, NULL) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, room, -1, SQLITE_TRANSIENT);
      while (sqlite3_step(stmt) == SQLITE_ROW) {
         const char *pattern = (const char *)sqlite3_column_text(stmt, 0);
         if (pattern) {
            char entry[104];
            snprintf(entry, sizeof(entry), "+b %s", pattern);
            room_mode_send(client, room, entry);
         }
      }
   }
   sqlite3_finalize(stmt);
#endif
}
