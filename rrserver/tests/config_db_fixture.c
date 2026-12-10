// SPDX-License-Identifier: GPL-2.0-only
/* Isolated parser/backend tests run without persistent server DB state.
 * Use real cfg.rig.c, including SQLite-enabled code, but no live master DB. */
#include <sqlite3.h>
sqlite3 *masterdb;
