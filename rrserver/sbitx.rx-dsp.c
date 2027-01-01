// SPDX-License-Identifier: GPL-2.0-only
#include "sbitx.rx-dsp.h"
#include <math.h>
#include <string.h>
#define PI 3.14159265358979323846
bool rr_sbitx_rx_init(rr_sbitx_rx_dsp_t *s, bool usb) {
   if (!s) return false;
   memset(s, 0, sizeof(*s));
   const double low = 300.0, high = 3000.0;
   // After mixing by -24 kHz, USB lies at negative frequencies.
   const double center = (usb ? -1 : 1) * (low + high) / 2;
   const double bw = high - low;
   const int mid = (RR_SBITX_RX_TAPS - 1) / 2;
   for (int i = 0; i < RR_SBITX_RX_TAPS; i++) {
      int n = i - mid;
      double a = n ? sin(PI * bw * n / 96000.0) / (PI * n) : bw / 96000.0;
      double w = 0.42 - 0.5*cos(2*PI*i/(RR_SBITX_RX_TAPS-1)) +
                 0.08*cos(4*PI*i/(RR_SBITX_RX_TAPS-1));
      double angle = 2*PI*center*n/96000.0;
      s->hi[i] = a*w*cos(angle);
      s->hq[i] = a*w*sin(angle);
   }
   return true;
}
bool rr_sbitx_rx_sample(rr_sbitx_rx_dsp_t *s, int32_t input, int16_t *output) {
   static const double ci[] = {1,0,-1,0}, cq[] = {0,-1,0,1};
   double v = input / 2147483648.0;
   s->xi[s->pos] = v*ci[s->phase];
   s->xq[s->pos] = v*cq[s->phase];
   s->phase = (s->phase + 1) & 3;
   unsigned p = s->pos;
   s->pos = (p + 1) % RR_SBITX_RX_TAPS;
   if (++s->decimation != 6) return false;
   s->decimation = 0;
   double y = 0;
   for (unsigned k = 0; k < RR_SBITX_RX_TAPS; k++) {
      y += s->xi[p]*s->hi[k] - s->xq[p]*s->hq[k];
      p = p ? p-1 : RR_SBITX_RX_TAPS-1;
   }
   // Recover the real audio amplitude from one complex sideband.
   y *= 2*32768.0;
   if (y > 32767) y = 32767;
   if (y < -32768) y = -32768;
   *output = (int16_t)lrint(y);
   return true;
}
