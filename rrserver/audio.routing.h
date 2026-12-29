// SPDX-License-Identifier: GPL-2.0-only
#ifndef RRSERVER_AUDIO_ROUTING_H
#define RRSERVER_AUDIO_ROUTING_H
#include <librustyrig/audio.route.model.h>
#include <librustyrig/compound.graph.h>
#include <rrpb/handoff.h>
#include "cw.edges.h"
#include <librustyrig/audio.graph.h>
/* Borrow a new owning reference to the prepared runtime graph epoch.
 * Must be released after all PCM callbacks that use it have drained. */
rr_ag_rate_transition_t *rrserver_audio_routing_active_rate_transition_ref(void);
/* Compatibility aliases for the existing server-facing event/PCM handlers.
 * Descriptor data and validation belong to the shared client/server model. */
typedef rr_audio_route_state_t rrserver_audio_route_t;
typedef rr_audio_route_signal_t rrserver_audio_signal_t;
typedef rr_audio_route_port_descriptor_t rrserver_audio_port_descriptor_t;
#define RR_SRV_PORT_PCM RR_AUDIO_ROUTE_PORT_PCM
#define RR_SRV_PORT_NUMBER RR_AUDIO_ROUTE_PORT_NUMBER
#define RR_SRV_PORT_BOOLEAN RR_AUDIO_ROUTE_PORT_BOOLEAN
unsigned rrserver_audio_routing_port_count(void);
bool rrserver_audio_routing_port_at(unsigned index, rrserver_audio_port_descriptor_t *out);
const char *rrserver_audio_routing_default(void);
bool rrserver_audio_routing_parse(const char *text, rrserver_audio_route_t *out, char *error, size_t error_size);
bool rrserver_audio_routing_apply(const char *text);
/* Register native module watch on the reactor thread, not admin callbacks. */
void rrserver_audio_routing_native_modules_start(void);
/* Admin/core-thread snapshot of prepared IC backend hosts belonging to
 * the active graph epoch. Each host has an independent instance-qualified
 * path. The inventory does NOT imply process launch, PCM availability or
 * TX/PTT authority. The caller supplies an array and owns all copies. */
typedef struct {
   char instance_path[RR_COMPOUND_PATH_MAX];
   char provider[64];
   char definition_id[160];
   uint64_t definition_revision;
   rr_compound_page_type_t page_type;
} rrserver_ic_host_info_t;
size_t rrserver_audio_routing_ic_hosts(rrserver_ic_host_info_t *out,size_t capacity);
/* Atomic, deep copy of the exact active IC plan and matching graph epoch.
 * NULL means no IC plan is published (not an empty active worker graph).
 * Caller frees with rr_compound_plan_free(). Keep the generation and verify
 * it before activation after staging modules; Apply may replace the plan. */
rr_compound_plan_t *rrserver_audio_routing_ic_plan_snapshot(
   uint64_t *generation);
/* Headless native IC primitive inventory from the SAME published plan
 * as ic_hosts(). Each occurrence, including two placements of the same
 * definition, has an independently qualified path. Never use the catalog
 * definition ID or UI label as an execution/module identity.
 *
 * This is a prepared manifest, not a worker handle. The patchbay host must
 * validate provider ABI, permissions, clocks and PTT interlocks, then stage
 * and publish its live module graph transactionally. */
typedef struct {
   char instance_path[RR_COMPOUND_PATH_MAX];
   char plugin_id[160],provider[64];
   unsigned island;
} rrserver_ic_native_info_t;
size_t rrserver_audio_routing_ic_native_nodes(
   rrserver_ic_native_info_t *out,size_t capacity);
/* Only the exact validated, typed connections between native primitives.
 * Pins use stable public/provider socket names, never layout coordinates. */
typedef struct {
   char source[RR_COMPOUND_PATH_MAX], output[RR_COMPOUND_NAME_MAX];
   char target[RR_COMPOUND_PATH_MAX], input[RR_COMPOUND_NAME_MAX];
   uint32_t signal_type,rate_hz;
} rrserver_ic_native_wire_info_t;
size_t rrserver_audio_routing_ic_native_wires(
   rrserver_ic_native_wire_info_t *out,size_t capacity);
/* Control-thread only. Stage/pin native module generations for a single
 * immutable IC plan epoch. This does NOT instantiate instances, publish
 * audio, or grant TX. Missing/incompatible classes remain visible as
 * NOT_READY, so graph metadata and its wiring are never discarded.
 * The caller owns the stage and must free it to release every lease. */
