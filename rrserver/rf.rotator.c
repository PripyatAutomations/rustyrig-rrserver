// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/rf.rotator.h>
#include <errno.h>
#include <math.h>
#include <string.h>

static bool within(double value, double low, double high) {
   return isfinite(value) && value >= low && value <= high;
}
static bool limits_ok(const rr_rf_rotator_limits_t *l) {
   return l && isfinite(l->az_min) && isfinite(l->az_max) &&
          l->az_min >= 0. && l->az_max <= 720. &&
          l->az_min < l->az_max &&
          isfinite(l->tolerance_deg) && l->tolerance_deg >= 0. &&
          l->tolerance_deg <= 10. &&
          within(l->park_az, l->az_min, l->az_max) &&
          (!l->has_elevation ||
           (isfinite(l->el_min) && isfinite(l->el_max) &&
            l->el_min >= 0. && l->el_max <= 180. &&
            l->el_min < l->el_max &&
            within(l->park_el, l->el_min, l->el_max)));
}

void rr_rf_rotator_trip(rr_rf_rotator_t *rot) {
   if (!rot) {
      return;
   }
   rot->faulted = true;
   rot->position_known = false;
   rot->commanded = false;
   if (rot->io.stop) {
      (void)rot->io.stop(rot->io.context);
   }
}

bool rr_rf_rotator_init(rr_rf_rotator_t *rot,
                         const rr_rf_rotator_limits_t *limits,
                         const rr_rf_rotator_io_t *io) {
   if (!rot || !limits_ok(limits) || !io ||
       !io->move || !io->read || !io->stop) {
      errno = EINVAL;
      return false;
   }
   memset(rot, 0, sizeof(*rot));
   rot->limits = *limits;
   rot->io = *io;
   return true;
}

bool rr_rf_rotator_aim(rr_rf_rotator_t *rot, double az, double el) {
   if (!rot || rot->faulted ||
       !within(az, rot->limits.az_min, rot->limits.az_max) ||
       (rot->limits.has_elevation &&
        !within(el, rot->limits.el_min, rot->limits.el_max)) ||
       (!rot->limits.has_elevation && (!isfinite(el) || el != 0.))) {
      errno = EINVAL;
      return false;
   }
   if (!rot->io.move(rot->io.context, az, el)) {
      rr_rf_rotator_trip(rot);
      errno = EIO;
      return false;
   }
   rot->target_az = az;
   rot->target_el = el;
   rot->commanded = true;
   rot->position_known = false;
   rot->moving = true;
   return true;
}

bool rr_rf_rotator_refresh(rr_rf_rotator_t *rot) {
   if (!rot || rot->faulted) {
      errno = EPERM;
      return false;
   }
   double az = NAN, el = NAN;
   bool moving = false;
   if (!rot->io.read(rot->io.context, &az, &el, &moving) ||
       !within(az, rot->limits.az_min, rot->limits.az_max) ||
       (rot->limits.has_elevation &&
        !within(el, rot->limits.el_min, rot->limits.el_max))) {
      rr_rf_rotator_trip(rot);
      errno = EIO;
      return false;
   }
   rot->actual_az = az;
   rot->actual_el = rot->limits.has_elevation ? el : 0.;
   rot->moving = moving;
   rot->position_known = true;
   return true;
}

bool rr_rf_rotator_on_target(const rr_rf_rotator_t *rot) {
   return rot && rot->commanded && rot->position_known &&
          !rot->faulted && !rot->moving &&
          fabs(rot->actual_az - rot->target_az) <=
             rot->limits.tolerance_deg &&
          (!rot->limits.has_elevation ||
           fabs(rot->actual_el - rot->target_el) <=
              rot->limits.tolerance_deg);
}

bool rr_rf_rotator_park(rr_rf_rotator_t *rot) {
   if (!rot) {
      errno = EINVAL;
      return false;
   }
   return rr_rf_rotator_aim(rot, rot->limits.park_az,
                            rot->limits.has_elevation ?
                               rot->limits.park_el : 0.);
}

bool rr_rf_rotator_stop(rr_rf_rotator_t *rot) {
   if (!rot || !rot->io.stop) {
      errno = EINVAL;
      return false;
   }
   if (!rot->io.stop(rot->io.context)) {
      rr_rf_rotator_trip(rot);
      errno = EIO;
      return false;
   }
   rot->commanded = false;
   rot->position_known = false;
   return true;
}
