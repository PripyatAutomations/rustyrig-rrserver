// SPDX-License-Identifier: GPL-2.0-only
#ifndef RR_SERVER_MODULE_OPTIONAL_H
#define RR_SERVER_MODULE_OPTIONAL_H
#include <glib.h>
/* Resolve one exported entry point from an explicitly installed optional
 * module. A resolved module stays loaded for the process lifetime. */
gpointer rrserver_optional_module_symbol(const char *filename, const char *symbol);
#endif
