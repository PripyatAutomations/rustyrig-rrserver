// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/sbitx.preflight.h>
#include <assert.h>

int main(void) {
   const char *cards =
      " 0 [Generic        ]: HDA-Intel - Generic\n"
      " 1 [audioinjectorpi]: audioinjector - codec\n"
      "                      hardware\n";
   unsigned index = 99;
   assert(rr_sbitx_alsa_card_index(cards, "audioinjectorpi", &index));
   assert(index == 1);
   assert(!rr_sbitx_alsa_card_index(cards, "audioinjector", &index));
   assert(!rr_sbitx_alsa_card_index(cards, "default", &index));
   assert(!rr_sbitx_alsa_card_index(cards, "", &index));
   assert(!rr_sbitx_alsa_card_index(
      " 1 [codec ]: X\n 2 [codec ]: Y\n", "codec", &index));
   assert(!rr_sbitx_alsa_card_index("garbage\n", "codec", &index));
   assert(!rr_sbitx_preflight(NULL, NULL, NULL, 0, NULL, 0));
   /* With graph-owned audio/GPIO, the required control resource is I2C. */
   assert(!rr_sbitx_preflight("/no/such/i2c-device", NULL, NULL,
                              0, NULL, 0));
   return 0;
}
