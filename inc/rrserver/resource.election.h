// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_RESOURCE_ELECTION_H
#define RRSERVER_RESOURCE_ELECTION_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
/* Local capability advertisement is a HINT, never mesh authentication.
 * Eligible peers must already be authenticated and authorized separately.
 * Bandwidth in decimal kb/s, zero means unspecified (not unlimited). */
typedef struct {
   const char *node_uuid;
   bool authoritative;
   bool metered;
   uint32_t download_kbps;
   uint32_t upload_kbps;
   uint8_t priority;          /* admin override: 0..100, default 50 */
} rr_resource_candidate;
/* Comparable cost: negative means ineligible. Prefer unmetered, known
 * adequate upload/download throughput; priority breaks operational ties. */
int64_t rr_resource_candidate_rank(const rr_resource_candidate *candidate,
                                  bool allow_metered);
/* Stable per-resource/per-refresh-round jitter, 0..window inclusive.
 * Avoid all servers fetching at the same wall-clock instant; retries use
 * different round numbers. Node identities must be stable UUID strings. */
uint32_t rr_resource_fetch_jitter(const char *node_uuid,const char *resource,
                                  uint64_t round,uint32_t window_seconds);
/* Deterministic eligible winner. Returns -1 if none; caller validates
 * authenticated peer membership AND freshness before using this outcome. */
int rr_resource_choose(const rr_resource_candidate *nodes,size_t count,
                       bool allow_metered,const char *resource,
                       uint64_t round);
#endif
