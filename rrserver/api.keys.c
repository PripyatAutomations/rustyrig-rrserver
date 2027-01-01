// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/api.keys.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <errno.h>
#include <string.h>
#define GROUP "providers"
#define KEY_LIMIT 8192
static gchar *key_path(void) {
   return g_build_filename(g_get_user_config_dir(),"rustyrig","server-api-keys.ini",NULL);
}
gboolean rrserver_api_key_valid_id(const char *id) {
   if(!id || !*id || strlen(id)>80)return FALSE;
   for(const unsigned char *p=(const unsigned char *)id;*p;p++)
      if(!g_ascii_isalnum(*p) && *p!='.' && *p!='-' && *p!='_')return FALSE;
   return TRUE;
}
static GKeyFile *load(GError **error) {
   GKeyFile *keys=g_key_file_new();
   gchar *path=key_path();
   GStatBuf st;
   if(g_lstat(path,&st)==0) {
#ifndef G_OS_WIN32
      if(!S_ISREG(st.st_mode) || (st.st_mode&077)) {
         g_set_error_literal(error,G_FILE_ERROR,G_FILE_ERROR_ACCES,
                             "Server API key file must be private (0600)");
         g_key_file_unref(keys);g_free(path);return NULL;
      }
#endif
      if(!g_key_file_load_from_file(keys,path,G_KEY_FILE_NONE,error)) {
         g_key_file_unref(keys);g_free(path);return NULL;
      }
   } else if(errno!=ENOENT) {
      g_set_error(error,G_FILE_ERROR,g_file_error_from_errno(errno),
                  "Cannot inspect server API key file: %s",g_strerror(errno));
      g_key_file_unref(keys);g_free(path);return NULL;
   }
   g_free(path);
   return keys;
}
static gboolean save(GKeyFile *keys,GError **error) {
   gchar *path=key_path(),*dir=g_path_get_dirname(path);
   gboolean ok=FALSE;
   if(g_mkdir_with_parents(dir,0700)!=0)
      g_set_error(error,G_FILE_ERROR,g_file_error_from_errno(errno),
                  "Cannot create API key directory: %s",g_strerror(errno));
   else {
      gsize length=0;
      gchar *data=g_key_file_to_data(keys,&length,error);
      if(data) {
         ok=g_file_set_contents_full(path,data,length,
               G_FILE_SET_CONTENTS_CONSISTENT,0600,error);
         memset(data,0,length);g_free(data);
      }
   }
   g_free(dir);g_free(path);
   return ok;
}
gchar *rrserver_api_key_get(const char *id) {
   if(!rrserver_api_key_valid_id(id))return NULL;
   GKeyFile *keys=load(NULL);
   if(!keys)return NULL;
   gchar *value=g_key_file_get_string(keys,GROUP,id,NULL);
   g_key_file_unref(keys);
   return value;
}
gchar **rrserver_api_key_list(void) {
   GKeyFile *keys=load(NULL);
   if(!keys)return g_new0(gchar*,1);
   gchar **ids=g_key_file_get_keys(keys,GROUP,NULL,NULL);
   g_key_file_unref(keys);
   return ids?ids:g_new0(gchar*,1);
}
gboolean rrserver_api_key_present(const char *id) {
   if(!rrserver_api_key_valid_id(id))return FALSE;
   GKeyFile *keys=load(NULL);
   if(!keys)return FALSE;
   gboolean found=g_key_file_has_key(keys,GROUP,id,NULL);
   g_key_file_unref(keys);
   return found;
}
gboolean rrserver_api_key_set(const char *id,const char *value,GError **error) {
   if(!rrserver_api_key_valid_id(id) || !value || !*value ||
      strlen(value)>KEY_LIMIT) {
      g_set_error_literal(error,G_FILE_ERROR,G_FILE_ERROR_INVAL,
                          "Invalid provider ID or API key length");
      return FALSE;
   }
   GKeyFile *keys=load(error);
   if(!keys)return FALSE;
   g_key_file_set_string(keys,GROUP,id,value);
   gboolean ok=save(keys,error);
   g_key_file_unref(keys);
   return ok;
}
gboolean rrserver_api_key_remove(const char *id,GError **error) {
   if(!rrserver_api_key_valid_id(id)) {
      g_set_error_literal(error,G_FILE_ERROR,G_FILE_ERROR_INVAL,
                          "Invalid provider ID");return FALSE;
   }
   GKeyFile *keys=load(error);
   if(!keys)return FALSE;
   (void)g_key_file_remove_key(keys,GROUP,id,NULL);
   gboolean ok=save(keys,error);
   g_key_file_unref(keys);
   return ok;
}
