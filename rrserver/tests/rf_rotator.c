// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/rf.rotator.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct {
   double az, el;
   bool moving, fail_move, fail_read, fail_stop;
   unsigned moves, stops;
} fixture_t;
static bool move(void *context, double az, double el) {
   fixture_t *f = context;
   f->moves++;
   if (f->fail_move) {
      return false;
   }
   f->az = az;
   f->el = el;
   f->moving = true;
   return true;
}
static bool readback(void *context, double *az, double *el, bool *moving) {
   fixture_t *f = context;
   if (f->fail_read) {
      return false;
   }
   *az = f->az;
   *el = f->el;
   *moving = f->moving;
   return true;
}
static bool stop(void *context) {
   fixture_t *f = context;
   f->stops++;
   if (f->fail_stop) {
      return false;
   }
   f->moving = false;
   return true;
}
int main(void) {
   fixture_t fixture = {0};
   rr_rf_rotator_io_t io = {
      .context = &fixture, .move = move,
      .read = readback, .stop = stop
   };
   rr_rf_rotator_limits_t limits = {
      .az_min = 0., .az_max = 450., .has_elevation = true,
      .el_min = 0., .el_max = 180., .park_az = 180.,
      .park_el = 0., .tolerance_deg = 1.
   };
   rr_rf_rotator_t rot;
   assert(rr_rf_rotator_init(&rot, &limits, &io));
   assert(!rr_rf_rotator_aim(&rot, NAN, 20.));
   assert(!rr_rf_rotator_aim(&rot, 451., 20.));
   assert(!rr_rf_rotator_aim(&rot, 100., 181.));
   assert(fixture.moves == 0);
   assert(rr_rf_rotator_aim(&rot, 390., 45.));
   assert(!rr_rf_rotator_on_target(&rot));
   assert(rr_rf_rotator_refresh(&rot));
   assert(!rr_rf_rotator_on_target(&rot));
   fixture.moving = false;
   assert(rr_rf_rotator_refresh(&rot));
   assert(rr_rf_rotator_on_target(&rot));
   assert(rr_rf_rotator_park(&rot));
   assert(fixture.az == 180. && fixture.el == 0.);
   assert(rr_rf_rotator_stop(&rot));
   assert(!rr_rf_rotator_on_target(&rot));

   fixture.fail_read = true;
   assert(!rr_rf_rotator_refresh(&rot));
   assert(rot.faulted && !rr_rf_rotator_aim(&rot, 100., 20.));
   assert(fixture.stops >= 2);

   fixture = (fixture_t){0};
   limits.has_elevation = false;
   limits.az_max = 360.;
   assert(rr_rf_rotator_init(&rot, &limits, &io));
   assert(!rr_rf_rotator_aim(&rot, 100., 5.));
   assert(rr_rf_rotator_aim(&rot, 100., 0.));
   fixture.moving = false;
   assert(rr_rf_rotator_refresh(&rot));
   assert(rr_rf_rotator_on_target(&rot));

   limits.az_max = 0.;
   assert(!rr_rf_rotator_init(&rot, &limits, &io));

   puts("PASS: rotator az/el bounds, feedback, park/stop and fault latch");
   return 0;
}
