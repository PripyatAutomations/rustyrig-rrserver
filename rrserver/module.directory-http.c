// SPDX-License-Identifier: GPL-2.0-only
/* Optional libcurl-only directory transport shared by all catalog providers.
 * Each caller retains its own SQLite cache and applies its own schema rules. */
#include <rrserver/receiver.http.h>
#include "receiver.fetch.h"
#include <curl/curl.h>
#include <string.h>
#define MAX_BODY (8u * 1024u * 1024u)

struct body_sink { char **data; size_t *used; };
static size_t collect(char *ptr, size_t width, size_t count, void *user) {
   struct body_sink *sink = user;
   if (width && count > G_MAXSIZE / width) return 0;
   size_t bytes = width * count;
   if (*sink->used > MAX_BODY || bytes > MAX_BODY - *sink->used) return 0;
   char *next = g_realloc(*sink->data, *sink->used + bytes + 1);
   *sink->data = next;
   memcpy(next + *sink->used, ptr, bytes);
   *sink->used += bytes;
   next[*sink->used] = 0;
   return bytes;
}
int rr_receiver_http_module_fetch(const char *url, const char *etag, const char *modified,
                                  gint *cancelled, char **body, size_t *length, long *status) {
   if (!url || !g_str_has_prefix(url, "https://") || !cancelled || !body || !length || !status)
      return CURLE_URL_MALFORMAT;
   static gsize initialized;
   if (g_once_init_enter(&initialized)) {
      int ok = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK ? 1 : 2;
      g_once_init_leave(&initialized, ok);
   }
   if (initialized != 1) return CURLE_FAILED_INIT;
   CURL *curl = curl_easy_init();
   if (!curl) return CURLE_FAILED_INIT;
   *body = NULL;
   *length = 0;
   *status = 0;
   struct body_sink sink = {body, length};
   struct curl_slist *headers = NULL;
   if (etag && *etag && !strpbrk(etag, "\r\n")) {
      g_autofree char *line = g_strdup_printf("If-None-Match: %s", etag);
      headers = curl_slist_append(headers, line);
   } else if (modified && *modified && !strpbrk(modified, "\r\n")) {
      g_autofree char *line = g_strdup_printf("If-Modified-Since: %s", modified);
      headers = curl_slist_append(headers, line);
   }
   curl_easy_setopt(curl, CURLOPT_URL, url);
   curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
   curl_easy_setopt(curl, CURLOPT_PROXY, "");
   curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
   curl_easy_setopt(curl, CURLOPT_TIMEOUT, 25L);
   curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
   curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
   curl_easy_setopt(curl, CURLOPT_USERAGENT, "RustyRig Server SDR Catalog");
   curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collect);
   curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
#if LIBCURL_VERSION_NUM >= 0x075500
   curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
#else
   curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
#endif
   curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
   int result = rr_receiver_fetch_perform(curl, cancelled);
   curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, status);
   curl_slist_free_all(headers);
   curl_easy_cleanup(curl);
   return result;
}
const char *rr_receiver_http_module_error(int code) {
   return curl_easy_strerror((CURLcode)code);
}
