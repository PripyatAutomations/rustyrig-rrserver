// rrserver/backend.register.c: Register all available backends
//    This is part of rustyrig-fw.
// https://github.com/pripyatautomations/rustyrig-fw
//
// SPDX-License-Identifier: GPL-2.0-only
#include "build_config.h"
#include <rrserver/backend.h>
#include <rrserver/bridge.manager.h>

void rr_backend_register_builtin_types(void) {
   rr_backend_internal_register();
#ifdef RRSERVER_SBITX_LINKED
   rr_backend_sbitx_register();
#endif
   rr_backend_yaesu_register();
   rr_backend_flrig_register();
   rr_backend_tci_register();
#ifdef RRSERVER_HAMLIB_PROXY_LINKED
   rr_backend_hamlib_subprocess_register();
#endif
   rr_backend_type_register(rrserver_bridge_backend_type());
}
