// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_RF_ROTATOR_H
#define RRSERVER_RF_ROTATOR_H
#include <stdbool.h>
#include <rrserver/rf.blocks.h>

/* Control and readback positions are physical degrees, not a compass
 * wrap convention. Azimuth overlap (e.g. 0..450) is represented by
 * explicit limits; the planner never guesses which turn to take. */
typedef struct {
   double az_min, az_max;
   double el_min, el_max;
   bool has_elevation;
   double park_az, park_el;
   double tolerance_deg;
} rr_rf_rotator_limits_t;

typedef struct {
   void *context;
   /* All functions must be implemented by a commissioned backing
    * (GPIO motor/encoder, RPC, CAT, serial, etc). A command ACK alone
    * is not evidence of arrival at target. */
   bool (*move)(void *context, double az, double el);
   bool (*read)(void *context, double *az, double *el, bool *moving);
   bool (*stop)(void *context);
} rr_rf_rotator_io_t;

typedef struct {
   rr_rf_rotator_limits_t limits;
   rr_rf_rotator_io_t io;
   double target_az, target_el;
   double actual_az, actual_el;
   bool moving, position_known, faulted, commanded;
} rr_rf_rotator_t;

bool rr_rf_rotator_init(rr_rf_rotator_t *rot,
                         const rr_rf_rotator_limits_t *limits,
                         const rr_rf_rotator_io_t *io);
bool rr_rf_rotator_aim(rr_rf_rotator_t *rot, double az, double el);
bool rr_rf_rotator_refresh(rr_rf_rotator_t *rot);
bool rr_rf_rotator_on_target(const rr_rf_rotator_t *rot);
bool rr_rf_rotator_park(rr_rf_rotator_t *rot);
bool rr_rf_rotator_stop(rr_rf_rotator_t *rot);
void rr_rf_rotator_trip(rr_rf_rotator_t *rot);
#endif
