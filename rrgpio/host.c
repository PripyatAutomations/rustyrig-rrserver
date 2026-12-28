// SPDX-License-Identifier: GPL-2.0-only
/* Deliberately tiny: all configured GPIO line ownership lives in rrserver's
 * rr_hardware registry. Do not introduce a second block/lease registry. */
#include "../inc/rrgpio/host.h"
#if !defined(RRGPIO_PROVIDER_ABI) || RRGPIO_PROVIDER_ABI != 3u
#error "GPIO host requires source-tree provider ABI v3 headers"
#endif
#include <errno.h>
static const rrgpio_host_driver *driver;
bool rrgpio_host_register(const rrgpio_host_driver *api) {
   if (!api || api->abi!=RRGPIO_PROVIDER_ABI || !api->chip || !api->line ||
       !api->claim || !api->read || !api->write || !api->release ||
       !api->destroy || driver) {
          errno=EINVAL;
          return false;
       }
   driver=api;return true;
}
void rrgpio_host_unregister(const rrgpio_host_driver *api) {
   if (api==driver) driver=NULL;
}
bool rrgpio_host_available(void) { return driver!=NULL; }
bool rrgpio_host_chip(unsigned i,rrgpio_chip_info *out) {
   if (!driver) {
      errno=ENOTSUP;
      return false;
   }
   return driver->chip(i,out);
}
bool rrgpio_host_line(const char *path,unsigned offset,rrgpio_line_info *out) {
   if (!driver) {
      errno=ENOTSUP;
      return false;
   }
   return driver->line(path,offset,out);
}
rrgpio_line *rrgpio_host_claim_line_bias(const char *chip,unsigned offset,bool output,
                                       bool active_low,bool safe,rrgpio_bias_t bias,
                                       const char *consumer) {
   if (!driver || bias > RRGPIO_BIAS_DISABLED || (bias && !driver->claim_bias)) {
      errno=ENOTSUP;
      return NULL;
   }
   return driver->claim_bias ? driver->claim_bias(chip,offset,output,active_low,safe,bias,consumer) :
                               driver->claim(chip,offset,output,active_low,safe,consumer);
}
rrgpio_line *rrgpio_host_claim_line(const char *chip,unsigned offset,bool output,
                                   bool active_low,bool safe,const char *consumer) {
   if (!driver) {
      errno=ENOTSUP;
      return NULL;
   }
   return driver->claim(chip,offset,output,active_low,safe,consumer);
}
bool rrgpio_host_reconfigure_line(rrgpio_line *line,bool output,bool active_low,
                                  bool safe,rrgpio_bias_t bias) {
   if (!driver || !driver->reconfigure) { errno=ENOTSUP; return false; }
   if (!line || bias>RRGPIO_BIAS_DISABLED || (output && bias)) {
      errno=EINVAL; return false;
   }
   return driver->reconfigure(line,output,active_low,safe,bias);
}
int rrgpio_host_read_line(const rrgpio_line *line) {
   if (!driver) {
      errno=ENOTSUP;
      return -1;
   }
   return driver->read(line);
}
bool rrgpio_host_write_line(rrgpio_line *line,bool value) {
   if (!driver) {
      errno=ENOTSUP;
      return false;
   }
   return driver->write(line,value);
}
bool rrgpio_host_release_line(rrgpio_line *line) {
   if (!driver) {
      errno=ENOTSUP;
      return false;
   }
   return driver->release(line);
}
void rrgpio_host_destroy_line(rrgpio_line *line) {
   if (driver) driver->destroy(line);
}
