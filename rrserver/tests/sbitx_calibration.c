// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/sbitx.calibration.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <math.h>
int main(void) {
   char path[]="/tmp/rr-sbitx-cal-XXXXXX";
   int fd=mkstemp(path);
   if (fd<0) return 1;
   FILE *f=fdopen(fd,"w");
   if (!f) { close(fd); unlink(path); return 1; }
   fputs("bfo_freq=40035000\n"
         "[tx_band]\nf_start=3500000\nf_stop=4000000\nscale=0.005\nclip = 250000000\n"
         "[tx_band]\nf_start=14000000\nf_stop=14350000\nscale=0.006\n",f);
   if (fclose(f)) { unlink(path); return 1; }
   rr_sbitx_calibration_t c={0};
   bool ok=rr_sbitx_calibration_load(path,&c);
   unlink(path);
   ok=ok && c.count==2 && c.bfo_hz==40035000 &&
      c.bands[0].has_clip && c.bands[0].clip==250000000 &&
      fabs(c.bands[0].scale-0.005)<1e-12 && !c.bands[1].has_clip;
   rr_sbitx_calibration_clear(&c);
   return !ok;
}
