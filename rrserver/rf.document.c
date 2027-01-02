// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/rf.document.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool ident(const char *s) {
   if (!s || !*s || strlen(s) >= 64) {
      return false;
   }
   for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      if (!( (*p >= 'a' && *p <= 'z') ||
             (*p >= 'A' && *p <= 'Z') ||
             (*p >= '0' && *p <= '9') ||
             *p == '-' || *p == '_' || *p == '.')) {
         return false;
      }
   }
   return true;
}
static bool execute(sqlite3 *db, const char *sql) {
   if (!db || sqlite3_exec(db, sql, NULL, NULL, NULL) != SQLITE_OK) {
      errno = EIO;
      return false;
   }
   return true;
}
static bool prepare(sqlite3 *db, const char *sql, sqlite3_stmt **st) {
   if (!db || sqlite3_prepare_v2(db, sql, -1, st, NULL) != SQLITE_OK) {
      errno = EIO;
      return false;
   }
   return true;
}
static bool changed(sqlite3 *db, sqlite3_stmt *st) {
   int rc = sqlite3_step(st);
   sqlite3_finalize(st);
   if (rc != SQLITE_DONE || sqlite3_changes(db) != 1) {
      errno = rc == SQLITE_CONSTRAINT ? EEXIST : EINVAL;
      return false;
   }
   return true;
}
static bool lookup(sqlite3 *db, const char *id,
                   const rr_rf_descriptor_t **out) {
   sqlite3_stmt *st = NULL;
   if (!prepare(db, "SELECT type_id FROM server_rf_nodes WHERE id=?", &st)) {
      return false;
   }
   sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
   int rc = sqlite3_step(st);
   const rr_rf_descriptor_t *desc = NULL;
   if (rc == SQLITE_ROW) {
      const char *name = (const char *)sqlite3_column_text(st, 0);
      desc = rr_rf_catalog_find(name);
   }
   sqlite3_finalize(st);
   if (!desc) {
      errno = ENOENT;
      return false;
   }
   *out = desc;
   return true;
}

bool rr_rf_document_create_tables(sqlite3 *db) {
   return execute(db,
      "CREATE TABLE IF NOT EXISTS server_rf_nodes("
      "id TEXT PRIMARY KEY, type_id TEXT NOT NULL,"
      "x REAL NOT NULL, y REAL NOT NULL);"
      "CREATE TABLE IF NOT EXISTS server_rf_cables("
      "from_id TEXT NOT NULL, from_pin INTEGER NOT NULL,"
      "to_id TEXT NOT NULL, to_pin INTEGER NOT NULL,"
      "PRIMARY KEY(from_id, from_pin, to_id, to_pin));");
}

bool rr_rf_document_add_node(sqlite3 *db, const char *id,
                              const char *type_id, double x, double y) {
   if (!ident(id) || !rr_rf_catalog_find(type_id) ||
       !isfinite(x) || !isfinite(y)) {
      errno = EINVAL;
      return false;
   }
   if (!rr_rf_document_create_tables(db)) {
      return false;
   }
   sqlite3_stmt *st = NULL;
   if (!prepare(db, "INSERT INTO server_rf_nodes(id,type_id,x,y)"
                    " VALUES(?,?,?,?)", &st)) {
      return false;
   }
   sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
   sqlite3_bind_text(st, 2, type_id, -1, SQLITE_TRANSIENT);
   sqlite3_bind_double(st, 3, x);
   sqlite3_bind_double(st, 4, y);
   return changed(db, st);
}

bool rr_rf_document_move_node(sqlite3 *db, const char *id,
                               double x, double y) {
   if (!ident(id) || !isfinite(x) || !isfinite(y)) {
      errno = EINVAL;
      return false;
   }
   sqlite3_stmt *st = NULL;
   if (!prepare(db, "UPDATE server_rf_nodes SET x=?,y=? WHERE id=?", &st)) {
      return false;
   }
   sqlite3_bind_double(st, 1, x);
   sqlite3_bind_double(st, 2, y);
   sqlite3_bind_text(st, 3, id, -1, SQLITE_TRANSIENT);
   return changed(db, st);
}

bool rr_rf_document_remove_node(sqlite3 *db, const char *id) {
   if (!ident(id) || !execute(db, "SAVEPOINT rf_delete")) {
      return false;
   }
   sqlite3_stmt *st = NULL;
   if (!prepare(db, "DELETE FROM server_rf_cables"
                    " WHERE from_id=? OR to_id=?", &st)) {
      (void)execute(db, "ROLLBACK TO rf_delete; RELEASE rf_delete");
      return false;
   }
   sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
   sqlite3_bind_text(st, 2, id, -1, SQLITE_TRANSIENT);
   int rc = sqlite3_step(st);
   sqlite3_finalize(st);
   if (rc == SQLITE_DONE &&
       prepare(db, "DELETE FROM server_rf_nodes WHERE id=?", &st)) {
      sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
      bool ok = changed(db, st);
      if (ok && execute(db, "RELEASE rf_delete")) {
         return true;
      }
   }
   (void)execute(db, "ROLLBACK TO rf_delete; RELEASE rf_delete");
   return false;
}

