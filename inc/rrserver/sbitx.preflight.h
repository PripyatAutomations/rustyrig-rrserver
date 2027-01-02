// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_SBITX_PREFLIGHT_H
#define RRSERVER_SBITX_PREFLIGHT_H
#include <stdbool.h>
#include <stddef.h>

/* Read-only Linux device presence check, NOT a claim or board-identification.
 * gpio_chip is optional: filter/band GPIOs belong to the explicitly wired
 * server control graph, not to the native radio backend. If supplied, its
 * presence is checked for compatibility with existing configurations.
 * Never use this result alone to permit RX control or TX. */
bool rr_sbitx_alsa_card_index(const char *cards, const char *card_id,
                              unsigned *index);
bool rr_sbitx_preflight(const char *i2c_bus, const char *gpio_chip,
                        const char *codec_card_id, unsigned codec_device,
                        char *error, size_t error_size);
#endif
