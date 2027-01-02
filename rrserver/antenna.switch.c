// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/antenna.switch.h>
#include <errno.h>
#include <string.h>

bool rr_antsw_relay_plan(const rr_antsw_config_t *config,
                          unsigned selected_port, unsigned nc_port,
                          bool coils[RR_ANTSW_MAX_RADIOS]) {
   if (!config || !coils || config->radios < 2 ||
       config->radios > RR_ANTSW_MAX_RADIOS ||
       selected_port > config->radios) {
      errno = EINVAL;
      return false;
   }
   memset(coils, 0, sizeof(bool) * RR_ANTSW_MAX_RADIOS);
   if (config->topology == RR_ANTSW_SPDT) {
      if (config->radios != 2 || selected_port == 0 ||
          (nc_port != 1 && nc_port != 2)) {
         errno = EINVAL;
         return false;
      }
      coils[0] = selected_port != nc_port;
      return true;
   }
   if (config->topology == RR_ANTSW_ONE_HOT) {
      if (selected_port) {
         coils[selected_port - 1u] = true;
      }
      return true;
   }
   errno = ENOTSUP;
   return false;
}

static bool valid_port(const rr_antsw_t *sw, unsigned port) {
   return sw && port > 0 && port <= sw->config.radios;
}
static bool fail(rr_antsw_t *sw) {
   sw->faulted = true;
   sw->tx_granted = false;
   sw->tx_port = 0;
   /* Do not pretend a failed command moved a relay to park. */
   sw->selected_port = 0;
   if (sw->io.inhibit_all) {
      (void)sw->io.inhibit_all(sw->io.context, true);
   }
   sw->inhibited = true;
   errno = EIO;
   return false;
}
static bool move(rr_antsw_t *sw, unsigned port) {
   if (!sw->inhibited || !sw->io.select || !sw->io.verify ||
       !sw->io.tx_is_off) {
      return fail(sw);
   }
   for (unsigned rig_port = 1; rig_port <= sw->config.radios;
        rig_port++) {
      if (!sw->io.tx_is_off(sw->io.context, rig_port)) {
         /* A software PTT request or global-inhibit assertion is
          * not proof that the PA has stopped producing RF. */
         return fail(sw);
      }
   }
   if (!sw->io.select(sw->io.context, port) ||
       !sw->io.verify(sw->io.context, port)) {
      return fail(sw);
   }
   sw->selected_port = port;
   return true;
}
bool rr_antsw_init(rr_antsw_t *sw, const rr_antsw_config_t *config,
                    const rr_antsw_io_t *io) {
   if (!sw || !config || !io || !io->select || !io->verify ||
       !io->inhibit_all || !io->permit_tx || !io->tx_is_off ||
       config->radios < 2 ||
       config->radios > RR_ANTSW_MAX_RADIOS ||
       config->default_rx_port > config->radios ||
       config->park_port > config->radios ||
       (config->topology == RR_ANTSW_SPDT &&
        (config->radios != 2 || !config->park_port)) ||
       (config->topology != RR_ANTSW_SPDT &&
        config->topology != RR_ANTSW_ONE_HOT &&
        config->topology != RR_ANTSW_ROTARY) ||
       config->policy > RR_ANTSW_PER_BAND) {
      errno = EINVAL;
      return false;
   }
   memset(sw, 0, sizeof(*sw));
   sw->config = *config;
   sw->io = *io;
   sw->inhibited = true;
   /* No transition or TX permission without independently verified
    * transmitter inhibit. Fail closed if the hardware cannot honor it. */
   if (!sw->io.inhibit_all(sw->io.context, true)) {
      return fail(sw);
   }
   if (!move(sw, config->park_port)) {
      return false;
   }
   sw->rx_port = config->default_rx_port;
   if (sw->rx_port && !move(sw, sw->rx_port)) {
      return false;
   }
   return true;
}
bool rr_antsw_select_rx(rr_antsw_t *sw, unsigned port) {
   if (!valid_port(sw, port) || sw->faulted ||
       sw->tx_granted || !sw->inhibited) {
      errno = EBUSY;
      return false;
   }
   if (!move(sw, port)) {
      return false;
   }
   sw->rx_port = port;
   return true;
}
bool rr_antsw_set_band_port(rr_antsw_t *sw, unsigned band,
                             unsigned port) {
   if (!sw || band == 0 || band > RR_ANTSW_MAX_BANDS ||
       !valid_port(sw, port) || sw->faulted) {
      errno = EINVAL;
      return false;
   }
   sw->band_ports[band] = port;
   return true;
}

bool rr_antsw_select_band(rr_antsw_t *sw, unsigned band) {
   if (!sw || band == 0 || band > RR_ANTSW_MAX_BANDS ||
       !sw->band_ports[band]) {
      errno = EINVAL;
      return false;
   }
   if (sw->config.policy != RR_ANTSW_PER_BAND) {
      errno = EPERM;
      return false;
   }
   return rr_antsw_select_rx(sw, sw->band_ports[band]);
}

bool rr_antsw_request_tx(rr_antsw_t *sw, unsigned port) {
   if (!valid_port(sw, port) || sw->faulted ||
       sw->tx_granted || !sw->inhibited) {
      errno = EBUSY;
      return false;
   }
   /* Keep the transmitter inhibited until the target port is both
    * selected and independently read back as the active RF path. */
   if (!move(sw, port)) {
      return false;
   }
   /* The global inhibit remains asserted for every other rig.
    * Releasing a dedicated rig permit never unlocks all radios. */
   if (!sw->io.permit_tx(sw->io.context, port, true)) {
      return fail(sw);
   }
   sw->inhibited = false;
   sw->tx_granted = true;
   sw->tx_port = port;
   return true;
}
bool rr_antsw_release_tx(rr_antsw_t *sw) {
   if (!sw || sw->faulted || !sw->tx_granted) {
      errno = EINVAL;
      return false;
   }
   /* Inhibit TX before changing the antenna relay. TX-off must have
    * already been confirmed by the owning rig; this is a second gate. */
   if (!sw->io.permit_tx(sw->io.context, sw->tx_port, false) ||
       !sw->io.inhibit_all(sw->io.context, true) ||
       !sw->io.tx_is_off(sw->io.context, sw->tx_port)) {
      /* The relay must not move if the former RF source could still
       * be transmitting. A fault requires explicit operator recovery. */
      return fail(sw);
   }
   sw->inhibited = true;
   sw->tx_granted = false;
   sw->tx_port = 0;
   unsigned destination = sw->rx_port ? sw->rx_port :
                          sw->config.park_port;
   return move(sw, destination);
}
bool rr_antsw_emergency_inhibit(rr_antsw_t *sw) {
   if (!sw || !sw->io.inhibit_all) {
      errno = EINVAL;
      return false;
   }
   /* Emergency stop revokes the selected rig permit, then
    * redundantly asserts every independent transmitter inhibit. */
   bool permit_revoked = !sw->tx_granted ||
      (sw->io.permit_tx &&
       sw->io.permit_tx(sw->io.context, sw->tx_port, false));
   bool all_inhibited = sw->io.inhibit_all(sw->io.context, true);
   if (!permit_revoked || !all_inhibited) {
      return fail(sw);
   }
   sw->tx_granted = false;
   sw->tx_port = 0;
   sw->inhibited = true;
   sw->faulted = true;
   /* Leave RF relays in the last known position while emergency
    * dekey is performed. Never switch a potentially energized path. */
   return true;
}
