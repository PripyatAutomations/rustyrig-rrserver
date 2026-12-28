// SPDX-License-Identifier: GPL-2.0-only
#ifndef RUSTYRIG_GPIO_LINE_ABI3_H
#define RUSTYRIG_GPIO_LINE_ABI3_H
/* Suppress older installed ABI headers after this source-tree header loads. */
#ifndef RRGPIO_LINE_H
#define RRGPIO_LINE_H 1
#endif
#include <stdbool.h>
#include <stdint.h>
/* GTK-free libgpiod v2 line lease. This API is shared by rrclient/rrserver;
 * only the host executing the graph opens its own /dev/gpiochip lines. */
typedef struct rrgpio_line rrgpio_line;
typedef enum { RRGPIO_BIAS_DEFAULT=0, RRGPIO_BIAS_PULL_UP=1,
               RRGPIO_BIAS_PULL_DOWN=2, RRGPIO_BIAS_DISABLED=3 } rrgpio_bias_t;
rrgpio_line *rrgpio_line_claim_bias(const char *chip, unsigned offset, bool output, bool active_low,
                                    bool safe, rrgpio_bias_t bias, const char *consumer);
rrgpio_line *rrgpio_line_claim(const char *chip, unsigned offset, bool output, bool active_low, bool safe, const char *consumer);
/* Restore the logical safe state before releasing an output. The handle is
 * retained on failure so the owner can retry or log a hardware fault. */
/* Reconfigure an already claimed libgpiod-v2 line without releasing its
 * lease or changing its stable identity. Reject if the driver cannot. */
bool rrgpio_line_reconfigure(rrgpio_line *line,bool output,bool active_low,
                             bool safe,rrgpio_bias_t bias);
bool rrgpio_line_release(rrgpio_line *line);
void rrgpio_line_destroy(rrgpio_line *line);
int rrgpio_line_read(const rrgpio_line *line);
bool rrgpio_line_write(rrgpio_line *line, bool active);
#endif
