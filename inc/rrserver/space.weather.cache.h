// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_SPACE_WEATHER_CACHE_H
#define RRSERVER_SPACE_WEATHER_CACHE_H
#include <stdbool.h>
/* Server-owned NOAA external observations; shares the authenticated
 * external resource catalog with SDR directory and map providers. */
bool rrserver_space_weather_cache_init(void);
void rrserver_space_weather_cache_cancel(void);
void rrserver_space_weather_cache_shutdown(void);
#endif
