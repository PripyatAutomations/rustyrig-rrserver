//      This is part of rustyrig-fw. https://github.com/pripyatautomations/rustyrig-fw
//
// SPDX-License-Identifier: GPL-2.0-only
// Server recording policy; transport codec and RF mode are separate choices.
#ifndef RRSERVER_RECORDING_H
#define RRSERVER_RECORDING_H
#include <strings.h>
#include <librustyaxe/core.h>
#include <librrprotocol/vfo.h>
#include <rrserver/cfg.rig.h>
static inline bool rrserver_recording_enabled(bool tx) {
   const char *scoped = tx ? "fwdsp:recording.tx" : "fwdsp:recording.rx";
   const char *configured = cfg_get(scoped);

   if (configured && *configured) {
      return cfg_get_bool(scoped, false);
   }

   return cfg_get_bool(tx ? "record.tx" : "record.rx", tx);
}

/* Per-rig policy overrides the server default, including the old
 * fwdsp:recording.* compatibility settings. The editor can restore inheritance. */
static inline const char *rrserver_recording_rig_policy(const char *alias, bool tx) {
   const char *key = tx ? "record.tx" : "record.rx";
   const char *configured = alias && *alias ? rr_rig_config_get(alias, key) : NULL;
   if (!configured || !*configured || !strcasecmp(configured, "inherit")) {
      return "inherit";
   }
   return rr_rig_config_get_bool(alias, key, rrserver_recording_enabled(tx)) ? "true" : "false";
}
static inline bool rrserver_recording_enabled_for_rig(const char *alias, bool tx) {
   const char *policy = rrserver_recording_rig_policy(alias, tx);
   if (!strcmp(policy, "inherit")) {
      return rrserver_recording_enabled(tx);
   }
   return !strcmp(policy, "true");
}

static inline const char *rrserver_recording_codec(rr_mode_t mode) {
   if (mode == MODE_DU || mode == MODE_DL || mode == MODE_FT4 || mode == MODE_FT8) {
      return "flac";
   }
   const char *codec = cfg_get("fwdsp:recording.codec");

   if (!codec || !*codec) {
      codec = cfg_get("recording.codec");
   }

   if (!codec || !*codec) {
      return "ogg";
   }

   return !strcasecmp(codec, "ogg") ? "ogg" : "flac";
}

#endif
