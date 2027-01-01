// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/resource.source-trust.h>
#include <string.h>

/* Preserve the resource trust of previously enrolled peers. The old
 * mesh_explicit_trust identity is already an administrator-approved trust
 * relationship. A missing resource-specific row means yes for that enrolled
 * identity, but an explicit No always wins. TOFU/transit-only peers do not
 * qualify; a resource preference by itself grants nothing. */
bool rr_resource_source_trusted(sqlite3 *db,const char *domain,
                                const char *node_uuid) {
   if(!db || !domain || !*domain || !node_uuid || !*node_uuid)return false;
   if(sqlite3_exec(db,
      "CREATE TABLE IF NOT EXISTS mesh_resource_source_trust("
      "domain TEXT NOT NULL,node_uuid TEXT NOT NULL,"
      "accept_resources INTEGER NOT NULL CHECK(accept_resources IN (0,1)),"
      "changed_at INTEGER NOT NULL DEFAULT (unixepoch()),"
      "PRIMARY KEY(domain,node_uuid))",NULL,NULL,NULL)!=SQLITE_OK)return false;
   sqlite3_stmt *stmt=NULL;
   const char *sql=
      "SELECT COALESCE(r.accept_resources,1)"
      " FROM mesh_explicit_trust AS t"
      " LEFT JOIN mesh_resource_source_trust AS r"
      " ON r.domain=t.domain COLLATE NOCASE AND r.node_uuid=t.owner_uuid"
      " WHERE t.domain=?1 COLLATE NOCASE AND t.owner_uuid=?2 LIMIT 1";
   if(sqlite3_prepare_v2(db,sql,-1,&stmt,NULL)!=SQLITE_OK)return false;
   sqlite3_bind_text(stmt,1,domain,-1,SQLITE_TRANSIENT);
   sqlite3_bind_text(stmt,2,node_uuid,-1,SQLITE_TRANSIENT);
   bool trusted=sqlite3_step(stmt)==SQLITE_ROW &&
                sqlite3_column_int(stmt,0)==1;
   sqlite3_finalize(stmt);
   return trusted;
}
