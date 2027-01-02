// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/sbitx.board.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
   const struct {
      uint32_t frequency;
      rr_sbitx_lpf_t selected;
   } bands[] = {
      {3500000u, RR_SBITX_LPF_D},
      {5499999u, RR_SBITX_LPF_D},
      {5500000u, RR_SBITX_LPF_C},
      {10499999u, RR_SBITX_LPF_C},
      {10500000u, RR_SBITX_LPF_B},
      {18499999u, RR_SBITX_LPF_B},
      {18500000u, RR_SBITX_LPF_A},
      {29999999u, RR_SBITX_LPF_A}
   };
   for (unsigned i = 0; i < sizeof(bands) / sizeof(bands[0]); i++) {
      rr_sbitx_lpf_t selected = RR_SBITX_LPF_NONE;
      assert(rr_sbitx_lpf_for_frequency(bands[i].frequency, &selected));
      assert(selected == bands[i].selected);
   }
   rr_sbitx_lpf_t selected = RR_SBITX_LPF_NONE;
   assert(!rr_sbitx_lpf_for_frequency(0u, &selected));
   assert(!rr_sbitx_lpf_for_frequency(30000000u, &selected));
   assert(!rr_sbitx_lpf_for_frequency(7100000u, NULL));
   rr_sbitx_board_t board = RR_SBITX_BOARD_UNSPECIFIED;
   assert(!rr_sbitx_board_parse(NULL, &board));
   assert(!rr_sbitx_board_parse("unknown", &board));
   assert(rr_sbitx_relay_settle_ms(board) == 0u);
   assert(rr_sbitx_board_parse("de", &board));
   assert(board == RR_SBITX_BOARD_DE);
   assert(rr_sbitx_relay_settle_ms(board) == 2u);
   assert(rr_sbitx_board_parse("v2", &board));
   assert(board == RR_SBITX_BOARD_V2);
   assert(rr_sbitx_relay_settle_ms(board) == 20u);
   assert(rr_sbitx_board_classify(RR_SBITX_PROBE_PRESENT) ==
          RR_SBITX_BOARD_V2_PLUS);
   assert(rr_sbitx_board_classify(RR_SBITX_PROBE_ABSENT) ==
          RR_SBITX_BOARD_DE);
   assert(rr_sbitx_board_classify(RR_SBITX_PROBE_ERROR) ==
          RR_SBITX_BOARD_UNSPECIFIED);
   assert(rr_sbitx_board_parse("v3", &board));
   assert(board == RR_SBITX_BOARD_V2_PLUS);
   assert(rr_sbitx_board_parse("v2+", &board));
   assert(board == RR_SBITX_BOARD_V2_PLUS);
   assert(rr_sbitx_relay_settle_ms(board) == 20u);
   assert(!strcmp(rr_sbitx_board_name(board), "V2+"));
   assert(!strcmp(rr_sbitx_board_name(RR_SBITX_BOARD_UNSPECIFIED),
                  "unknown"));
   puts("PASS: stock sBitx LPF bands and board-dependent relay timing");
   return 0;
}
