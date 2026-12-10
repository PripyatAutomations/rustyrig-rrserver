// SPDX-License-Identifier: GPL-2.0-only
// Independent leased straight-key transport. Never share the CAT/PTT port.
#ifndef RR_CW_KEY_H
#define RR_CW_KEY_H
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <strings.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include "cw.edges.h"

#define RR_CW_KEY_LEASE_US INT64_C(100000)
#define RR_CW_CAT_LEASE_US INT64_C(1500000)

typedef struct rr_cw_key {
   pthread_mutex_t mutex;
   pthread_cond_t cond;
   pthread_t thread;
   int fd, bit;
   bool stop, armed, ready, request, known, level, fault, reported;
   bool selected, prepared;
   int64_t until, cat_until;
   bool timed, resync_needed;
   unsigned edge_head, edge_count;
   rr_cw_edge_t edges[RR_CW_EDGE_CAP];
   rr_cw_edge_cursor_t cursor; /* Main-thread consumer only. */
} rr_cw_key_t;

static inline int64_t rr_cw_key_now(void) {
   struct timespec ts;
   if (clock_gettime(CLOCK_MONOTONIC, &ts)) {
      return -1;
   }
   return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static inline void rr_cw_key_clear_edges(rr_cw_key_t *k) {
   k->edge_head = k->edge_count = 0;
   k->ready = k->request = false;
   k->resync_needed = true;
}

static inline void rr_cw_key_expire(rr_cw_key_t *k, int64_t now) {
   if (k->prepared && (now < 0 || now >= k->cat_until)) {
      k->prepared = k->armed = false;
      rr_cw_key_clear_edges(k);
   }
   if ((k->request || (k->timed && (k->ready || k->edge_count))) &&
       (now < 0 || now >= k->until)) {
      rr_cw_key_clear_edges(k);
   }
}

/* Invalid input or expiry requires a fresh valid low before key-down. */
static inline void rr_cw_key_sample_locked(rr_cw_key_t *k, bool valid, bool high, int64_t now) {
   rr_cw_key_expire(k, now);
   k->timed = false;
   k->edge_head = k->edge_count = 0;
   if (!k->armed || k->fault || !valid || now < 0) {
      k->ready = k->request = false;
   } else if (!high) {
      k->ready = true;
      k->request = false;
   } else if (k->ready) {
      k->request = true;
      k->until = now + RR_CW_KEY_LEASE_US;
   }
}

static inline bool rr_cw_key_write(int fd, int bit, bool high) {
   int bits = bit, actual = 0;
   return ioctl(fd, high ? TIOCMBIS : TIOCMBIC, &bits) == 0 &&
          ioctl(fd, TIOCMGET, &actual) == 0 &&
          ((actual & bit) != 0) == high;
}

/* Under mutex: never compress overdue marks into a burst of writes. */
static inline void rr_cw_key_run_edge(rr_cw_key_t *k, int64_t now) {
   if (!k->edge_count) {
      return;
   }
   if (!k->armed || k->fault || now < 0) {
      rr_cw_key_clear_edges(k);
      return;
   }
   rr_cw_edge_t e = k->edges[k->edge_head];
   if (e.at_us > now) {
      return;
   }
   unsigned next = (k->edge_head + 1) % RR_CW_EDGE_CAP;
   if (now - e.at_us > RR_CW_EDGE_LATE_US ||
       (k->edge_count > 1 && k->edges[next].at_us <= now)) {
      rr_cw_key_clear_edges(k);
      return;
   }
   k->edge_head = next;
   --k->edge_count;
   if (!e.high) {
      k->ready = true;
      k->request = false;
   } else if (k->ready) {
      k->request = true;
   }
}

/* Under mutex; lease is based on producer freshness, not polling time. */
static inline bool rr_cw_key_accept_edges(rr_cw_key_t *k, const rr_cw_edge_batch_t *b, int64_t now) {
   rr_cw_key_expire(k, now);
   k->timed = true;
   if (!k->armed || k->fault || !b->valid || now < 0 || b->observed_us <= 0 ||
       b->observed_us > now || now - b->observed_us >= RR_CW_KEY_LEASE_US ||
       b->count > RR_CW_EDGE_CAP) {
      rr_cw_key_clear_edges(k);
      return false;
   }
   k->until = b->observed_us + RR_CW_KEY_LEASE_US;
   if (b->resync || k->resync_needed) {
      rr_cw_key_clear_edges(k);
      k->ready = !b->high;
      k->resync_needed = false;
      return true;
   }
   if (b->count > RR_CW_EDGE_CAP - k->edge_count) {
      rr_cw_key_clear_edges(k);
      return false;
   }
   int64_t last = k->edge_count ? k->edges[(k->edge_head + k->edge_count - 1) % RR_CW_EDGE_CAP].at_us : 0;
   for (unsigned i = 0; i < b->count; ++i) {
      rr_cw_edge_t e = b->edges[i];
      if (e.at_us <= 0 || e.at_us > b->observed_us + 40000 ||
          e.at_us > INT64_MAX - RR_CW_EDGE_DELAY_US) {
         rr_cw_key_clear_edges(k);
         return false;
      }
      e.at_us += RR_CW_EDGE_DELAY_US;
      if (e.at_us <= now || e.at_us <= last) {
         rr_cw_key_clear_edges(k);
         return false;
      }
      k->edges[(k->edge_head + k->edge_count++) % RR_CW_EDGE_CAP] = e;
      last = e.at_us;
   }
   return true;
}

/* Independent of CAT and main-loop scheduling; no CAT I/O in this thread. */
static inline void *rr_cw_key_watch(void *arg) {
   rr_cw_key_t *k = arg;
   pthread_mutex_lock(&k->mutex);
   while (!k->stop) {
      int64_t now = rr_cw_key_now();
      rr_cw_key_expire(k, now);
      rr_cw_key_run_edge(k, now);
      bool high = k->armed && k->request && !k->fault;
      if (!k->known || k->level != high) {
         k->known = rr_cw_key_write(k->fd, k->bit, high);
         if (k->known) {
            k->level = high;
         } else {
            k->fault = true;
            k->prepared = k->armed = false;
            rr_cw_key_clear_edges(k);
            k->known = rr_cw_key_write(k->fd, k->bit, false);
            k->level = false;
         }
      }
      if (now < 0) {
         k->fault = true;
         k->prepared = k->armed = false;
         rr_cw_key_clear_edges(k);
         k->known = rr_cw_key_write(k->fd, k->bit, false);
         k->level = false;
         pthread_cond_wait(&k->cond, &k->mutex);
      } else if (k->prepared || k->request || k->edge_count || (k->timed && k->ready) || !k->known) {
         int64_t due = (k->request || k->edge_count || (k->timed && k->ready)) ?
            k->until : k->prepared ? k->cat_until : now + 50000;
         if (k->edge_count && k->edges[k->edge_head].at_us < due) {
            due = k->edges[k->edge_head].at_us;
         }
         if (k->prepared && k->cat_until < due) {
            due = k->cat_until;
         }
         if (!k->known && now + 50000 < due) {
            due = now + 50000;
         }
         struct timespec ts = {.tv_sec = due / 1000000, .tv_nsec = (due % 1000000) * 1000};
         pthread_cond_timedwait(&k->cond, &k->mutex, &ts);
      } else {
         pthread_cond_wait(&k->cond, &k->mutex);
      }
   }
   k->known = rr_cw_key_write(k->fd, k->bit, false);
   k->level = false;
   pthread_mutex_unlock(&k->mutex);
   return NULL;
}

static inline bool rr_cw_key_same_device(const struct stat *key, const char *cat) {
   struct stat st;
   return cat && !stat(cat, &st) && S_ISCHR(st.st_mode) && key->st_rdev == st.st_rdev;
}

static inline rr_cw_key_t *rr_cw_key_open(const char *device, const char *line, const char *cat) {
   if (!device || !*device || !line || (strcasecmp(line, "dtr") && strcasecmp(line, "rts"))) {
      return NULL;
   }
   struct stat st;
   if (stat(device, &st) || !S_ISCHR(st.st_mode) || rr_cw_key_same_device(&st, cat)) {
      return NULL;
   }
   int fd = open(device, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
   if (fd < 0) {
      return NULL;
   }
   struct termios tty;
   int both = TIOCM_DTR | TIOCM_RTS;
   int bit = !strcasecmp(line, "dtr") ? TIOCM_DTR : TIOCM_RTS;
   if (fstat(fd, &st) || !S_ISCHR(st.st_mode) || rr_cw_key_same_device(&st, cat) ||
       flock(fd, LOCK_EX | LOCK_NB) || ioctl(fd, TIOCEXCL) ||
       ioctl(fd, TIOCMBIC, &both) || tcgetattr(fd, &tty)) {
      close(fd);
      return NULL;
   }
   tty.c_cflag &= ~CRTSCTS;
   tty.c_cflag |= CLOCAL | HUPCL;
   if (tcsetattr(fd, TCSANOW, &tty) || ioctl(fd, TIOCMBIC, &both) || !rr_cw_key_write(fd, bit, false)) {
      close(fd);
      return NULL;
   }
   rr_cw_key_t *k = calloc(1, sizeof(*k));
   if (!k) {
      close(fd);
      return NULL;
   }
   k->fd = fd;
   k->bit = bit;
   k->known = true;
   if (pthread_mutex_init(&k->mutex, NULL)) {
      goto fail;
   }
   pthread_condattr_t attr;
   if (pthread_condattr_init(&attr)) {
      goto fail_mutex;
   }
   int rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
   if (!rc) {
      rc = pthread_cond_init(&k->cond, &attr);
   }
   pthread_condattr_destroy(&attr);
   if (rc) {
      goto fail_mutex;
   }
   if (pthread_create(&k->thread, NULL, rr_cw_key_watch, k)) {
      pthread_cond_destroy(&k->cond);
      goto fail_mutex;
   }
   return k;
fail_mutex:
   pthread_mutex_destroy(&k->mutex);
fail:
   close(fd);
   free(k);
   return NULL;
}

static inline void rr_cw_key_arm(rr_cw_key_t *k) {
   if (k) {
      pthread_mutex_lock(&k->mutex);
      if (!k->fault && !k->armed) {
         k->armed = true;
         k->ready = k->request = false;
      }
      pthread_cond_signal(&k->cond);
      pthread_mutex_unlock(&k->mutex);
   }
}

static inline void rr_cw_key_disarm(rr_cw_key_t *k) {
   if (k) {
      pthread_mutex_lock(&k->mutex);
      k->prepared = k->armed = false;
      rr_cw_key_clear_edges(k);
      pthread_cond_signal(&k->cond);
      pthread_mutex_unlock(&k->mutex);
   }
}

/* The CAT worker prepares a path; only the main-thread TX grant arms it. */
static inline bool rr_cw_key_prepare(rr_cw_key_t *k) {
   if (!k) {
      return false;
   }
   pthread_mutex_lock(&k->mutex);
   int64_t now = rr_cw_key_now();
   rr_cw_key_expire(k, now);
   bool ok = now >= 0 && !k->selected && !k->fault && k->known && !k->level;
   if (ok) {
      k->selected = k->prepared = true;
      k->armed = false;
      rr_cw_key_clear_edges(k);
      k->cat_until = now + RR_CW_CAT_LEASE_US;
      pthread_cond_signal(&k->cond);
   }
   pthread_mutex_unlock(&k->mutex);
   return ok;
}

static inline bool rr_cw_key_selected(rr_cw_key_t *k) {
   if (!k) {
      return false;
   }
   pthread_mutex_lock(&k->mutex);
   bool selected = k->selected;
   pthread_mutex_unlock(&k->mutex);
   return selected;
}

static inline bool rr_cw_key_grant(rr_cw_key_t *k) {
   if (!k) {
      return false;
   }
   pthread_mutex_lock(&k->mutex);
   rr_cw_key_expire(k, rr_cw_key_now());
   bool ok = k->selected && k->prepared && !k->fault && k->known && !k->level;
   if (ok) {
      k->armed = true;
      rr_cw_key_clear_edges(k);
      k->cursor = (rr_cw_edge_cursor_t){0};
      pthread_cond_signal(&k->cond);
   }
   pthread_mutex_unlock(&k->mutex);
   return ok;
}

static inline bool rr_cw_key_granted(rr_cw_key_t *k) {
   if (!k) {
      return false;
   }
   pthread_mutex_lock(&k->mutex);
   rr_cw_key_expire(k, rr_cw_key_now());
   bool ok = k->selected && k->prepared && k->armed && !k->fault;
   pthread_mutex_unlock(&k->mutex);
   return ok;
}

/* Never resurrect an expired or revoked authorization. */
static inline void rr_cw_key_cat_health(rr_cw_key_t *k, bool healthy) {
   if (!k) {
      return;
   }
   pthread_mutex_lock(&k->mutex);
   int64_t now = rr_cw_key_now();
   rr_cw_key_expire(k, now);
   if (!healthy || now < 0) {
      k->prepared = k->armed = false;
      rr_cw_key_clear_edges(k);
   } else if (k->prepared) {
      k->cat_until = now + RR_CW_CAT_LEASE_US;
   }
   pthread_cond_signal(&k->cond);
   pthread_mutex_unlock(&k->mutex);
}

static inline void rr_cw_key_finish(rr_cw_key_t *k) {
   if (!k) {
      return;
   }
   pthread_mutex_lock(&k->mutex);
   k->selected = k->prepared = k->armed = false;
   rr_cw_key_clear_edges(k);
   pthread_cond_signal(&k->cond);
   pthread_mutex_unlock(&k->mutex);
}

static inline bool rr_cw_key_submit_edges(rr_cw_key_t *k, const rr_cw_edge_batch_t *b) {
   if (!k || !b) {
      return false;
   }
   pthread_mutex_lock(&k->mutex);
   bool ok = rr_cw_key_accept_edges(k, b, rr_cw_key_now());
   pthread_cond_signal(&k->cond);
   pthread_mutex_unlock(&k->mutex);
   return ok;
}

static inline void rr_cw_key_sample(rr_cw_key_t *k, bool valid, bool high) {
   if (k) {
      pthread_mutex_lock(&k->mutex);
      rr_cw_key_sample_locked(k, valid, high, rr_cw_key_now());
      pthread_cond_signal(&k->cond);
      pthread_mutex_unlock(&k->mutex);
   }
}

static inline bool rr_cw_key_fault_once(rr_cw_key_t *k) {
   if (!k) {
      return false;
   }
   pthread_mutex_lock(&k->mutex);
   bool report = k->fault && !k->reported;
   k->reported |= report;
   pthread_mutex_unlock(&k->mutex);
   return report;
}

static inline bool rr_cw_key_close(rr_cw_key_t *k) {
   if (!k) {
      return true;
   }
   pthread_mutex_lock(&k->mutex);
   k->stop = true;
   k->armed = k->ready = k->request = false;
   pthread_cond_signal(&k->cond);
   pthread_mutex_unlock(&k->mutex);
   pthread_join(k->thread, NULL);
   bool released = k->known;
   close(k->fd);
   pthread_cond_destroy(&k->cond);
   pthread_mutex_destroy(&k->mutex);
   free(k);
   return released;
}
#endif
