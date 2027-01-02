// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/rf.document.h>
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

int main(void) {
   sqlite3 *db = NULL;
   assert(sqlite3_open(":memory:", &db) == SQLITE_OK);
   assert(rr_rf_document_create_tables(db));
   assert(rr_rf_document_add_node(db, "rig1", "rf.sbitx.radio", 100., 200.));
   assert(rr_rf_document_add_node(db, "lpf1", "rf.sbitx.lpf", 320., 200.));
   assert(rr_rf_document_add_node(db, "antenna1", "rf.antenna", 600., 200.));
   assert(!rr_rf_document_add_node(db, "rig1", "rf.radio", 1., 1.));
   assert(!rr_rf_document_add_node(db, "bad id", "rf.radio", 1., 1.));
   assert(!rr_rf_document_add_node(db, "badtype", "not.audio", 1., 1.));
   assert(!rr_rf_document_add_node(db, "nan", "rf.radio", NAN, 0.));
   assert(!rr_rf_document_connect(db, "rig1", 1, "lpf1", 0));
   assert(rr_rf_document_connect(db, "rig1", 0, "lpf1", 0));
   assert(!rr_rf_document_connect(db, "rig1", 0, "antenna1", 0));
   assert(!rr_rf_document_connect(db, "rig1", 0, "lpf1", 0));
   assert(rr_rf_document_connect(db, "lpf1", 1, "antenna1", 0));
   assert(!rr_rf_document_connect(db, "lpf1", 1, "lpf1", 0));
   assert(rr_rf_document_move_node(db, "lpf1", 420., 360.));

   rr_rf_document_t doc = {0};
   assert(rr_rf_document_load(db, &doc));
   assert(doc.node_count == 3 && doc.cable_count == 2);
   assert(!strcmp(doc.nodes[2].id, "rig1"));
   assert(!strcmp(doc.nodes[1].id, "lpf1"));
   assert(doc.nodes[1].x == 420. && doc.nodes[1].y == 360.);
   rr_rf_document_clear(&doc);
   assert(rr_rf_document_remove_node(db, "lpf1"));
   assert(rr_rf_document_load(db, &doc));
   assert(doc.node_count == 2 && doc.cable_count == 0);
   rr_rf_document_clear(&doc);
   assert(!rr_rf_document_remove_node(db, "lpf1"));
   assert(!rr_rf_document_disconnect(db, "rig1", 0, "lpf1", 0));
   sqlite3_close(db);
   puts("PASS: server physical RF cable/placement persistence and typed connectors");
   return 0;
}
