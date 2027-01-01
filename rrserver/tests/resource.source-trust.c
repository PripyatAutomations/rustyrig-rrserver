// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/resource.source-trust.h>
#include <sqlite3.h>
#include <assert.h>
#include <stdio.h>
#define DOMAIN "testmesh"
#define NODE "11111111-1111-4111-8111-111111111111"
#define STRANGER "22222222-2222-4222-8222-222222222222"
int main(void) {
   sqlite3 *db=NULL;
   assert(sqlite3_open(":memory:",&db)==SQLITE_OK);
   assert(sqlite3_exec(db,
      "CREATE TABLE mesh_explicit_trust("
      "domain TEXT NOT NULL,owner_uuid TEXT NOT NULL,"
      "catalog_pubkey TEXT NOT NULL,tls_spki_sha256 TEXT NOT NULL,"
      "PRIMARY KEY(domain,owner_uuid));"
      "INSERT INTO mesh_explicit_trust VALUES("
      "'testmesh','" NODE "','key','spki');",NULL,NULL,NULL)==SQLITE_OK);
   /* Old enrolled peer, no new preference: maintain prior trust. */
   assert(rr_resource_source_trusted(db,DOMAIN,NODE));
   assert(!rr_resource_source_trusted(db,DOMAIN,STRANGER));
   assert(sqlite3_exec(db,
      "INSERT INTO mesh_resource_source_trust"
      "(domain,node_uuid,accept_resources) VALUES("
      "'testmesh','" NODE "',0),"
      "('testmesh','" STRANGER "',1);",NULL,NULL,NULL)==SQLITE_OK);
   /* An explicit No takes precedence; a forged preference grants nothing. */
   assert(!rr_resource_source_trusted(db,DOMAIN,NODE));
   assert(!rr_resource_source_trusted(db,DOMAIN,STRANGER));
   assert(sqlite3_exec(db,
      "UPDATE mesh_resource_source_trust SET accept_resources=1"
      " WHERE node_uuid='" NODE "';",NULL,NULL,NULL)==SQLITE_OK);
   assert(rr_resource_source_trusted(db,DOMAIN,NODE));
   sqlite3_close(db);
   puts("resource-source-trust: PASS");
   return 0;
}
