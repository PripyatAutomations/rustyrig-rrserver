// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_ANTENNA_SWITCH_H
#define RRSERVER_ANTENNA_SWITCH_H
#include <stdbool.h>
#include <stdint.h>

/* Physical RF ports use 1-based indices; 0 is an all-disconnected park.
 * A simple SPDT relay cannot park and must use its dedicated interlock. */
#define RR_ANTSW_MAX_RADIOS 16u
#define RR_ANTSW_MAX_BANDS 32u
typedef enum {
   RR_ANTSW_SPDT = 1,       /* Two positions, NO/NC, no disconnected state. */
   RR_ANTSW_ONE_HOT,        /* One hot relay per radio, all-off park. */
   RR_ANTSW_ROTARY         /* Controller selects one of N ports. */
} rr_antsw_topology_t;
typedef enum {
   RR_ANTSW_MANUAL = 0,
   RR_ANTSW_FOLLOW_TX,
   RR_ANTSW_PER_BAND
} rr_antsw_policy_t;
typedef struct {
   rr_antsw_topology_t topology;
   rr_antsw_policy_t policy;
   unsigned radios;
   unsigned park_port;  /* SPDT: 1 or 2; others: 0 or explicit port. */
   unsigned default_rx_port;
} rr_antsw_config_t;
typedef struct {
   void *context;
   /* Hardware must acknowledge an actual transition. A GPIO enqueue
    * is not proof; rotary controllers require settled position feedback. */
   bool (*select)(void *context, unsigned port);
   bool (*verify)(void *context, unsigned port);
   /* Inhibit every connected transmitter, with independent hardware
    * enforcement. Acknowledge before moving any RF relay. */
   bool (*inhibit_all)(void *context, bool inhibited);
   /* Only release the selected rig's dedicated TX interlock; all
    * other transmitters must remain physically inhibited. */
   bool (*permit_tx)(void *context, unsigned port, bool permitted);
   /* Independent rig state confirmation, not merely the PTT request.
    * Never move an RF switch until the former TX source is de-keyed. */
   bool (*tx_is_off)(void *context, unsigned port);
} rr_antsw_io_t;
typedef struct {
   rr_antsw_config_t config;
   rr_antsw_io_t io;
   unsigned selected_port;
   unsigned rx_port;
   unsigned tx_port;
   unsigned band_ports[RR_ANTSW_MAX_BANDS + 1u];
   bool faulted;
   bool inhibited;
   bool tx_granted;
} rr_antsw_t;

/* Convert an RF route to logical coil requests. A mechanical SPDT
 * defaults to NC when de-energized, NO when energized. One-hot relay
 * banks require exactly one coil ON, or all OFF for parked. Rotary
 * controllers need their own feedback-capable backing. The caller
 * applies this plan only with TX physically inhibited. */
bool rr_antsw_relay_plan(const rr_antsw_config_t *config,
                          unsigned selected_port, unsigned nc_port,
                          bool coils[RR_ANTSW_MAX_RADIOS]);

bool rr_antsw_init(rr_antsw_t *sw, const rr_antsw_config_t *config,
                    const rr_antsw_io_t *io);
bool rr_antsw_select_rx(rr_antsw_t *sw, unsigned port);
/* Assign which radio receives a given RF band, without touching
 * hardware. The caller supplies its own band identifier (1..32). */
bool rr_antsw_set_band_port(rr_antsw_t *sw, unsigned band,
                             unsigned port);
bool rr_antsw_select_band(rr_antsw_t *sw, unsigned band);
bool rr_antsw_request_tx(rr_antsw_t *sw, unsigned port);
bool rr_antsw_release_tx(rr_antsw_t *sw);
bool rr_antsw_emergency_inhibit(rr_antsw_t *sw);
#endif
