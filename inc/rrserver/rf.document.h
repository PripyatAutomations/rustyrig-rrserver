// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_RF_DOCUMENT_H
#define RRSERVER_RF_DOCUMENT_H

#include <stdbool.h>
#include <stddef.h>
#include <sqlite3.h>
#include <rrserver/rf.blocks.h>

/* Server-owned, operator-edited physical wiring inventory. It does not
 * claim GPIOs, execute RPC, or grant TX. IDs are stable across reloads. */
typedef struct {
   char id[64];
   char type_id[64];
   double x, y;
} rr_rf_node_t;

typedef struct {
   char from_id[64];
   unsigned from_pin;
   char to_id[64];
   unsigned to_pin;
} rr_rf_cable_t;

typedef struct {
   rr_rf_node_t *nodes;
   size_t node_count;
   rr_rf_cable_t *cables;
   size_t cable_count;
} rr_rf_document_t;

bool rr_rf_document_create_tables(sqlite3 *db);
bool rr_rf_document_add_node(sqlite3 *db, const char *id,
                              const char *type_id, double x, double y);
bool rr_rf_document_move_node(sqlite3 *db, const char *id,
                               double x, double y);
bool rr_rf_document_remove_node(sqlite3 *db, const char *id);
bool rr_rf_document_connect(sqlite3 *db, const char *from_id,
                             unsigned from_pin, const char *to_id,
                             unsigned to_pin);
bool rr_rf_document_disconnect(sqlite3 *db, const char *from_id,
                                unsigned from_pin, const char *to_id,
                                unsigned to_pin);
bool rr_rf_document_load(sqlite3 *db, rr_rf_document_t *out);
void rr_rf_document_clear(rr_rf_document_t *doc);

#endif
