// rrserver/rig.properties.h: backend-neutral per-rig property state
//      This is part of rustyrig-fw. https://github.com/pripyatautomations/rustyrig-fw
//
// SPDX-License-Identifier: GPL-2.0-only
#if !defined(__rrserver_rig_properties_h)
#define __rrserver_rig_properties_h

#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include <librustyrig/block.registry.h>

#define RR_PROPERTY_CHANGED_EVENT "rig.property.changed"
#define RR_PROPERTY_NAME_MAX 64

/* Canonical rig-level property names. */
#define RR_PROP_RX_VFO "rx.vfo"
#define RR_PROP_TX_VFO "tx.vfo"
#define RR_PROP_PTT "ptt"
#define RR_PROP_SIGNAL "signal"
#define RR_PROP_DISPLAY_BRIGHTNESS "display.brightness"
#define RR_PROP_SPEAKER_VOLUME "audio.speaker.volume"

/* Canonical suffixes used with rr_property_vfo_name(). */
#define RR_PROP_VFO_FREQUENCY "frequency"
#define RR_PROP_VFO_MODE "mode"
#define RR_PROP_VFO_WIDTH "width"

struct rr_backend;
typedef struct rr_server_rig rr_server_rig_t;
/* Rig-wide emergency interlock. Key-up and read-only polls remain allowed. */
bool rr_rig_halted(const rr_server_rig_t *rig);
void rr_rig_set_halted(rr_server_rig_t *rig, bool halted);
struct rr_server_vfo;
typedef struct rr_server_vfo rr_server_vfo_t;

/* Shared descriptor, snapshot and control result are defined by the
 * block registry; rig/VFO ownership and observation remain server-side. */
bool rr_rig_property_foreach(const rr_server_rig_t *, rr_property_iter_fn, void *);
bool rr_vfo_property_foreach(const rr_server_vfo_t *, rr_property_iter_fn, void *);

/* String observations are rig-owned; snapshot strings remain valid until
 * the next change to that property or until the rig is freed. */
typedef enum rr_property_update {
   RR_PROPERTY_ERROR = -1,
   RR_PROPERTY_UNCHANGED = 0,
   RR_PROPERTY_CHANGED = 1,
} rr_property_update_t;

typedef struct rr_control_request {
   rr_server_rig_t *rig;
   /* Canonical VFO target. When present, property is local to this VFO. Legacy callers may leave this NULL and use vfo.A.frequency paths. */
   rr_server_vfo_t *vfo;
   const char *property;
   val_type_t value_type;
   dict_value_t value;
   const char *source;
   void *context;
   void (*complete)(rr_control_result_t result, void *user);
   void *complete_user;
} rr_control_request_t;

typedef rr_control_result_t (*rr_rig_control_handler_t)(const rr_control_request_t *request, void *user);

extern rr_server_rig_t *rr_server_rig_new(const char *id, const char *name);
extern void rr_server_rig_free(rr_server_rig_t *rig);
extern const char *rr_server_rig_id(const rr_server_rig_t *rig);
extern const char *rr_server_rig_name(const rr_server_rig_t *rig);
/* Change the live descriptive name without replacing rig/VFO identities. */
extern bool rr_server_rig_set_name(rr_server_rig_t *rig, const char *name);
extern void rr_server_rig_set_backend(rr_server_rig_t *rig, struct rr_backend *backend);
extern struct rr_backend *rr_server_rig_backend(const rr_server_rig_t *rig);

/* Returns true on error, matching existing rrserver setup conventions. */
extern bool rr_rig_property_define(rr_server_rig_t *rig, const rr_property_descriptor_t *descriptor);
extern bool rr_rig_define_vfo_properties(rr_server_rig_t *rig, char vfo_id);
extern bool rr_rig_property_describe(const rr_server_rig_t *rig, const char *name, rr_property_descriptor_t *descriptor);

extern rr_property_update_t rr_rig_property_observe(rr_server_rig_t *rig, const char *name, val_type_t type, const dict_value_t *value);
extern rr_property_update_t rr_rig_property_unavailable(rr_server_rig_t *rig, const char *name);
extern bool rr_rig_property_read(const rr_server_rig_t *rig, const char *name, rr_property_snapshot_t *snapshot);

extern bool rr_vfo_property_define(rr_server_vfo_t *vfo, const rr_property_descriptor_t *descriptor);
// Explicit same-type schema refresh for capabilities learned after startup.
// Retains observed state/version; callers mark stale observations unavailable.
extern bool rr_vfo_property_redefine(rr_server_vfo_t *vfo, const rr_property_descriptor_t *descriptor);
extern bool rr_vfo_property_describe(const rr_server_vfo_t *vfo, const char *name, rr_property_descriptor_t *descriptor);
extern rr_property_update_t rr_vfo_property_observe(rr_server_vfo_t *vfo, const char *name, val_type_t type, const dict_value_t *value);
extern rr_property_update_t rr_vfo_property_unavailable(rr_server_vfo_t *vfo, const char *name);
extern bool rr_vfo_property_read(const rr_server_vfo_t *vfo, const char *name, rr_property_snapshot_t *snapshot);

extern bool rr_property_vfo_name(char *buf, size_t len, char vfo_id, const char *field);
extern bool rr_property_parse_vfo(const char *name, char *vfo_id, const char **field);

extern void rr_server_rig_set_control_handler(rr_server_rig_t *rig, rr_rig_control_handler_t handler, void *user);
extern rr_control_result_t rr_rig_control(const rr_control_request_t *request);

/* Live owner pointers are required; callers enforce access permissions. */
extern const rr_block_property_provider_t rr_rig_block_property_provider;
extern const rr_block_property_provider_t rr_vfo_block_property_provider;

#endif // !defined(__rrserver_rig_properties_h)
