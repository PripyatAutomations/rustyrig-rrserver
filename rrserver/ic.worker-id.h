// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_IC_WORKER_ID_H
#define RRSERVER_IC_WORKER_ID_H
#include <glib.h>
#include <stdbool.h>
#include <string.h>

/* A published Complex Block definition can have many independent instances.
 * The worker identity is derived ONLY from the complete instance path, never
 * the reusable definition ID or its display label. Do not truncate long
 * nested paths: that would make two instances share DSP state.
 * Caller provides an 80-byte output buffer. */
static inline void rrserver_ic_processor_name(const char *path, char out[80]) {
   bool plain = path && *path && strlen(path) < 59;
   for (const unsigned char *p = (const unsigned char *)path;
        plain && *p; p++)
      if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-' && *p != '.')
         plain = false;
   if (plain) {
      g_snprintf(out, 80, "proc.%s", path);
   } else {
      gchar *digest = g_compute_checksum_for_string(
         G_CHECKSUM_SHA256, path ? path : "", -1);
      g_snprintf(out, 80, "proc.ic_%.*s", 32,
                 digest ? digest : "00000000");
      g_free(digest);
   }
}
#endif
