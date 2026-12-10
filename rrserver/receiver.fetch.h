// SPDX-License-Identifier: GPL-2.0-only
#ifndef RR_RECEIVER_FETCH_H
#define RR_RECEIVER_FETCH_H
#include <curl/curl.h>
#include <glib.h>

/* Drive a single existing easy handle with a cancellable multi loop.
 * The worker owns both handles; the server thread only sets the atomic flag.
 * Retain the configured connect and transfer timeouts during normal use. */
static inline CURLcode rr_receiver_fetch_perform(CURL *easy, gint *cancelled) {
   if (g_atomic_int_get(cancelled)) {
      return CURLE_ABORTED_BY_CALLBACK;
   }
   CURLM *multi = curl_multi_init();
   if (!multi) {
      return CURLE_OUT_OF_MEMORY;
   }
   CURLcode result = CURLE_FAILED_INIT;
   if (curl_multi_add_handle(multi, easy) == CURLM_OK) {
      int running = 0;
      do {
         if (g_atomic_int_get(cancelled)) {
            result = CURLE_ABORTED_BY_CALLBACK;
            break;
         }
         if (curl_multi_perform(multi, &running) != CURLM_OK) {
            result = CURLE_RECV_ERROR;
            break;
         }
         if (!running) {
            CURLMsg *message;
            int remaining;
            while ((message = curl_multi_info_read(multi, &remaining))) {
               if (message->msg == CURLMSG_DONE && message->easy_handle == easy) {
                  result = message->data.result;
                  break;
               }
            }
            break;
         }
         if (curl_multi_poll(multi, NULL, 0, 100, NULL) != CURLM_OK) {
            result = CURLE_RECV_ERROR;
            break;
         }
      } while (running);
      curl_multi_remove_handle(multi, easy);
   }
   curl_multi_cleanup(multi);
   return result;
}
#endif
