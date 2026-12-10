// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include "../cw.key.h"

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
   return 0;
}