typedef struct rrserver_ic_native_stage rrserver_ic_native_stage_t;
typedef enum {
   RR_SERVER_IC_MODULE_READY=1,
   RR_SERVER_IC_MODULE_MISSING=2,
   RR_SERVER_IC_MODULE_INCOMPATIBLE=3,
   RR_SERVER_IC_MODULE_WAITING_CLOCK=4
} rrserver_ic_module_status_t;
typedef struct {
   char instance_path[RR_COMPOUND_PATH_MAX],plugin_id[160];
   rrserver_ic_module_status_t status;
   uint32_t rate_hz;
} rrserver_ic_module_status_info_t;
rrserver_ic_native_stage_t *rrserver_audio_routing_ic_stage_modules(void);
/* Borrow the exact immutable typed graph used to create all staged
 * module instances. The pointer is valid only while stage lives.
 * Host must not access it from a PCM callback or after stage_free(). */
const rr_compound_plan_t *rrserver_audio_routing_ic_stage_plan(
   const rrserver_ic_native_stage_t *stage);
/* A complete native stage is necessary but not sufficient for graph
 * activation: the host still validates endpoints, PTT, and epoch. */
bool rrserver_audio_routing_ic_stage_complete(
   const rrserver_ic_native_stage_t *stage);
/* Return the qualified native path in a validated upstream-to-downstream
 * PCM schedule. This is a control-thread snapshot, not a PCM callback.
 * Zero-delay cycles, non-native hosts, and unknown endpoints have no
 * executable native schedule, even if individual modules were loaded. */
size_t rrserver_audio_routing_ic_stage_schedule_count(
   const rrserver_ic_native_stage_t *stage);
bool rrserver_audio_routing_ic_stage_schedule_at(
   const rrserver_ic_native_stage_t *stage,size_t index,
   rrserver_ic_module_status_info_t *out);
uint64_t rrserver_audio_routing_ic_stage_generation(
   const rrserver_ic_native_stage_t *stage);
/* Call immediately before publishing staged instances into the live graph.
 * A stale stage must be discarded, never reconciled onto a newer epoch. */
bool rrserver_audio_routing_ic_stage_current(
   const rrserver_ic_native_stage_t *stage);
size_t rrserver_audio_routing_ic_stage_count(
   const rrserver_ic_native_stage_t *stage);
bool rrserver_audio_routing_ic_stage_at(
   const rrserver_ic_native_stage_t *stage,size_t index,
   rrserver_ic_module_status_info_t *out);
/* Transfer state from the currently quiesced stage to a prepared
 * replacement. The host barrier MUST drain all PCM, script, property and
 * event callbacks and enforce the PTT policy before save/load. The whole
 * replacement is rejected if any surviving instance cannot retain its
 * state. This operation does not publish or swap the stages.
 * On failure the caller discards replacement and keeps previous. */
bool rrserver_audio_routing_ic_stage_transfer_state(
   const rrserver_ic_native_stage_t *previous,
   rrserver_ic_native_stage_t *replacement,
   const rrpb_graph_barrier *barrier);
void rrserver_audio_routing_ic_stage_free(
   rrserver_ic_native_stage_t *stage);

rrserver_audio_route_t rrserver_audio_routing_current(void);
rrserver_audio_route_t rrserver_audio_routing_current_rig(const char *rig_uuid);
/* A per-modem native HQ input cable. False immediately gates APRS9600 RX
 * without changing rig PCM routing or another modem's input. */
bool rrserver_audio_routing_modem_hq_input(const char *rig_uuid, const char *worker_name);
/* PTT authorization is external; this graph wire only inhibits key-down. */
bool rrserver_audio_routing_ptt_allowed(const char *rig_uuid);
/* Reject editing an active rig's PTT control path during transmission. */
bool rrserver_audio_routing_ptt_changed(const char *snapshot);
/* Copy the validated wiring plan into a stack value before a PCM callback
 * dispatches; fwdsp and the transport subscription loop stay unchanged. */
bool rrserver_audio_routing_plan_rig(const char *rig_uuid, rr_audio_route_matrix_t *out);
/* Per-worker overrides inherit the rig plan unless explicitly stored. */
bool rrserver_audio_routing_plan_modem(const char *rig_uuid, const char *modem_name, rr_audio_route_matrix_t *out);
/* Caller owns returned text. This is the actual, revisioned executable
 * per-rig graph, not an RX-only configuration checkbox snapshot. */
