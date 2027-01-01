// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/resource.source-trust.h>
#include <string.h>
bool rr_resource_source_trusted(sqlite3 *db,const char *domain,
                                const char *node_uuid) {
   if(!db || !domain || !*domain || !node_uuid || !*node_uuid)return false;
   sqlite3_stmt *stmt=NULL;
   /* Do not accept an untrusted snapshot merely because a row was injected
    * into source preferences. Require an enrolled/pinned mesh identity too. */
   const char *sql=
      "SELECT 1 FROM mesh_resource_source_trust AS r"
      " JOIN mesh_explicit_trust AS t"
      " ON t.domain=r.domain AND t.owner_uuid=r.node_uuid"
      " WHERE r.domain=?1 COLLATE NOCASE AND r.node_uuid=?2"
      " AND r.accept_resources=1 LIMIT 1";
   if(sqlite3_prepare_v2(db,sql,-1,&stmt,NULL)!=SQLITE_OK)return false;
   sqlite3_bind_text(stmt,1,domain,-1,SQLITE_TRANSIENT);
   sqlite3_bind_text(stmt,2,node_uuid,-1,SQLITE_TRANSIENT);
   bool trusted=sqlite3_step(stmt)==SQLITE_ROW;
   sqlite3_finalize(stmt);
   return trusted;
}
