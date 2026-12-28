// SPDX-License-Identifier: GPL-2.0-only
/* Simulate stale installed GPIO headers which left these guards defined
 * before the source-tree GPIO ABI v3 headers are loaded. */
#define RRGPIO_LINE_H 1
#define RRGPIO_PROVIDER_H 1
#define RRGPIO_HOST_H 1
#include "../../inc/rrgpio/host.h"
#include "../../inc/rrserver/gpio.blocks.h"

#if RRGPIO_PROVIDER_ABI != 3u
#error "Source-tree GPIO provider ABI must be v3"
#endif
_Static_assert(RRGPIO_BIAS_DEFAULT == 0, "GPIO bias enum unavailable");
_Static_assert(RRGPIO_BIAS_DISABLED == 3, "GPIO bias enum is wrong");
_Static_assert(sizeof(((rr_gpio_block_info_t *)0)->bias) ==
               sizeof(rrgpio_bias_t), "Server GPIO block must use ABI v3 bias");
int main(void) {
   rrgpio_bias_t bias=RRGPIO_BIAS_PULL_UP;
   rrgpio_host_driver *driver=0;
   (void)driver;
   return bias != RRGPIO_BIAS_PULL_UP;
}