char *rrserver_audio_routing_snapshot(void);
/* Copy the complete authoritative physical graph under its revision lock.
 * Caller supplies heap storage; no GTK or fwdsp dependency. */
bool rrserver_audio_routing_sink_snapshot(rr_audio_route_document_t *out);
/* Immutable generation for non-PCM runtime adapters. The generation is
 * incremented on every authoritative Apply (including layout-only edits).
 * Copy and generation can be sampled atomically under route_lock. */
uint64_t rrserver_audio_routing_generation(void);
bool rrserver_audio_routing_sink_snapshot_versioned(
                     rr_audio_route_document_t *out,uint64_t *generation);
/* Lightweight check for graph-owned physical cards, safe on PCM paths. */
bool rrserver_audio_routing_has_physical_cards(void);
/* Live selection changes affect PCM delivery at its next callback.
 * These operate on one authoritative saved trunk identity, with no
 * topology rebuild, worker restart, PTT action or allocation. Scripting
 * may select only when no external SELECT CV owns the pair. */
bool rrserver_audio_routing_selector_set(const char *trunk_id,unsigned selected);
bool rrserver_audio_routing_selector_get(const char *trunk_id,
                                        unsigned *selected);
/* Set running CV timing in the same headless server graph executor;
 * no hardware permission or PTT is granted by this operation. */
bool rrserver_audio_routing_slew_set(const char *id,double rise_ms,
                                    double fall_ms);
unsigned rrserver_audio_routing_selector_cv_emit(const char *source,
                                                 unsigned source_pin,
                                                 double volts);

/* A saved per-rig backend PCM input cable, NOT a physical card capture
 * edge. Bridge RX and any direct backend producer must pass this gate. */
bool rrserver_audio_routing_rtp_enabled(const char *rig_uuid);
bool rrserver_audio_routing_backend_rx_connected(const char *uuid);
/* Saved L/R native TCI graph cable, not a configuration flag or a
 * WebSocket connection. Either lane may be patched independently. */
bool rrserver_audio_routing_tci_rx_channel(const char *uuid,unsigned channel);
bool rrserver_audio_routing_tci_tx_channel(const char *uuid,unsigned channel);
bool rrserver_audio_routing_tci_waterfall(const char *uuid);
/* True for any saved IQ OUT cable, regardless of destination. */
bool rrserver_audio_routing_tci_iq_connected(const char *uuid);
/* Revalidate the exact physical cable against the ACTIVE revision. Device
 * workers must never deliver PCM through a stale edge after Apply Routing. */
bool rrserver_audio_routing_capture_edge_live(const char *uuid, const char *device,
                                               unsigned rate_hz, unsigned channels, unsigned source_channel, unsigned target_channel,
                                               unsigned gain_percent);
bool rrserver_audio_routing_sink_edge_live(const char *uuid, const char *device,
                                            unsigned rate_hz, unsigned channels, unsigned source_channel, unsigned sink_channel,
                                            unsigned gain_percent);
/* Read-only, bounded PCM topology for one physical rig's current server
 * routing policy (including inherited defaults). The caller validates the
 * rig UUID against the registry; this function never grants rig/room access.
 * Both result and origin query use caller-owned value snapshots. */
bool rrserver_audio_routing_graph_snapshot_rig(const char *rig_uuid, rr_audio_graph_snapshot_t *out);
/* One namespaced PCM topology for all currently registered server rigs,
 * composed from the same shared graph model as the client. It includes
 * default-inherited rigs with no saved per-rig routing override.
 * This is a read-only topology snapshot, not a new DSP executor. */
bool rrserver_audio_routing_graph_snapshot_all(rr_audio_graph_snapshot_t *out);
bool rrserver_audio_routing_graph_origins_rig(const char *rig_uuid, const char *endpoint, unsigned channel_mask, rr_ag_origins_t *out);
/* Explicit, administrator-saved auxiliary source connections only. A script
 * does not inherit generic modem/rig defaults or obtain PTT privileges. */
