// SPDX-License-Identifier: GPL-2.0-only
#ifndef RR_FLRIG_TRANSPORT_H
#define RR_FLRIG_TRANSPORT_H
#include "flrig.xml.h"
#include <stdbool.h>
#include <stdint.h>
typedef struct {
   char *host;
   uint16_t port;
   unsigned timeout_ms;
   const rr_flrig_xml_parser_t *parser;
} rr_flrig_transport_t;

/* Caller owns returned result; false indicates a transport/RPC fault.
 * Must be invoked from an rrserver per-rig worker, not the main event loop. */
bool rr_flrig_transport_call(rr_flrig_transport_t *transport, const char *method,
                             const rr_flrig_xml_value_t *args, size_t count,
                             rr_flrig_xml_value_t *result, char **error);
#endif