bool rr_rf_document_connect(sqlite3 *db, const char *from_id,
                             unsigned from_pin, const char *to_id,
                             unsigned to_pin) {
   const rr_rf_descriptor_t *a, *b;
   if (!ident(from_id) || !ident(to_id) ||
       !strcmp(from_id, to_id) ||
       !lookup(db, from_id, &a) || !lookup(db, to_id, &b) ||
       !rr_rf_pins_can_connect(a, from_pin, b, to_pin)) {
      errno = EINVAL;
      return false;
   }
   /* Every physical connector terminates at at most one coax cable.
    * This cannot be used as an implicit RF splitter or tee. */
   sqlite3_stmt *st = NULL;
   if (!prepare(db,
       "SELECT 1 FROM server_rf_cables"
       " WHERE (from_id=? AND from_pin=?) OR (to_id=? AND to_pin=?)"
       " OR (from_id=? AND from_pin=?) OR (to_id=? AND to_pin=?) LIMIT 1",
       &st)) {
      return false;
   }
   sqlite3_bind_text(st, 1, from_id, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int64(st, 2, from_pin);
   sqlite3_bind_text(st, 3, from_id, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int64(st, 4, from_pin);
   sqlite3_bind_text(st, 5, to_id, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int64(st, 6, to_pin);
   sqlite3_bind_text(st, 7, to_id, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int64(st, 8, to_pin);
   int rc = sqlite3_step(st);
   sqlite3_finalize(st);
   if (rc != SQLITE_DONE) {
      errno = rc == SQLITE_ROW ? EBUSY : EIO;
      return false;
   }
   if (!prepare(db, "INSERT INTO server_rf_cables"
                    "(from_id,from_pin,to_id,to_pin) VALUES(?,?,?,?)", &st)) {
      return false;
   }
   sqlite3_bind_text(st, 1, from_id, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int64(st, 2, from_pin);
   sqlite3_bind_text(st, 3, to_id, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int64(st, 4, to_pin);
   return changed(db, st);
}

bool rr_rf_document_disconnect(sqlite3 *db, const char *from_id,
                                unsigned from_pin, const char *to_id,
                                unsigned to_pin) {
   if (!ident(from_id) || !ident(to_id)) {
      errno = EINVAL;
      return false;
   }
   sqlite3_stmt *st = NULL;
   if (!prepare(db, "DELETE FROM server_rf_cables"
                    " WHERE from_id=? AND from_pin=?"
                    " AND to_id=? AND to_pin=?", &st)) {
      return false;
   }
   sqlite3_bind_text(st, 1, from_id, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int64(st, 2, from_pin);
   sqlite3_bind_text(st, 3, to_id, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int64(st, 4, to_pin);
   return changed(db, st);
}

void rr_rf_document_clear(rr_rf_document_t *doc) {
   if (!doc) {
      return;
   }
   free(doc->nodes);
   free(doc->cables);
   memset(doc, 0, sizeof(*doc));
}

bool rr_rf_document_load(sqlite3 *db, rr_rf_document_t *out) {
   if (!db || !out || !rr_rf_document_create_tables(db)) {
      errno = EINVAL;
      return false;
   }
   rr_rf_document_t result = {0};
   sqlite3_stmt *st = NULL;
   if (!prepare(db,
       "SELECT id,type_id,x,y FROM server_rf_nodes ORDER BY id", &st)) {
      return false;
   }
   int rc;
   while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      const char *id = (const char *)sqlite3_column_text(st, 0);
      const char *type = (const char *)sqlite3_column_text(st, 1);
      if (!ident(id) || !rr_rf_catalog_find(type) ||
          result.node_count >= SIZE_MAX / sizeof(rr_rf_node_t) - 1) {
         rc = SQLITE_ERROR;
         break;
      }
      rr_rf_node_t *nodes = realloc(result.nodes,
          (result.node_count + 1) * sizeof(*nodes));
      if (!nodes) {
         rc = SQLITE_NOMEM;
         break;
      }
      result.nodes = nodes;
      rr_rf_node_t *node = &nodes[result.node_count++];
      memset(node, 0, sizeof(*node));
      strcpy(node->id, id);
      strcpy(node->type_id, type);
      node->x = sqlite3_column_double(st, 2);
      node->y = sqlite3_column_double(st, 3);
   }
   sqlite3_finalize(st);
   if (rc == SQLITE_DONE) {
      if (!prepare(db, "SELECT from_id,from_pin,to_id,to_pin"
                       " FROM server_rf_cables ORDER BY from_id,from_pin", &st)) {
         rr_rf_document_clear(&result);
         return false;
      }
      while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
         if (result.cable_count >= SIZE_MAX / sizeof(rr_rf_cable_t) - 1) {
            rc = SQLITE_ERROR;
            break;
         }
         rr_rf_cable_t *cables = realloc(result.cables,
             (result.cable_count + 1) * sizeof(*cables));
         if (!cables) {
            rc = SQLITE_NOMEM;
            break;
         }
         result.cables = cables;
         rr_rf_cable_t *cable = &cables[result.cable_count++];
         memset(cable, 0, sizeof(*cable));
         const char *from = (const char *)sqlite3_column_text(st, 0);
         const char *to = (const char *)sqlite3_column_text(st, 2);
         if (!ident(from) || !ident(to)) {
            rc = SQLITE_ERROR;
            break;
         }
         strcpy(cable->from_id, from);
         strcpy(cable->to_id, to);
         cable->from_pin = (unsigned)sqlite3_column_int64(st, 1);
         cable->to_pin = (unsigned)sqlite3_column_int64(st, 3);
      }
      sqlite3_finalize(st);
   }
   if (rc != SQLITE_DONE) {
      rr_rf_document_clear(&result);
      errno = EIO;
      return false;
   }
   /* The caller owns any prior snapshot. Do not overwrite it and leak
    * old allocations; use rr_rf_document_clear() before reloading. */
   if (out->nodes || out->cables || out->node_count || out->cable_count) {
      rr_rf_document_clear(&result);
      errno = EBUSY;
      return false;
   }
   *out = result;
   return true;
}
