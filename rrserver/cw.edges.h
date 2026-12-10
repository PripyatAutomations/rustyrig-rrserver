// SPDX-License-Identifier: GPL-2.0-only
/* Bounded timestamped Boolean transitions. No allocation or TX authority. */
#ifndef RR_CW_EDGES_H
#define RR_CW_EDGES_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define RR_CW_EDGE_CAP 64u
#define RR_CW_EDGE_DELAY_US INT64_C(50000)
#define RR_CW_EDGE_LATE_US INT64_C(10000)

typedef struct {
   int64_t at_us;
   bool high;
} rr_cw_edge_t;

typedef struct {
   uint64_t graph, epoch, seq;
} rr_cw_edge_cursor_t;

typedef struct {
   bool valid, resync, high;
   int64_t observed_us;
   unsigned count;
   rr_cw_edge_t edges[RR_CW_EDGE_CAP];
} rr_cw_edge_batch_t;

typedef struct {
   uint64_t epoch, seq;
   bool known, high;
   rr_cw_edge_t edges[RR_CW_EDGE_CAP];
} rr_cw_edge_history_t;

static inline void rr_cw_edge_history_reset(rr_cw_edge_history_t *h, uint64_t epoch) {
   *h = (rr_cw_edge_history_t){.epoch = epoch};
}

static inline void rr_cw_edge_history_observe(rr_cw_edge_history_t *h, int64_t at_us, bool high) {
   if (h->known && h->high == high) {
      return;
   }
   h->edges[h->seq % RR_CW_EDGE_CAP] = (rr_cw_edge_t){.at_us = at_us, .high = high};
   ++h->seq;
   h->known = true;
   h->high = high;
}

/* A first read, graph change or overwrite returns only a baseline.
 * Never replay history from before authorization or across a rewire. */
static inline void rr_cw_edge_history_read(const rr_cw_edge_history_t *h, uint64_t graph,
   int64_t observed_us, rr_cw_edge_cursor_t *cursor, rr_cw_edge_batch_t *batch) {
   *batch = (rr_cw_edge_batch_t){.valid = h->known, .high = h->high, .observed_us = observed_us};
   if (!h->known) {
      *cursor = (rr_cw_edge_cursor_t){0};
      return;
   }
   if (cursor->graph != graph || cursor->epoch != h->epoch ||
       cursor->seq > h->seq || h->seq - cursor->seq > RR_CW_EDGE_CAP) {
      batch->resync = true;
   } else {
      for (uint64_t i = cursor->seq; i < h->seq; ++i) {
         batch->edges[batch->count++] = h->edges[i % RR_CW_EDGE_CAP];
      }
   }
   *cursor = (rr_cw_edge_cursor_t){.graph = graph, .epoch = h->epoch, .seq = h->seq};
}
#endif
