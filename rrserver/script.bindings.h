/* SPDX-License-Identifier: GPL-2.0-only
 * Private RustyScript native registration interfaces. */
#ifndef RRSERVER_SCRIPT_BINDINGS_H
#define RRSERVER_SCRIPT_BINDINGS_H
#include <stdbool.h>
#include <rrscript/host.h>

bool rrserver_script_register_graph(rrs_vm_t *vm);
bool rrserver_script_register_gpio(rrs_vm_t *vm);
#endif
