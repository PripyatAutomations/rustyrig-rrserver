// SPDX-License-Identifier: GPL-2.0-only
/* Provider keys belong in the local master DB; no global catalog exposure.
 * The authenticated admin endpoint only returns provider names/presence. */
#include <rrserver/api.keys.h>
#include <rrserver/database.h>
#include <sqlite3.h>
#include <string.h>
#define RR_API_KEY_MAX 8192
gboolean rrserver_api_key_valid_id(const char *id) {
   if(!id || !*id || strlen(id)>80)return FALSE;
   for(const unsigned char *p=(const unsigned char*)id;*p;p++)
      if(!g_ascii_isalnum(*p) && *p!='.' && *p!='-' && *p!='_')return FALSE;
   return TRUE;
}
static void failed(GError **error,const char *operation) {
   if(error)g_set_error(error,G_FILE_ERROR,G_FILE_ERROR_FAILED,
                        "Server API credential database %s failed",operation);
}
gchar *rrserver_api_key_get(const char *id) {
   if(!masterdb || !rrserver_api_key_valid_id(id))return NULL;
   sqlite3_stmt *stmt=NULL;gchar *value=NULL;
   if(sqlite3_prepare_v2(masterdb,
       "SELECT secret FROM server_api_keys WHERE provider=?1",
       -1,&stmt,NULL)==SQLITE_OK) {
      sqlite3_bind_text(stmt,1,id,-1,SQLITE_TRANSIENT);
      if(sqlite3_step(stmt)==SQLITE_ROW) {
         const char *secret=(const char*)sqlite3_column_text(stmt,0);
         if(secret)value=g_strdup(secret);
      }
   }
   sqlite3_finalize(stmt);
   return value;
}
gchar **rrserver_api_key_list(void) {
   GPtrArray *list=g_ptr_array_new_with_free_func(g_free);
   sqlite3_stmt *stmt=NULL;
   if(masterdb && sqlite3_prepare_v2(masterdb,
       "SELECT provider FROM server_api_keys ORDER BY provider",
       -1,&stmt,NULL)==SQLITE_OK) {
      while(sqlite3_step(stmt)==SQLITE_ROW) {
         const char *id=(const char*)sqlite3_column_text(stmt,0);
         if(rrserver_api_key_valid_id(id))g_ptr_array_add(list,g_strdup(id));
      }
   }
   sqlite3_finalize(stmt);
   g_ptr_array_add(list,NULL);
   return (gchar**)g_ptr_array_free(list,FALSE);
}
gboolean rrserver_api_key_present(const char *id) {
   if(!masterdb || !rrserver_api_key_valid_id(id))return FALSE;
   sqlite3_stmt *stmt=NULL;gboolean yes=FALSE;
   if(sqlite3_prepare_v2(masterdb,
       "SELECT 1 FROM server_api_keys WHERE provider=?1",
       -1,&stmt,NULL)==SQLITE_OK) {
      sqlite3_bind_text(stmt,1,id,-1,SQLITE_TRANSIENT);
      yes=sqlite3_step(stmt)==SQLITE_ROW;
   }
   sqlite3_finalize(stmt);
   return yes;
}
gboolean rrserver_api_key_set(const char *id,const char *value,GError **error) {
   if(!masterdb || !rrserver_api_key_valid_id(id) ||
      !value || !*value || strlen(value)>RR_API_KEY_MAX) {
      if(error)g_set_error_literal(error,G_FILE_ERROR,G_FILE_ERROR_INVAL,
                        "Invalid provider/key or unavailable database");
      return FALSE;
   }
   sqlite3_stmt *stmt=NULL;
   if(sqlite3_prepare_v2(masterdb,
      "INSERT INTO server_api_keys(provider,secret,updated_at)"
      " VALUES(?1,?2,unixepoch()) ON CONFLICT(provider) DO UPDATE SET"
      " secret=excluded.secret,updated_at=excluded.updated_at",
      -1,&stmt,NULL)!=SQLITE_OK) {failed(error,"write");return FALSE;}
   sqlite3_bind_text(stmt,1,id,-1,SQLITE_TRANSIENT);
   sqlite3_bind_text(stmt,2,value,-1,SQLITE_TRANSIENT);
   gboolean ok=sqlite3_step(stmt)==SQLITE_DONE;
   sqlite3_finalize(stmt);
   if(!ok)failed(error,"write");
   return ok;
}
gboolean rrserver_api_key_remove(const char *id,GError **error) {
   if(!masterdb || !rrserver_api_key_valid_id(id)) {
      if(error)g_set_error_literal(error,G_FILE_ERROR,G_FILE_ERROR_INVAL,
                        "Invalid provider or unavailable database");
      return FALSE;
   }
   sqlite3_stmt *stmt=NULL;
   if(sqlite3_prepare_v2(masterdb,
        "DELETE FROM server_api_keys WHERE provider=?1",
        -1,&stmt,NULL)!=SQLITE_OK) {failed(error,"delete");return FALSE;}
   sqlite3_bind_text(stmt,1,id,-1,SQLITE_TRANSIENT);
   gboolean ok=sqlite3_step(stmt)==SQLITE_DONE;
   sqlite3_finalize(stmt);
   if(!ok)failed(error,"delete");
   return ok;
}
