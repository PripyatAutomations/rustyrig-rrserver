// SPDX-License-Identifier: GPL-2.0-only
#include "../sbitx.rx-dsp.h"
#include <math.h>
#include <stdio.h>
static double measure(bool usb, double hz) {
   rr_sbitx_rx_dsp_t s;
   rr_sbitx_rx_init(&s, usb);
   double power=0;
   unsigned n=0;
   for (unsigned i=0;i<24000;i++) {
      int32_t x=(int32_t)(0.5*2147483647*cos(6.283185307179586*hz*i/96000));
      int16_t y;
      if (rr_sbitx_rx_sample(&s,x,&y) && i>2000) {
         power+=(double)y*y;
         n++;
      }
   }
   return sqrt(power/n);
}
int main(void) {
   double u=measure(true,23000), ur=measure(true,25000);
   double l=measure(false,25000), lr=measure(false,23000);
   printf("USB %.1f rejected %.1f; LSB %.1f rejected %.1f\n",u,ur,l,lr);
   return !(u>10000 && l>10000 && ur<u/100 && lr<l/100);
}
