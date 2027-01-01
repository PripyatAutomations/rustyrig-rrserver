// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <glib.h>
#include <librustyaxe/config.h>
#include <rrserver/sbitx.calibration.h>

static bool hz(const char *s, uint32_t *out) {
   if (!s || !*s || *s == '-') return false;
   char *end;
   errno = 0;
   unsigned long n = strtoul(s, &end, 10);
   if (errno || *end || !n || n > 100000000UL) return false;
   *out = (uint32_t)n;
   return true;
}

void rr_sbitx_calibration_clear(rr_sbitx_calibration_t *c) {
   g_free(c->bands);
   memset(c, 0, sizeof(*c));
}

bool rr_sbitx_calibration_load(const char *path, rr_sbitx_calibration_t *out) {
   if (!path || !out) return false;
   dict *d = cfg_load_ex(path, CFG_LOAD_RAW_SECTIONS | CFG_LOAD_UNIQUE_SECTIONS);
   if (!d) return false;
   rr_sbitx_calibration_t c = {0};
   bool ok = hz(dict_get(d, "bfo_freq", NULL), &c.bfo_hz) &&
             c.bfo_hz >= 39000000 && c.bfo_hz <= 41000000;
   // Determine the highest section index, so missing/incomplete bands fail
   // rather than silently discarding subsequent calibration.
   unsigned max = 0;
   int rank = 0;
   const char *key;
   char *value;
   while (ok && (rank = dict_enumerate(d, rank, &key, &value)) >= 0) {
      if (strncmp(key, "tx_band:", 8)) continue;
      char *end;
      unsigned long n = strtoul(key + 8, &end, 10);
      if (*end != '.' || !n || n > 1024) { ok = false; break; }
      if (n > max) max = (unsigned)n;
   }
   if (!max) ok = false;
   if (ok) c.bands = g_new0(rr_sbitx_band_t, max);
   for (unsigned i = 0; ok && i < max; i++) {
      char k[80], *end;
      rr_sbitx_band_t *b = &c.bands[i];
      snprintf(k, sizeof(k), "tx_band:%04u.f_start", i + 1);
      ok = hz(dict_get(d, k, NULL), &b->start_hz);
      snprintf(k, sizeof(k), "tx_band:%04u.f_stop", i + 1);
      ok = ok && hz(dict_get(d, k, NULL), &b->stop_hz) && b->stop_hz >= b->start_hz;
      snprintf(k, sizeof(k), "tx_band:%04u.scale", i + 1);
      const char *s = dict_get(d, k, NULL);
      if (!ok || !s || !*s) { ok = false; break; }
      errno = 0;
      b->scale = g_ascii_strtod(s, &end);
      if (errno || *end || !isfinite(b->scale) || b->scale <= 0) { ok = false; break; }
      snprintf(k, sizeof(k), "tx_band:%04u.clip", i + 1);
      const char *clip = dict_get(d, k, NULL);
      if (clip) {
         errno = 0;
         unsigned long long n = strtoull(clip, &end, 10);
         if (!*clip || *clip == '-' || errno || *end || !n || n > UINT32_MAX) {
            ok = false;
            break;
         }
         b->has_clip = true;
         b->clip = (uint32_t)n;
      }
      for (unsigned j = 0; j < i; j++)
         if (b->start_hz <= c.bands[j].stop_hz && b->stop_hz >= c.bands[j].start_hz) ok = false;
   }
   dict_free(d);
   if (!ok) { rr_sbitx_calibration_clear(&c); return false; }
   c.count = max;
   *out = c;
   return true;
}

// sBitx v3 high-side LO, 24 kHz real IF; CW offsets belong to the
// future DSP/mode contract. Reference: upstream sbitx.c radio_tune_to().
bool rr_sbitx_rx_lo(uint32_t dial, uint32_t bfo, uint32_t *lo) {
   if (!lo || dial < 100000 || dial > 30000000 || bfo < 39000000 || bfo > 41000000) return false;
   *lo = dial + bfo - 24000;
   return true;
}
