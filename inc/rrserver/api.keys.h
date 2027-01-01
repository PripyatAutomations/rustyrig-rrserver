// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_API_KEYS_H
#define RRSERVER_API_KEYS_H
#include <glib.h>
/* Per-server private credentials: never included in configuration exports,
 * global catalogs or snapshot payloads. No accessor exposes stored values
 * to an administrative client. */
gboolean rrserver_api_key_valid_id(const char *id);
gchar **rrserver_api_key_list(void);
gboolean rrserver_api_key_present(const char *id);
gboolean rrserver_api_key_set(const char *id,const char *value,GError **error);
gboolean rrserver_api_key_remove(const char *id,GError **error);
gchar *rrserver_api_key_get(const char *id);
gboolean rrserver_api_key_migrate_legacy(void);
#endif
