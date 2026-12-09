/* Server-owned RustyScript integration; no client frontend bindings.
 * SPDX-License-Identifier: GPL-2.0-only */
#include <rrscript/host.h>
#include <librustyaxe/core.h>
#include <rrserver/rig.registry.h>
#include <rrserver/globalstate.h>
#include <rrserver/gpio.blocks.h>
#include <errno.h>
#include <glib.h>
#include <string.h>
#include "audio.routing.h"

extern struct GlobalState rig;
#include "script.graph.inc"
#include "script.gpio.inc"
/* Scalar observation only: no implicit PTT or GPIO write. Stale or
 * disconnected signals are null rather than a retained HIGH. */
static rrs_value_t *rrserver_script_tone_detect(rrs_vm_t *vm, int argc,
   const rrs_value_t *const args[], void *unused) {
   (void)unused;
   if (argc != 1 || rrs_value_type(args[0]) != RRS_STRING) {
      rrs_vm_raise(vm, "routing.server.tone.detect(id)");
      return NULL;
   }
   bool valid, high;
   if (!rrserver_audio_routing_tone_status(rrs_value_string(args[0]), g_get_monotonic_time(), &valid, &high) || !valid) {
      return rrs_null();
   }
   return rrs_boolean(high);
}
static bool rrserver_script_register_all(rrs_vm_t *vm) {
   return rrserver_script_register_graph(vm) && rrserver_script_register_gpio(vm) &&
          rrs_vm_register_native(vm, "routing.server.tone.detect", rrserver_script_tone_detect, NULL);
}

rrscript_host_t *rrserver_script_host;
void rrserver_script_init(void) {
   const char *path = cfg_get("security.scripting.path");
   rrserver_script_host = rrscript_host_open(path && *path ? path : "/etc/rustyrig/scripts", false, rrserver_script_register_all);
}
void rrserver_script_shutdown(void) {
   rrscript_host_close(rrserver_script_host);
   rrserver_script_host = NULL;
}
