//      This is part of rustyrig-fw. https://github.com/pripyatautomations/rustyrig-fw
//
// SPDX-License-Identifier: GPL-2.0-only
#ifndef __rrserver_media_h
#define __rrserver_media_h

#include <librrprotocol/rrprotocol.h>
#include <rrbridge/spectrum.row.h>
struct rr_server_rig;

extern void rrserver_media_record_ptt(rr_vfo_t vfo, bool ptt, rrconn_t *talker, const char *recording_id);
extern bool rrserver_media_activate_ptt(rr_vfo_t vfo, rrconn_t *talker);
extern void rrserver_media_recording_tick(void);
extern bool rrserver_media_audio_init(void);
/* Install native generator module watcher on the running reactor context. */
extern void rrserver_media_native_generators_start(void);
/* Drain native capture on the server core tick; never from host PCM worker. */
extern void rrserver_media_host_audio_poll(void);
/* Rebuild physical Pulse/PipeWire workers after a validated device choice.
 * Must only be called by an authorized admin with no active talker. */
extern bool rrserver_media_audio_reload_devices(void);
/* Actual native physical endpoint state, not whether a worker was created.
 * Returns false if the rig has no graph-owned card in this direction. */
extern bool rrserver_media_audio_rig_device_ready(const char *rig_uuid, bool capture, bool *ready, bool *failed);
/* Activate audio endpoints for one newly registered rig without stopping
 * unrelated rigs, hardware streams, or existing mixer clocks. */
extern bool rrserver_media_audio_start_rig(struct rr_server_rig *radio);
extern void rrserver_media_audio_shutdown(void);
/* Register/remove mixer host lifetime independently of DSP worker names.
 * Detached rigs reject late PCM callbacks until a new registry entry is
 * explicitly attached, without stopping potentially shared sound devices. */
extern void rrserver_media_audio_attach_rig(struct rr_server_rig *radio);
extern void rrserver_media_audio_detach_rig(struct rr_server_rig *radio);
extern void rrserver_media_rx_pcm(struct rr_server_rig *radio, const void *samples, size_t len);
/* TCI RX PCM enters the same explicitly patched backend capture route.
 * Distinct producer format keeps its FIR independent of physical capture.
 * Only mono S16LE/F32LE and supported source rates are admitted. */
extern void rrserver_media_rx_pcm_tci(struct rr_server_rig *radio,
                                     const void *samples, size_t len,
                                     unsigned rate, unsigned sample_format,
                                     unsigned channels);
/* Bounded TCI IQ ingress: manager-context FFT and RF media subscription,
 * gated by an explicitly connected IQ OUT -> Waterfall IQ IN cable. */
extern void rrserver_media_tci_iq_frame(const char *rig_uuid,
                                       uint64_t center_hz,
                                       const uint8_t *packet,size_t length);
/* Cumulative actual encoded AUDIO frames (not PCM sample frames).
 * RX sent counts successful subscriber deliveries; TX received counts
 * decoder-ingress acceptance. Both are per rig UUID since server start. */
extern void rrserver_media_audio_network_frame_stats(const char *rig_uuid,
                                                      uint64_t *rx_deliveries,
                                                      uint64_t *tx_received);
/* Named RX-only 16 kHz graph producer (SDR slice, modem, etc). */
extern void rrserver_media_audio_source_16k(const char *name, const char *rig_alias, const void *pcm, size_t bytes);
/* Script PCM is an explicitly patched producer; mixer SRC accepts 16/44.1/48k.
 * This API never asserts PTT and ignores unconnected script outputs. */
extern void rrserver_media_audio_script_source(const char *id, const char *rig_alias, const int16_t *pcm, size_t frames, unsigned rate);
/* Independent RX-only RTL-SDR slice pipelines. A slice has its own 16 kHz
 * mixer, media channel UUID and fwdsp encoder; no rig mixer is involved. */
extern bool rrserver_media_sdr_register(const char *slice_name);
/* One bounded status string for active SDR subscriber transports.
 * Caller frees the returned string; it is only produced on UI refresh. */
extern char *rrserver_media_audio_sdr_network_frames_batch(void);
/* One RF waterfall channel for each physical software-sliced SDR, not per
 * virtual slice. The channel uses the existing generic rf01 codec. */
extern bool rrserver_media_sdr_waterfall_register(const char *base, const char *room);
extern void rrserver_media_sdr_waterfall_remove(const char *base);
extern bool rrserver_media_sdr_waterfall_requested(const char *base);
extern bool rrserver_media_sdr_waterfall_push(const char *base, const rr_bridge_spectrum_row *row);

/* Resolve the canonical RX room for an already provisioned slice. */
extern bool rrserver_media_sdr_room(const char *slice_name, char *room, size_t capacity);
/* True only while a real RTL-SDR RX slice has this listening room. */
extern bool rrserver_media_sdr_room_active(const char *room);
extern void rrserver_media_sdr_remove(const char *slice_name);
extern bool rrserver_media_sdr_push(const char *slice_name, const void *pcm, size_t bytes);
extern bool rrserver_media_rx_requested(struct rr_server_rig *radio);
extern bool rrserver_media_init(void);
struct rr_mediachan;
/* One existing RX transport carries either the physical radio capture
 * (idle) or the admitted talker's decoded TX PCM (keyed). During TX a
 * half-duplex rig cannot deliver independent physical RX, including
 * from another VFO. A VFO-specific channel may only carry its talker.
 *
 * The server does not PAUSE the channel: subscriptions, decoder taps and
 * recordings remain active, and each client controls its own monitor. */
static inline bool rrserver_media_halfduplex_rx_select(
   bool rig_keyed, unsigned tx_vfo, unsigned rx_vfo, bool decoded_tx) {
   if (!rig_keyed) {
      return !decoded_tx;
   }
   if (rx_vfo != RR_BINFRAME_VFO_NA && rx_vfo != tx_vfo) {
      return false;
   }
   return decoded_tx;
}
extern bool rrserver_media_uuid_assign(struct rr_mediachan *channel, const char *scope_uuid, const char *role);
extern bool rrserver_media_uuid_assign_node(struct rr_mediachan *channel, const char *role);
bool rrserver_media_add_rig(struct rr_server_rig *radio);
extern void rrserver_media_register_events(void);

#endif
