// SPDX-License-Identifier: GPL-2.0-only
/* Native sBitx RX codec diagnostic. No playback, TX, CAT or implicit
 * device selection. Run only with physical TX inhibit and RX GPIO state.
 * The left lane is real IF; right lane is microphone, not quadrature. */
#include <alsa/asoundlib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include "sbitx.rx-dsp.h"

static volatile sig_atomic_t stop;
static void stop_handler(int sig) { (void)sig; stop = 1; }

static int set_control(snd_mixer_t *m, const char *name, unsigned value) {
   snd_mixer_selem_id_t *id;
   snd_mixer_selem_id_alloca(&id);
   snd_mixer_selem_id_set_index(id, 0);
   snd_mixer_selem_id_set_name(id, name);
   snd_mixer_elem_t *e = snd_mixer_find_selem(m, id);
   if (!e) return -ENOENT;
   if (snd_mixer_selem_is_enumerated(e)) {
      if (value >= snd_mixer_selem_get_enum_items(e)) return -EINVAL;
      return snd_mixer_selem_set_enum_item(e, SND_MIXER_SCHN_FRONT_LEFT, value);
   }
   if (snd_mixer_selem_has_capture_switch(e))
      return snd_mixer_selem_set_capture_switch_all(e, value != 0);
   if (snd_mixer_selem_has_playback_switch(e))
      return snd_mixer_selem_set_playback_switch_all(e, value != 0);
   long min, max;
   if (snd_mixer_selem_has_capture_volume(e)) {
      snd_mixer_selem_get_capture_volume_range(e, &min, &max);
      return snd_mixer_selem_set_capture_volume_all(e, min + (max - min) * value / 100);
   }
   if (snd_mixer_selem_has_playback_volume(e)) {
      snd_mixer_selem_get_playback_volume_range(e, &min, &max);
      return snd_mixer_selem_set_playback_volume_all(e, min + (max - min) * value / 100);
   }
   return -ENOTSUP;
}

static int codec_rx(const char *card, unsigned gain) {
   snd_mixer_t *m = NULL;
   int rc = snd_mixer_open(&m, 0);
   if (rc < 0) return rc;
   if ((rc = snd_mixer_attach(m, card)) < 0 ||
       (rc = snd_mixer_selem_register(m, NULL, NULL)) < 0 ||
       (rc = snd_mixer_load(m)) < 0) goto done;
   // Stock receive mixer topology, with playback muted for bring-up.
   const struct { const char *name; unsigned value; } settings[] = {
      {"Master", 0}, {"Input Mux", 0}, {"Line", 1}, {"Mic", 0},
      {"Mic Boost", 0}, {"Playback Deemphasis", 0},
      {"Output Mixer HiFi", 1}, {"Output Mixer Line Bypass", 0}, {"Output Mixer Mic Sidetone", 0},
      {"Capture", gain}
   };
   for (unsigned i = 0; i < sizeof(settings)/sizeof(settings[0]); i++) {
      if (gain > 100 && !strcmp(settings[i].name, "Capture")) continue;
      rc = set_control(m, settings[i].name, settings[i].value);
      if (rc < 0) {
         fprintf(stderr, "Mixer '%s': %s\n", settings[i].name, snd_strerror(rc));
         break;
      }
   }
done:
   snd_mixer_close(m);
   return rc;
}

