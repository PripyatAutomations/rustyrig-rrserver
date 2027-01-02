// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_SBITX_BOARD_H
#define RRSERVER_SBITX_BOARD_H
#include <stdbool.h>
#include <stdint.h>

/* Stock sBitx uses four mutually exclusive LPF selects. Values are
 * logical selections, NOT Linux gpiochip offsets or WiringPi numbers. */
typedef enum {
   RR_SBITX_LPF_NONE = 0,
   RR_SBITX_LPF_A,
   RR_SBITX_LPF_B,
   RR_SBITX_LPF_C,
   RR_SBITX_LPF_D
} rr_sbitx_lpf_t;
typedef enum {
   RR_SBITX_BOARD_UNSPECIFIED = 0,
   RR_SBITX_BOARD_V2,
   RR_SBITX_BOARD_DE,
   RR_SBITX_BOARD_V2_PLUS
} rr_sbitx_board_t;

/* A successful read of the stock 0x08 board controller identifies
 * the V2+ family. Only a definite NACK indicates DE; permission or
 * bus errors are UNKNOWN, never an assumed DE. */
typedef enum {
   RR_SBITX_PROBE_ERROR = -1,
   RR_SBITX_PROBE_ABSENT = 0,
   RR_SBITX_PROBE_PRESENT = 1
} rr_sbitx_probe_result_t;

rr_sbitx_board_t rr_sbitx_board_classify(rr_sbitx_probe_result_t result);
rr_sbitx_probe_result_t rr_sbitx_board_probe_i2c(const char *bus);
const char *rr_sbitx_board_name(rr_sbitx_board_t board);

bool rr_sbitx_lpf_for_frequency(uint32_t frequency_hz,
                                 rr_sbitx_lpf_t *output);
bool rr_sbitx_board_parse(const char *name, rr_sbitx_board_t *output);

/* The stock board variants use different relay settling periods.
 * Timing is a minimum after GPIO readback, not evidence that contacts
 * have physically settled; any actual TX still needs commissioning. */
unsigned rr_sbitx_relay_settle_ms(rr_sbitx_board_t board);
#endif
