// SPDX-License-Identifier: GPL-2.0-only
#ifndef RR_SBITX_CALIBRATION_H
#define RR_SBITX_CALIBRATION_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
typedef struct {
   uint32_t start_hz, stop_hz;
   double scale;
   bool has_clip;
   uint32_t clip; /* Imported raw threshold; never infer a missing value. */
} rr_sbitx_band_t;
typedef struct {
   uint32_t bfo_hz;
   rr_sbitx_band_t *bands;
   size_t count;
} rr_sbitx_calibration_t;
bool rr_sbitx_calibration_load(const char *, rr_sbitx_calibration_t *);
void rr_sbitx_calibration_clear(rr_sbitx_calibration_t *);
bool rr_sbitx_rx_lo(uint32_t dial, uint32_t bfo, uint32_t *lo);
#endif
