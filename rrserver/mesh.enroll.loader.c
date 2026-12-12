// SPDX-License-Identifier: GPL-2.0-only
/* One-shot mesh enrollment is optional and needs libcurl only when invoked.
 * Normal authenticated mesh and inbound enrollment remain in rrserver. */
#include <rrserver/mesh.enroll.h>
#include <rrserver/module.optional.h>
#include <stdio.h>
typedef bool (*enroll_execute_fn)(char *fields[8]);

bool rr_mesh_enroll_run(char *fields[8]) {
   enroll_execute_fn execute = (enroll_execute_fn)rrserver_optional_module_symbol(
       "rrserver-mesh-enroll.so", "rr_mesh_enroll_execute");
   if (!execute) {
      fprintf(stderr, "Mesh enrollment helper is not installed; install rustyrig-server-mesh-enroll.\n");
      return false;
   }
   return execute(fields);
}
