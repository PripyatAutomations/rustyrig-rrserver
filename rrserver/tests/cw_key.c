// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdarg.h>
#include <stdatomic.h>
#define ioctl rr_cw_mock_ioctl
#include "../cw.key.h"
#undef ioctl

static atomic_int modem_bits;
static atomic_bool fail_high;

int rr_cw_mock_ioctl(int fd, unsigned long request, ...) {
   (void)fd;
   va_list ap;
   va_start(ap, request);
   int *bits = va_arg(ap, int *);
   va_end(ap);
   switch (request) {
      case TIOCMBIS:
         if (atomic_load(&fail_high)) {
            return -1;
         }
         atomic_fetch_or(&modem_bits, *bits);
         return 0;
      case TIOCMBIC:
         atomic_fetch_and(&modem_bits, ~*bits);
         return 0;
      case TIOCMGET:
         *bits = atomic_load(&modem_bits);
         return 0;
      default:
         return -1;
   }
}

static void wait_level(bool high) {
   int64_t until = rr_cw_key_now() + 500000;
   while (!!(atomic_load(&modem_bits) & TIOCM_DTR) != high) {
      assert(rr_cw_key_now() < until);
      usleep(1000);
   }
}

static void test_watchdog(void) {
   rr_cw_key_t *key = calloc(1, sizeof(*key));
   assert(key);
   key->fd = -1; /* mock ioctl; no physical serial device */
   key->bit = TIOCM_DTR;
   key->known = true;
   assert(!pthread_mutex_init(&key->mutex, NULL));
   pthread_condattr_t attr;
   assert(!pthread_condattr_init(&attr));
   assert(!pthread_condattr_setclock(&attr, CLOCK_MONOTONIC));
   assert(!pthread_cond_init(&key->cond, &attr));
   pthread_condattr_destroy(&attr);
   assert(!pthread_create(&key->thread, NULL, rr_cw_key_watch, key));

   assert(!rr_cw_key_grant(key));
   assert(rr_cw_key_prepare(key));
   assert(rr_cw_key_selected(key));
   assert(rr_cw_key_grant(key));
   assert(rr_cw_key_granted(key));
   rr_cw_key_cat_health(key, false);
   assert(!rr_cw_key_granted(key));
   assert(!rr_cw_key_grant(key));
   rr_cw_key_cat_health(key, true);
   assert(!rr_cw_key_grant(key));
   rr_cw_key_finish(key);
   assert(!rr_cw_key_selected(key));

   rr_cw_key_arm(key);
   rr_cw_key_sample(key, true, false);
   rr_cw_key_sample(key, true, true);
   wait_level(true);
   wait_level(false); /* independent timeout; no more graph samples */
   rr_cw_key_sample(key, true, true);
   usleep(20000);
   assert(!atomic_load(&modem_bits));
   rr_cw_key_sample(key, true, false);
   rr_cw_key_sample(key, true, true);
   wait_level(true);
   rr_cw_key_disarm(key);
   wait_level(false);

   rr_cw_key_arm(key);
   rr_cw_key_sample(key, true, false);
   atomic_store(&fail_high, true);
   rr_cw_key_sample(key, true, true);
   int64_t until = rr_cw_key_now() + 500000;
   while (!rr_cw_key_fault_once(key)) {
      assert(rr_cw_key_now() < until);
      usleep(1000);
   }
   assert(!rr_cw_key_fault_once(key));
   assert(!atomic_load(&modem_bits));
   atomic_store(&fail_high, false);
   rr_cw_key_arm(key);
   rr_cw_key_sample(key, true, false);
   rr_cw_key_sample(key, true, true);
   usleep(20000);
   assert(!atomic_load(&modem_bits));
   assert(rr_cw_key_close(key));
}

static void test_timed_edges(void) {
   rr_cw_edge_history_t h = {0};
   rr_cw_edge_cursor_t cursor = {0};
   rr_cw_edge_batch_t batch;
   rr_cw_key_t key = {.armed = true};
   rr_cw_edge_history_reset(&h, 1);
   rr_cw_edge_history_observe(&h, 1000000, false);
   rr_cw_edge_history_read(&h, 1, 1000000, &cursor, &batch);
   assert(batch.resync && batch.valid && !batch.high && !batch.count);
   assert(rr_cw_key_accept_edges(&key, &batch, 1000000));
   rr_cw_edge_history_observe(&h, 1010000, true);
   rr_cw_edge_history_observe(&h, 1030000, false);
   rr_cw_edge_history_read(&h, 1, 1040000, &cursor, &batch);
   assert(!batch.resync && batch.count == 2);
   assert(rr_cw_key_accept_edges(&key, &batch, 1040000));
   rr_cw_key_run_edge(&key, 1059999);
   assert(!key.request);
   rr_cw_key_run_edge(&key, 1060000);
   assert(key.request);
   rr_cw_key_run_edge(&key, 1080000);
   assert(!key.request && !key.edge_count);

   /* A lost deadline cannot replay a mark or compress two edges. */
   rr_cw_edge_history_observe(&h, 1050000, true);
   rr_cw_edge_history_observe(&h, 1060000, false);
   rr_cw_edge_history_read(&h, 1, 1070000, &cursor, &batch);
   assert(rr_cw_key_accept_edges(&key, &batch, 1070000));
   rr_cw_key_run_edge(&key, 1110000);
   assert(!key.request && key.resync_needed && !key.edge_count);

   rr_cw_edge_history_observe(&h, 1120000, true);
   rr_cw_edge_history_read(&h, 2, 1120000, &cursor, &batch);
   assert(batch.resync && batch.high && !batch.count);
   assert(rr_cw_key_accept_edges(&key, &batch, 1120000));
   assert(!key.ready && !key.request);
   rr_cw_key_expire(&key, 1220000);
   assert(!key.request);
}

int main(void) {
   rr_cw_key_t k = {0};
   rr_cw_key_sample_locked(&k, true, true, 1000);
   assert(!k.request);
   k.armed = true;
   rr_cw_key_sample_locked(&k, true, true, 2000);
   assert(!k.request);
   rr_cw_key_sample_locked(&k, true, false, 3000);
   assert(k.ready && !k.request);
   rr_cw_key_sample_locked(&k, true, true, 4000);
   assert(k.request && k.until == 104000);
   rr_cw_key_sample_locked(&k, true, true, 5000);
   assert(k.request && k.until == 105000);
   rr_cw_key_expire(&k, 105000);
   assert(!k.ready && !k.request);
   rr_cw_key_sample_locked(&k, true, true, 105001);
   assert(!k.request);
   rr_cw_key_sample_locked(&k, true, false, 106000);
   rr_cw_key_sample_locked(&k, true, true, 107000);
   assert(k.request);
   rr_cw_key_sample_locked(&k, false, true, 108000);
   assert(!k.ready && !k.request);
   rr_cw_key_sample_locked(&k, true, false, 109000);
   k.fault = true;
   rr_cw_key_sample_locked(&k, true, true, 110000);
   assert(!k.request);
   assert(!rr_cw_key_open("/dev/null", "invalid", NULL));
   assert(!rr_cw_key_open("/dev/null", "dtr", "/dev/null"));
   test_timed_edges();
   test_watchdog();
   return 0;
}
