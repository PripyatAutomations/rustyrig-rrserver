// SPDX-License-Identifier: GPL-2.0-only
/* Optional directory HTTP entry point backed by the RustyAxe HTTP API.
 * Provider parsing and last-good snapshots remain in rrserver. */
#include <rrserver/receiver.http.h>
#include <librustyaxe/http.client.h>
#include <librustyaxe/core.h>
#include <glib.h>
#include <string.h>
#include "build_config.h"
/* Keep the public SDR client identity identical across Kiwi and
 * directory HTTP requests; identify the build target, not user details. */
#if defined(__x86_64__) || defined(_M_X64)
#define RR_SDR_CPU "x86_64"
#elif defined(__aarch64__) || defined(_M_ARM64)
#define RR_SDR_CPU "aarch64"
#elif defined(__i386__) || defined(_M_IX86)
#define RR_SDR_CPU "i386"
#elif defined(__arm__) || defined(_M_ARM)
#define RR_SDR_CPU "arm"
#elif defined(__riscv) && (__riscv_xlen == 64)
#define RR_SDR_CPU "riscv64"
#elif defined(__powerpc64__)
#define RR_SDR_CPU "ppc64"
#else
#define RR_SDR_CPU "unknown-cpu"
#endif
#define RR_SDR_USER_AGENT "Rustyrig Remote " VERSION " on " RR_SDR_CPU ". https://github.com/PripyatAutomations/rustyrig-fw"


int rr_receiver_http_module_fetch(const char *url, const char *etag, const char *modified,
                                  gint *cancelled, char **body, size_t *length, long *status) {
   if (!url || !g_str_has_prefix(url, "https://") || !cancelled || !body || !length || !status)
      return RR_RECEIVER_HTTP_UNAVAILABLE;
   *body = NULL;
   *length = 0;
   *status = 0;
   rr_http_request_t req = {
      .url = url,
      .user_agent = RR_SDR_USER_AGENT,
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
