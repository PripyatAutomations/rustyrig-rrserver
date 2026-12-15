// SPDX-License-Identifier: GPL-2.0-only
/* One bounded XML-RPC HTTP/1.0 request per worker operation.
 * No external curl dependency. Never called from rrserver's main loop. */
#include "flrig.transport.h"
#include <gio/gio.h>
#include <glib.h>
#include <string.h>
#include <stdlib.h>
#define FLRIG_HTTP_MAX (1024 * 1024)

bool rr_flrig_transport_call(rr_flrig_transport_t *t, const char *method,
                             const rr_flrig_xml_value_t *args, size_t count,
                             rr_flrig_xml_value_t *result, char **error) {
   if (error) *error = NULL;
   if (result) *result = (rr_flrig_xml_value_t){0};
   if (!t || !t->host || !*t->host || !t->port || !t->codec ||
       !t->codec->encode || !t->codec->decode || !result) return false;

   size_t body_length = 0;
   char *body = t->codec->encode(method, args, count, &body_length);
   if (!body || body_length > FLRIG_HTTP_MAX) {
      g_free(body);
      if (error) *error = g_strdup("Cannot encode XML-RPC request");
      return false;
   }
   GSocketClient *client = g_socket_client_new();
   /* CAT must connect to the configured rig endpoint directly, never
    * inherit a desktop SOCKS/HTTP proxy environment. */
   g_socket_client_set_enable_proxy(client, FALSE);
   g_socket_client_set_timeout(client, MAX(1u, (t->timeout_ms + 999u) / 1000u));
   GError *gerr = NULL;
   GSocketConnection *conn = g_socket_client_connect_to_host(client, t->host, t->port,
                                                              NULL, &gerr);
   bool ok = false;
   if (!conn) goto done;
   /* Also bound reads after TCP has connected. */
   g_socket_set_timeout(g_socket_connection_get_socket(conn),
                        MAX(1u, (t->timeout_ms + 999u) / 1000u));
   GString *req = g_string_new(NULL);
   g_string_append_printf(req,
      "POST /RPC2 HTTP/1.0\r\nHost: %s:%u\r\nContent-Type: text/xml\r\n"
      "Content-Length: %zu\r\nConnection: close\r\n\r\n",
      t->host, (unsigned)t->port, body_length);
   g_string_append_len(req, body, body_length);
   gsize written = 0;
   GOutputStream *output = g_io_stream_get_output_stream(G_IO_STREAM(conn));
   if (!g_output_stream_write_all(output, req->str, req->len, &written, NULL, &gerr) ||
       written != req->len || !g_output_stream_flush(output, NULL, &gerr)) {
      g_string_free(req, TRUE);
      goto close_conn;
   }
   g_string_free(req, TRUE);

   GString *reply = g_string_new(NULL);
   char buffer[8192];
   size_t expected = 0, header_size = 0;
   bool have_header = false;
   while (reply->len < FLRIG_HTTP_MAX) {
      gssize n = g_input_stream_read(g_io_stream_get_input_stream(G_IO_STREAM(conn)),
                                     buffer, MIN(sizeof(buffer), FLRIG_HTTP_MAX - reply->len),
                                     NULL, &gerr);
      if (n < 0) break;
      if (n == 0) break;
      g_string_append_len(reply, buffer, n);
      if (!have_header) {
         const char *marker = strstr(reply->str, "\r\n\r\n");
         if (marker) {
            header_size = (size_t)(marker - reply->str) + 4u;
            have_header = true;
            /* Check the status line, never an incidental "200" in headers
             * or the XML body. */
            const char *status_code = strchr(reply->str, ' ');
            if (strncmp(reply->str, "HTTP/1.", 7) || !status_code ||
                strncmp(status_code, " 200 ", 5)) break;
            const char *p = reply->str;
            while (p < reply->str + header_size) {
               const char *line_end = strstr(p, "\r\n");
               if (!line_end || line_end >= reply->str + header_size) break;
               if (g_ascii_strncasecmp(p, "Content-Length:", 15) == 0) {
                  char *end = NULL;
                  guint64 nbytes = g_ascii_strtoull(p + 15, &end, 10);
                  if (end > p + 15 && (end == line_end || (*end == '\r')) &&
                      nbytes <= FLRIG_HTTP_MAX - header_size)
                     expected = (size_t)nbytes;
               }
               p = line_end + 2;
            }
         }
      }
      if (have_header && expected && reply->len - header_size >= expected) break;
   }
   if (have_header && reply->len > header_size &&
       (!expected || reply->len - header_size >= expected)) {
      size_t xml_length = expected ? expected : reply->len - header_size;
      ok = t->codec->decode(reply->str + header_size, xml_length, result, error);
   }
   if (!ok && error && !*error)
      *error = g_strdup("Invalid or incomplete flrig XML-RPC HTTP response");
   g_string_free(reply, TRUE);
close_conn:
   g_io_stream_close(G_IO_STREAM(conn), NULL, NULL);
   g_object_unref(conn);
done:
   if (gerr) {
      if (error && !*error) *error = g_strdup(gerr->message);
      g_clear_error(&gerr);
   }
   g_object_unref(client);
   g_free(body);
   return ok;
}
