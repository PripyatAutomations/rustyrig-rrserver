// SPDX-License-Identifier: GPL-2.0-only
/* Stable core-facing interface to the optional shared HTTPS fetch worker. */
#include <rrserver/receiver.http.h>
#include <rrserver/module.optional.h>
static rr_receiver_http_fetch_fn worker_fetch;
static rr_receiver_http_error_fn worker_error;
static gsize loaded;

bool rr_receiver_http_available(void) {
   if (g_once_init_enter(&loaded)) {
      worker_fetch = (rr_receiver_http_fetch_fn)rrserver_optional_module_symbol(
          "rrserver-directory-http.so", "rr_receiver_http_module_fetch");
      if (worker_fetch)
         worker_error = (rr_receiver_http_error_fn)rrserver_optional_module_symbol(
             "rrserver-directory-http.so", "rr_receiver_http_module_error");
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
