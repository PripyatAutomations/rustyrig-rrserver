// SPDX-License-Identifier: GPL-2.0-only
#ifndef RUSTYRIG_GPIO_HOST_ABI3_H
#define RUSTYRIG_GPIO_HOST_ABI3_H
/* Suppress older installed ABI headers after this source-tree header loads. */
#ifndef RRGPIO_HOST_H
#define RRGPIO_HOST_H 1
#endif
#include "provider.h"
#include <stdbool.h>
/* In-process provider ABI; rrserver owns mapping, persistence and leases.
 * Client processes must never load this provider or access physical lines. */
typedef struct {
   unsigned abi;
   bool (*chip)(unsigned,rrgpio_chip_info *);
   bool (*line)(const char *,unsigned,rrgpio_line_info *);
   rrgpio_line *(*claim)(const char *,unsigned,bool,bool,bool,const char *);
   rrgpio_line *(*claim_bias)(const char *,unsigned,bool,bool,bool,rrgpio_bias_t,const char *);
   bool (*reconfigure)(rrgpio_line *,bool,bool,bool,rrgpio_bias_t);
   int (*read)(const rrgpio_line *);
   bool (*write)(rrgpio_line *,bool);
   bool (*release)(rrgpio_line *);
   void (*destroy)(rrgpio_line *);
} rrgpio_host_driver;
bool rrgpio_host_register(const rrgpio_host_driver *);
void rrgpio_host_unregister(const rrgpio_host_driver *);
bool rrgpio_host_available(void);
bool rrgpio_host_chip(unsigned index,rrgpio_chip_info *);
bool rrgpio_host_line(const char *path,unsigned offset,rrgpio_line_info *);
rrgpio_line *rrgpio_host_claim_line_bias(const char *chip,unsigned offset,bool output,
                                       bool active_low,bool safe,rrgpio_bias_t bias,
                                       const char *consumer);
rrgpio_line *rrgpio_host_claim_line(const char *chip,unsigned offset,bool output,
                                   bool active_low,bool safe,const char *consumer);
bool rrgpio_host_reconfigure_line(rrgpio_line *,bool output,bool active_low,
                                  bool safe,rrgpio_bias_t bias);
int rrgpio_host_read_line(const rrgpio_line *);
bool rrgpio_host_write_line(rrgpio_line *,bool);
bool rrgpio_host_release_line(rrgpio_line *);
void rrgpio_host_destroy_line(rrgpio_line *);
#endif
