// SPDX-License-Identifier: GPL-2.0-only
/* Unlike configured rr_module_init providers, these are explicit optional
 * helper entry points. Never search the current working directory. */
#include <rrserver/module.optional.h>
#include <glib.h>
#include <gmodule.h>
#include <librustyaxe/core.h>
#include <string.h>
#include <unistd.h>

gpointer rrserver_optional_module_symbol(const char *filename, const char *symbol) {
   if (!filename || strchr(filename, '/') || !symbol || !g_module_supported())
      return NULL;
   g_autofree char *path = NULL;
   const char *dir = cfg_get("path.modules");
   GModule *module = NULL;
   if (dir && g_path_is_absolute(dir)) {
      path = g_build_filename(dir, filename, NULL);
      module = g_module_open(path, G_MODULE_BIND_LOCAL);
   }
#ifdef __linux__
   /* Source-tree regression tests run bin/rrserver with sibling modules. */
   if (!module) {
      g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
      if (exe) {
         g_autofree char *parent = g_path_get_dirname(exe);
         g_clear_pointer(&path, g_free);
         path = g_build_filename(parent, filename, NULL);
         module = g_module_open(path, G_MODULE_BIND_LOCAL);
      }
   }
#endif
   if (!module)
      return NULL;
   gpointer entry = NULL;
   if (!g_module_symbol(module, symbol, &entry) || !entry) {
      Log(LOG_WARN, "modules", "Optional module %s has no entry point %s", filename, symbol);
      g_module_close(module);
      return NULL;
   }
   /* Intentionally retain the module; HTTP worker threads can still be active
    * until shutdown and the loader's function pointers must never dangle. */
   return entry;
}
