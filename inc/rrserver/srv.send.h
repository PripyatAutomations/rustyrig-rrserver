/* Private conversation replies; never broadcast. SPDX-License-Identifier: GPL-2.0-only */
#ifndef RR_SERVER_SEND_H
#define RR_SERVER_SEND_H
#include <librrprotocol/rrprotocol.h>
/* Catalog pages are retryable: don't enqueue more data into a saturated
 * reliable-control transport. Caller should stop this page; the client
 * retries missing chunks without losing its authenticated session. */
bool rrserver_directory_chunk_ready(rrconn_t *client);
/* Reliable control messages are drained in FIFO order by server.poll.
 * Session teardown frees their private queue before rrconn_t is released. */
void rrserver_send_pending_poll(const char *event, const char *data, rrconn_t *client, void *user);
void rrserver_send_pending_closed(const char *event, const char *data, rrconn_t *client, void *user);
bool rrserver_send_target_error(rrconn_t *client, const char *target, const char *format, ...) __attribute__((format(printf, 3, 4)));
bool rrserver_send_target_notice(rrconn_t *client, const char *target, const char *format, ...) __attribute__((format(printf, 3, 4)));
#endif
