// SPDX-License-Identifier: GPL-2.0-only
/* Optional directory HTTP entry point backed by the RustyAxe HTTP API.
 * Provider parsing and last-good snapshots remain in rrserver. */
#include <rrserver/receiver.http.h>
#include <librustyaxe/http.client.h>
#include <librustyaxe/core.h>
#include <glib.h>
#include <string.h>

int rr_receiver_http_module_fetch(const char *url, const char *etag, const char *modified,
                                  gint *cancelled, char **body, size_t *length, long *status) {
   if (!url || !g_str_has_prefix(url, "https://") || !cancelled || !body || !length || !status)
      return RR_RECEIVER_HTTP_UNAVAILABLE;
   *body = NULL;
   *length = 0;
   *status = 0;
   rr_http_request_t req = {
      .url = url,
      .user_agent = "RustyRig Server SDR Catalog",
      .if_none_match = etag && *etag ? etag : NULL,
      .if_modified_since = (!etag || !*etag) ? modified : NULL,
      .proxy = "", /* Public catalog fetches must not inherit process proxy. */
      .connect_timeout_ms = 8000,
      .timeout_ms = 25000,
      .max_body = 8u * 1024u * 1024u,
      .cancelled = cancelled
   };
   rr_http_response_t res = {0};
   bool success = rr_http_perform(&req, &res);
   *status = res.status;
   int result = success ? RR_RECEIVER_HTTP_OK :
                (res.transport_code ? res.transport_code : RR_RECEIVER_HTTP_UNAVAILABLE);
   if (!success) {
      Log(LOG_WARN, "receiver.directory", "HTTPS transport failed: %s",
          res.error ? res.error : "HTTP provider unavailable");
   } else {
      *length = res.length;
      *body = g_steal_pointer(&res.body);
   }
   rr_http_response_clear(&res);
   return result;
}
const char *rr_receiver_http_module_error(int code) {
   if (code == RR_RECEIVER_HTTP_OK) return "OK";
   if (code == RR_RECEIVER_HTTP_UNAVAILABLE) return "HTTP backend unavailable";
   return "HTTP transport error (see provider log)";
}
