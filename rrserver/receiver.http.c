// SPDX-License-Identifier: GPL-2.0-only
/* Stable core-facing interface to the optional shared HTTPS fetch worker. */
#include <rrserver/receiver.http.h>
#include <rrserver/module.optional.h>
#include <string.h>
static rr_receiver_http_fetch_fn worker_fetch;
static rr_receiver_http_error_fn worker_error;
static gsize loaded;

bool rr_receiver_http_available(void) {
   if (g_once_init_enter(&loaded)) {
      void *fetch_symbol = rrserver_optional_module_symbol(
          "rrserver-directory-http.so", "rr_receiver_http_module_fetch");
      _Static_assert(sizeof(worker_fetch) == sizeof(fetch_symbol), "module function pointer size differs");
      if (fetch_symbol) memcpy(&worker_fetch, &fetch_symbol, sizeof(worker_fetch));
      if (worker_fetch) {
         void *error_symbol = rrserver_optional_module_symbol(
             "rrserver-directory-http.so", "rr_receiver_http_module_error");
         _Static_assert(sizeof(worker_error) == sizeof(error_symbol), "module function pointer size differs");
         if (error_symbol) memcpy(&worker_error, &error_symbol, sizeof(worker_error));
      }
      g_once_init_leave(&loaded, 1);
   }
   return worker_fetch != NULL;
}
int rr_receiver_http_fetch(const char *url, const char *etag, const char *modified,
                           gint *cancelled, char **body, size_t *length, long *status) {
   if (!rr_receiver_http_available())
      return RR_RECEIVER_HTTP_UNAVAILABLE;
   return worker_fetch(url, etag, modified, cancelled, body, length, status);
}
const char *rr_receiver_http_error(int code) {
   return worker_error ? worker_error(code) : "optional directory HTTP worker unavailable";
}
