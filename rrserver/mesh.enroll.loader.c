// SPDX-License-Identifier: GPL-2.0-only
/* One-shot mesh enrollment is optional and needs libcurl only when invoked.
 * Normal authenticated mesh and inbound enrollment remain in rrserver. */
#include <rrserver/mesh.enroll.h>
#include <rrserver/module.optional.h>
#include <stdio.h>
#include <string.h>
typedef bool (*enroll_execute_fn)(char *fields[8], bool trust_resource_snapshots);

bool rr_mesh_enroll_run(char *fields[8], bool trust_resource_snapshots) {
   /* POSIX module symbols represent code addresses; ISO C disallows a
    * direct object-to-function-pointer cast. Copy the representation. */
   void *symbol = rrserver_optional_module_symbol(
       "rrserver-mesh-enroll.so", "rr_mesh_enroll_execute");
   enroll_execute_fn execute = NULL;
   _Static_assert(sizeof(execute) == sizeof(symbol), "module symbol pointer size differs");
   if (symbol) memcpy(&execute, &symbol, sizeof(execute));
   if (!execute) {
      fprintf(stderr, "Mesh enrollment helper is not installed; install rustyrig-server-mesh-enroll.\n");
      return false;
   }
   return execute(fields,trust_resource_snapshots);
}
