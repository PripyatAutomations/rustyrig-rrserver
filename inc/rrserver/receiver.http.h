// SPDX-License-Identifier: GPL-2.0-only
#ifndef RR_SERVER_RECEIVER_HTTP_H
#define RR_SERVER_RECEIVER_HTTP_H
#include <glib.h>
#include <stdbool.h>
#include <stddef.h>
/* Numeric results match CURLcode for compatibility with existing catalog
 * status telemetry, but the daemon does not include or link libcurl. */
#define RR_RECEIVER_HTTP_OK 0
#define RR_RECEIVER_HTTP_UNAVAILABLE 2
typedef int (*rr_receiver_http_fetch_fn)(const char *url, const char *etag,
                                        const char *modified, gint *cancelled,
                                        char **body, size_t *length, long *status);
typedef const char *(*rr_receiver_http_error_fn)(int code);
bool rr_receiver_http_available(void);
int rr_receiver_http_fetch(const char *url, const char *etag, const char *modified,
                           gint *cancelled, char **body, size_t *length,
                           long *status);
const char *rr_receiver_http_error(int code);
#endif
