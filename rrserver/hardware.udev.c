// SPDX-License-Identifier: GPL-2.0-only
/* Optional libudev event source for rrserver.
 * The core owns all rescans and security decisions. This module reports only
 * USB/RTL and sound-device invalidations, without opening devices. */
#define _GNU_SOURCE
#include <libudev.h>
#include <glib.h>
#include <poll.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
   struct udev *udev;
   struct udev_monitor *monitor;
} rr_udev_listener_t;

/* Check known RTL2832/2838 dongles; events from other USB devices still
 * trigger audio inventory refresh but not an unnecessary SDR rescan. */
static bool is_rtlsdr(struct udev_device *device) {
   const char *vid = udev_device_get_sysattr_value(device, "idVendor");
   const char *pid = udev_device_get_sysattr_value(device, "idProduct");
   if (!vid) vid = udev_device_get_property_value(device, "ID_VENDOR_ID");
   if (!pid) pid = udev_device_get_property_value(device, "ID_MODEL_ID");
   if (!vid || !pid) return false;
   return (!g_ascii_strcasecmp(vid, "0bda") &&
          (!g_ascii_strcasecmp(pid, "2838") || !g_ascii_strcasecmp(pid, "2832") ||
           !g_ascii_strcasecmp(pid, "2830"))) ||
          (!g_ascii_strcasecmp(vid, "1d19") && !g_ascii_strcasecmp(pid, "1101")) ||
          (!g_ascii_strcasecmp(vid, "1b80") && !g_ascii_strcasecmp(pid, "d393"));
}

void *rrserver_udev_create(void) {
   rr_udev_listener_t *state = g_new0(rr_udev_listener_t, 1);
   state->udev = udev_new();
   if (!state->udev) goto failed;
   state->monitor = udev_monitor_new_from_netlink(state->udev, "udev");
   if (!state->monitor) goto failed;
   if (udev_monitor_filter_add_match_subsystem_devtype(state->monitor,
          "usb", "usb_device") < 0 ||
       udev_monitor_filter_add_match_subsystem_devtype(state->monitor,
          "sound", NULL) < 0 ||
       udev_monitor_enable_receiving(state->monitor) < 0)
      goto failed;
   return state;
failed:
   if (state->monitor) udev_monitor_unref(state->monitor);
   if (state->udev) udev_unref(state->udev);
   g_free(state);
   return NULL;
}

unsigned rrserver_udev_poll(void *opaque) {
   rr_udev_listener_t *state = opaque;
   if (!state || !state->monitor) return 0;
   int fd = udev_monitor_get_fd(state->monitor);
   if (fd < 0) return 0;
   unsigned changed = 0;
   /* Limit work per main-loop tick so a hotplug storm cannot starve audio. */
   for (unsigned n = 0; n < 64; n++) {
      struct pollfd pfd = {.fd = fd, .events = POLLIN};
      if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN)) break;
      struct udev_device *device = udev_monitor_receive_device(state->monitor);
      if (!device) break;
      const char *subsystem = udev_device_get_subsystem(device);
      const char *action = udev_device_get_action(device);
      const char *devtype = udev_device_get_devtype(device);
      bool update = action && (!strcmp(action, "add") || !strcmp(action, "remove") ||
         !strcmp(action, "change") || !strcmp(action, "bind") || !strcmp(action, "unbind"));
      if (update && subsystem && !strcmp(subsystem, "usb") && devtype &&
          !strcmp(devtype, "usb_device")) {
         /* Removal may have lost sysattrs; rescan to detect detached dongles. */
         if (is_rtlsdr(device) || !strcmp(action, "remove")) changed |= 1u;
         changed |= 2u;
      } else if (update && subsystem && !strcmp(subsystem, "sound")) {
         changed |= 2u;
      }
      udev_device_unref(device);
   }
   return changed;
}

void rrserver_udev_destroy(void *opaque) {
   rr_udev_listener_t *state = opaque;
   if (!state) return;
   if (state->monitor) udev_monitor_unref(state->monitor);
   if (state->udev) udev_unref(state->udev);
   g_free(state);
}