typedef void (*rrserver_script_pcm_route_visit_fn)(const char *rig_uuid, void *user);
void rrserver_audio_routing_script_routes(const char *source, rrserver_script_pcm_route_visit_fn visit, void *user);
void rrserver_audio_routing_script_status(const char *rig_uuid, const char *source, bool *network, bool *playback);
/* Missing slice rows default to a complete RX chain. */
bool rrserver_audio_routing_sdr_edge(const char *slice, unsigned edge);
/* Returns the explicitly wired rig UUID, or false if unconnected. */
bool rrserver_audio_routing_sdr_frequency_source(const char *slice, char *uuid, size_t capacity);
bool rrserver_audio_routing_sdr_mode_source(const char *slice, char *uuid, size_t capacity);
typedef struct rrserver_vfo_control_link {
   char source_rig[64], destination_rig[64];
   bool mode; /* false: VFO_OUT→FREQ, true: MODE_OUT→MODE */
} rrserver_vfo_control_link_t;
/* The caller gets a copied graph snapshot; never a mutable route_doc ptr. */
size_t rrserver_audio_routing_control_links(rrserver_vfo_control_link_t *out, size_t capacity);

/* Return a configured physical device override, if present. No pointer
 * into mutable graph state escapes the routing lock. */
/* Explicit imported fwdsp endpoints supersede old rig audio.source/sink config. */
/* Atomic first-boot import; never overwrites an existing admin graph. */
bool rrserver_audio_routing_import_save(const char *snapshot);
/* Compare staged names with the live graph before any worker restart. */
/* Optional graph-selected capture lane: -1 inherits, 0 left, 1 right. */
bool rrserver_audio_routing_devices_changed(const char *snapshot);
/* Saved physical output layout, if explicitly present in this rig's
 * revisioned graph. Out values are always initialized on lookup. */
/* HQ mix requirements for a newly staged routing document. */
/* Persist server-owned physical cards independently of rigs. Card selection
 * alone never creates a network stream or opens a microphone. The admin
 * command controls access; only an authenticated owner may update cards. */
bool rrserver_audio_card_set(const char *card, bool selected, const char *profile);
bool rrserver_audio_card_get(const char *card, bool *selected, char *profile, size_t capacity);
/* Passed to the shared headless profile-restoration helper at startup. */
const char *rrserver_audio_card_profile_setting(const char *setting_key);
/* Read-only snapshot of configured physical cards for the signed global
 * service catalog. No PCM streams or access tokens are included. */
typedef void (*rrserver_audio_card_visit_fn)(const char *name, bool selected, const char *profile, void *userdata);
void rrserver_audio_card_foreach(rrserver_audio_card_visit_fn visit, void *userdata);
bool rrserver_audio_routing_document_validate(const char *text, char *error, size_t error_size);
/* Explicit detector instances consume the rig's 16 kHz RX pre-gain tap.
 * Time is monotonic microseconds; a missing/stale source invalidates DETECT.
 * No function here requests or grants transmitter keying. */
bool rrserver_audio_routing_tone_demand(const char *rig_uuid);
void rrserver_audio_routing_tone_feed_bus(const char *rig_uuid, rr_audio_tone_bus_t bus,
   unsigned rate, const int16_t *pcm, size_t frames, unsigned channels, gint64 now_us);
void rrserver_audio_routing_tone_feed(const char *rig_uuid, const int16_t *pcm, size_t frames,
                                      unsigned channels, gint64 now_us);
typedef struct {
   char id[64];
   bool valid, detected;
} rrserver_tone_status_t;
size_t rrserver_audio_routing_tone_status_all(gint64 now_us, rrserver_tone_status_t *out, size_t capacity);
/* Logical CW key request only. A backend must separately authorize and apply it. */
bool rrserver_audio_routing_key_status(const char *uuid, gint64 now_us, bool *valid, bool *high);
bool rrserver_audio_routing_key_edges(const char *uuid, gint64 now_us,
   rr_cw_edge_cursor_t *cursor, rr_cw_edge_batch_t *batch);
bool rrserver_audio_routing_tone_status(const char *id, gint64 now_us, bool *valid, bool *detected);
void rrserver_audio_routing_tone_reset(const char *rig_uuid);
const void *rrserver_audio_routing_process(const void *pcm, size_t bytes, unsigned gain_percent);
/* Missing row => disconnected initial routing; saved row always overrides it.
 * INVALID and DB_ERROR are reported, not silently treated as defaults. */
typedef enum { RR_SRV_AUDIO_ROUTE_DEFAULT, RR_SRV_AUDIO_ROUTE_SAVED, RR_SRV_AUDIO_ROUTE_INVALID, RR_SRV_AUDIO_ROUTE_DB_ERROR } rrserver_audio_load_result_t;
rrserver_audio_load_result_t rrserver_audio_routing_load(void);
#endif
