// SPDX-License-Identifier: GPL-2.0-only
#include <rrserver/sbitx.preflight.h>
#include <glib.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static bool fail(char *error, size_t size, const char *format, ...) {
   if (error && size) {
      va_list ap;
      va_start(ap, format);
      g_vsnprintf(error, size, format, ap);
      va_end(ap);
   }
   return false;
}

/* /proc/asound/cards lines begin with " 0 [cardid         ]:".
 * Compare the bracketed ALSA ID exactly, never choose the first card. */
bool rr_sbitx_alsa_card_index(const char *cards, const char *card_id,
                              unsigned *index) {
   if (!cards || !card_id || !*card_id || !index)
      return false;
   const char *p = cards;
   bool found = false;
   unsigned match = 0;
   while (*p) {
      const char *end = strchr(p, '\n');
      if (!end)
         end = p + strlen(p);
      const char *cursor = p;
      while (cursor < end && g_ascii_isspace(*cursor))
         cursor++;
      if (cursor < end && g_ascii_isdigit(*cursor)) {
         char *after = NULL;
         guint64 number = g_ascii_strtoull(cursor, &after, 10);
         if (after > cursor && after < end && number <= G_MAXUINT &&
             *after == ' ') {
            while (after < end && *after == ' ')
               after++;
            if (after < end && *after == '[') {
               const char *close = memchr(after + 1, ']', end - after - 1);
               if (close) {
                  const char *id_end = close;
                  while (id_end > after + 1 && id_end[-1] == ' ')
                     id_end--;
                  size_t len = (size_t)(id_end - (after + 1));
                  if (strlen(card_id) == len &&
                      !memcmp(after + 1, card_id, len)) {
                     if (found)
                        return false;
                     match = (unsigned)number;
                     found = true;
                  }
               }
            }
         }
      }
      p = *end ? end + 1 : end;
   }
   if (found)
      *index = match;
   return found;
}

static bool char_device(const char *path, char *error, size_t size) {
   struct stat st;
   if (!path || !*path)
      return fail(error, size, "sBitx device path not configured");
   if (stat(path, &st) != 0)
      return fail(error, size, "sBitx device %s: %s", path, g_strerror(errno));
   if (!S_ISCHR(st.st_mode))
      return fail(error, size, "sBitx device %s is not a character device", path);
   return true;
}

bool rr_sbitx_preflight(const char *i2c_bus, const char *gpio_chip,
                        const char *codec_card_id, unsigned codec_device,
                        char *error, size_t error_size) {
   if (error && error_size)
      error[0] = 0;
   /* Audio endpoints are manually configured and wired in the server
    * graph. The radio-control backend needs no ALSA card to initialize.
    * If a legacy codec selection is supplied, verify it explicitly. */
   /* GPIO lines are independent graph resources, not backend devices.
    * A supplied path may be checked for old configurations, but it is
    * never required or claimed by the native sBitx receiver. */
   if (!char_device(i2c_bus, error, error_size)) {
      return false;
   }
   if (gpio_chip && *gpio_chip &&
       !char_device(gpio_chip, error, error_size)) {
      return false;
   }
   if (!codec_card_id || !*codec_card_id) {
      return true;
   }
   gchar *cards = NULL;
   gsize length = 0;
   GError *read_error = NULL;
   if (!g_file_get_contents("/proc/asound/cards", &cards, &length,
                            &read_error)) {
      bool result = fail(error, error_size, "Cannot inspect ALSA cards: %s",
                         read_error ? read_error->message : "unknown error");
      g_clear_error(&read_error);
      return result;
   }
   unsigned card_index = 0;
   bool found = rr_sbitx_alsa_card_index(cards, codec_card_id, &card_index);
   g_free(cards);
   if (!found)
      return fail(error, error_size, "sBitx ALSA card ID %s not found uniquely",
                  codec_card_id);
   gchar *capture = g_strdup_printf("/dev/snd/pcmC%uD%uc",
                                     card_index, codec_device);
   gchar *playback = g_strdup_printf("/dev/snd/pcmC%uD%up",
                                      card_index, codec_device);
   bool ok = char_device(capture, error, error_size) &&
             char_device(playback, error, error_size);
   g_free(capture);
   g_free(playback);
   return ok;
}