static int capture_open(snd_pcm_t **pcm, const char *device) {
   int rc = snd_pcm_open(pcm, device, SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK);
   if (rc < 0) return rc;
   snd_pcm_hw_params_t *p;
   snd_pcm_hw_params_alloca(&p);
   if ((rc = snd_pcm_hw_params_any(*pcm, p)) < 0 ||
       (rc = snd_pcm_hw_params_set_access(*pcm, p, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
       (rc = snd_pcm_hw_params_set_format(*pcm, p, SND_PCM_FORMAT_S32_LE)) < 0 ||
       (rc = snd_pcm_hw_params_set_channels(*pcm, p, 2)) < 0 ||
       (rc = snd_pcm_hw_params_set_rate(*pcm, p, 96000, 0)) < 0 ||
       (rc = snd_pcm_hw_params(*pcm, p)) < 0 ||
       (rc = snd_pcm_prepare(*pcm)) < 0) {
      snd_pcm_close(*pcm);
      *pcm = NULL;
   }
   return rc;
}

int main(int argc, char **argv) {
   bool audio = (argc == 5 || argc == 6) && !strcmp(argv[1], "--rx-pcm");
   bool probe = (argc == 4 || argc == 5) && !strcmp(argv[1], "--rx-probe");
   bool raw = (argc == 4 || argc == 5) && !strcmp(argv[1], "--rx-if");
   if ((!audio && !probe && !raw) ||
       strncmp(argv[2], "hw:", 3) || strncmp(argv[3], "hw:", 3)) {
      fprintf(stderr, "Usage: rrsbitx --rx-probe hw:CARD hw:CARD,DEVICE [gain-percent]\n"
                      "       rrsbitx --rx-pcm hw:CARD hw:CARD,DEVICE usb|lsb [gain-percent]\n"
                      "       rrsbitx --rx-if hw:CARD hw:CARD,DEVICE [gain-percent]\n"
                      "Requires physically inhibited transmitter and established RX GPIO state.\n");
      return 2;
   }
   // Require the capture device to belong to the same named mixer card.
   size_t len = strlen(argv[2]);
   if (len <= 3 || strchr(argv[2], ',') || strncmp(argv[2], argv[3], len) ||
       argv[3][len] != ',' || !argv[3][len + 1]) {
      fprintf(stderr, "Mixer and PCM must specify the same hardware card\n");
      return 2;
   }
   if (audio && strcmp(argv[4], "usb") && strcmp(argv[4], "lsb")) return 2;
   unsigned gain = 101; // Preserve existing capture gain unless explicitly requested.
   if (argc == (audio ? 6 : 5)) {
      const char *arg = argv[argc-1];
      char *end;
      errno = 0;
      unsigned long n = strtoul(arg, &end, 10);
      if (!*arg || *end || errno || n > 100) return 2;
      gain = (unsigned)n;
   }
   rr_sbitx_rx_dsp_t dsp;
   if (audio && !rr_sbitx_rx_init(&dsp, !strcmp(argv[4], "usb"))) return 2;
   signal(SIGINT, stop_handler);
   signal(SIGTERM, stop_handler);
   signal(SIGPIPE, SIG_IGN);
   snd_pcm_t *pcm = NULL;
   int rc = capture_open(&pcm, argv[3]);
   if (rc < 0) goto fail;
   rc = codec_rx(argv[2], gain);
   if (rc < 0) goto fail;
   rc = snd_pcm_start(pcm);
   if (rc < 0) goto fail;
   // Measure one second of native IF; never send samples to a sound sink.
   int32_t data[2048];
   unsigned total = 0, waits = 0;
   double squares = 0, peak = 0;
   while (!stop && (raw || audio || total < 96000) && waits < 20) {
      rc = snd_pcm_wait(pcm, 250);
      if (rc < 0) goto fail;
      if (!rc) { waits++; continue; }
      snd_pcm_sframes_t n = snd_pcm_readi(pcm, data, 1024);
      if (n == -EAGAIN) { waits++; continue; }
      if (n < 0) { rc = (int)n; goto fail; }
      if (!n) { waits++; continue; }
      if (raw) {
         /* Native two-lane S32_LE frames: real IF, microphone.
          * No gain scaling, mixing, filter or rate conversion here. */
         if (fwrite(data, 2*sizeof(int32_t), (size_t)n, stdout) != (size_t)n ||
             fflush(stdout)) {
            rc = -EPIPE;
            goto fail;
         }
         waits = 0;
         continue;
      }
      if (audio) {
         int16_t out[1024];
         size_t count = 0;
         for (snd_pcm_sframes_t i = 0; i < n; i++)
            if (rr_sbitx_rx_sample(&dsp, data[2*i], &out[count])) count++;
         if (count && (fwrite(out, sizeof(*out), count, stdout) != count || fflush(stdout))) {
            rc = -EPIPE;
            goto fail;
         }
         waits = 0;
         continue;
      }
      for (snd_pcm_sframes_t i = 0; i < n; i++) {
         double v = data[2*i] / 2147483648.0;
         squares += v*v;
         if (fabs(v) > peak) peak = fabs(v);
      }
      total += (unsigned)n;
   }
   if ((audio || raw) && stop) { snd_pcm_close(pcm); return 0; }
   if (total < 96000) { rc = -ETIMEDOUT; goto fail; }
   printf("RX IF: %u frames, 96000 Hz stereo S32_LE, left RMS %.2f dBFS, peak %.2f dBFS\n",
          total, 20*log10(fmax(sqrt(squares/total), 1e-12)), 20*log10(fmax(peak, 1e-12)));
   snd_pcm_close(pcm);
   return 0;
fail:
   fprintf(stderr, "sBitx RX codec probe failed: %s\n", snd_strerror(rc));
   if (pcm) snd_pcm_close(pcm);
   return 1;
}
