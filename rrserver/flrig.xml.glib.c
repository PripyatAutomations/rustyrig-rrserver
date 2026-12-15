// SPDX-License-Identifier: GPL-2.0-only
/* Minimal, strict XML-RPC scalar codec for flrig. HTTP lives elsewhere.
 * Deliberately uses GLib already linked by rrserver, not a new dependency. */
#include "flrig.xml.h"
#include <glib.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <math.h>

static char *glib_encode(const char *method, const rr_flrig_xml_value_t *args,
                         size_t count, size_t *bytes) {
   if (!method || !*method || (count && !args) || count > 16) return NULL;
   for (const unsigned char *p = (const unsigned char *)method; *p; p++)
      if (!g_ascii_isalnum(*p) && *p != '.' && *p != '_') return NULL;
   GString *out = g_string_new("<?xml version=\"1.0\"?><methodCall><methodName>");
   g_string_append(out, method);
   g_string_append(out, "</methodName><params>");
   for (size_t i = 0; i < count; i++) {
      const rr_flrig_xml_value_t *a = &args[i];
      g_string_append(out, "<param><value>");
      if (a->type == RR_FLRIG_XML_STRING) {
         char *escaped = g_markup_escape_text(a->text ? a->text : "", -1);
         g_string_append_printf(out, "<string>%s</string>", escaped);
         g_free(escaped);
      } else if (a->type == RR_FLRIG_XML_INT) {
         g_string_append_printf(out, "<int>%lld</int>", a->integer);
      } else if (a->type == RR_FLRIG_XML_DOUBLE && isfinite(a->real)) {
         char buf[G_ASCII_DTOSTR_BUF_SIZE];
         g_ascii_dtostr(buf, sizeof(buf), a->real);
         g_string_append_printf(out, "<double>%s</double>", buf);
      } else {
         g_string_free(out, TRUE);
         return NULL;
      }
      g_string_append(out, "</value></param>");
   }
   g_string_append(out, "</params></methodCall>");
   if (bytes) *bytes = out->len;
   return g_string_free(out, FALSE);
}

typedef struct {
   unsigned depth, value_depth, typed_depth;
   bool fault, have_value, in_fault_string, method_response, params_seen;
   rr_flrig_xml_type_t type;
   GString *value;
   GString *fault_text;
} parse_state_t;

static void parser_start(GMarkupParseContext *ctx, const gchar *name,
                         const gchar **attrs, const gchar **attr_values,
                         gpointer user, GError **err) {
   (void)ctx; (void)attrs; (void)attr_values; (void)err;
   parse_state_t *s = user;
   s->depth++;
   if (s->depth == 1 && !strcmp(name, "methodResponse")) s->method_response = true;
   if (s->depth == 2 && !strcmp(name, "params")) s->params_seen = true;
   if (!strcmp(name, "fault")) s->fault = true;
   if (!strcmp(name, "value") && !s->value_depth) s->value_depth = s->depth;
   if (s->value_depth && s->depth == s->value_depth + 1 && !s->have_value) {
      if (!strcmp(name, "string")) s->type = RR_FLRIG_XML_STRING;
      else if (!strcmp(name, "int") || !strcmp(name, "i4") || !strcmp(name, "boolean")) s->type = RR_FLRIG_XML_INT;
      else if (!strcmp(name, "double")) s->type = RR_FLRIG_XML_DOUBLE;
      if (s->type) s->typed_depth = s->depth;
   }
   if (s->fault && !strcmp(name, "string")) s->in_fault_string = true;
}

static void parser_text(GMarkupParseContext *ctx, const gchar *text, gsize len,
                        gpointer user, GError **err) {
   (void)ctx; (void)err;
   parse_state_t *s = user;
   if (s->fault && s->in_fault_string) g_string_append_len(s->fault_text, text, len);
   if (s->value_depth && !s->have_value &&
       ((s->typed_depth && s->depth == s->typed_depth) ||
        (!s->typed_depth && s->depth == s->value_depth)))
      g_string_append_len(s->value, text, len);
}

static void parser_end(GMarkupParseContext *ctx, const gchar *name,
                       gpointer user, GError **err) {
   (void)ctx; (void)err;
   parse_state_t *s = user;
   if (s->fault && !strcmp(name, "string")) s->in_fault_string = false;
   if (s->depth == s->typed_depth) s->typed_depth = 0;
   if (s->value_depth && s->depth == s->value_depth && !strcmp(name, "value")) {
      if (!s->have_value) {
         s->have_value = true;
         if (!s->type) s->type = RR_FLRIG_XML_STRING;
      }
      s->value_depth = 0;
   }
   if (s->depth) s->depth--;
}

static bool glib_decode(const char *xml, size_t bytes, rr_flrig_xml_value_t *out,
                        char **error) {
   if (error) *error = NULL;
   if (!xml || !out || !bytes || bytes > 1024 * 1024) return false;
   *out = (rr_flrig_xml_value_t){0};
   parse_state_t state = {.value = g_string_new(NULL), .fault_text = g_string_new(NULL)};
   GMarkupParser parser = {.start_element = parser_start, .end_element = parser_end,
                           .text = parser_text};
   GMarkupParseContext *ctx = g_markup_parse_context_new(&parser, 0, &state, NULL);
   GError *parse_error = NULL;
   gboolean ok = g_markup_parse_context_parse(ctx, xml, bytes, &parse_error) &&
                 g_markup_parse_context_end_parse(ctx, &parse_error);
   if (!ok || state.fault || !state.method_response ||
       (!state.have_value && !state.params_seen)) {
      if (error) *error = g_strdup(state.fault && state.fault_text->len ?
                              state.fault_text->str :
                              parse_error ? parse_error->message :
                              state.fault ? "XML-RPC fault" : "Missing XML-RPC result");
      ok = FALSE;
   } else if (!state.have_value) {
      /* flrig documents several setters with no return value (n:i).
       * An empty XML-RPC params response is a valid success. */
      out->type = RR_FLRIG_XML_NONE;
   } else {
      const char *v = state.value->str;
      char *end = NULL;
      out->type = state.type;
      if (state.type == RR_FLRIG_XML_INT) {
         errno = 0;
         out->integer = g_ascii_strtoll(v, &end, 10);
         ok = end != v && !*end && !errno;
      } else if (state.type == RR_FLRIG_XML_DOUBLE) {
         errno = 0;
         out->real = g_ascii_strtod(v, &end);
         ok = end != v && !*end && !errno && isfinite(out->real);
      } else {
         out->type = RR_FLRIG_XML_STRING;
         out->text = g_strdup(v);
      }
      if (!ok) {
         if (error) *error = g_strdup("Invalid numeric XML-RPC result");
         *out = (rr_flrig_xml_value_t){0};
      }
   }
   g_clear_error(&parse_error);
   g_markup_parse_context_free(ctx);
   g_string_free(state.value, TRUE);
   g_string_free(state.fault_text, TRUE);
   return ok != FALSE;
}
static const rr_flrig_xml_codec_t glib_codec = {
   .name = "glib", .encode = glib_encode, .decode = glib_decode
};
const rr_flrig_xml_codec_t *rr_flrig_xml_codec_glib(void) {
   return &glib_codec;
}
const rr_flrig_xml_codec_t *rr_flrig_xml_codec(void) {
#ifdef RR_FLRIG_XML_LIBXML2
   return rr_flrig_xml_codec_libxml2();
#else
   return rr_flrig_xml_codec_glib();
#endif
}
void rr_flrig_xml_value_clear(rr_flrig_xml_value_t *value) {
   if (!value) return;
   if (value->type == RR_FLRIG_XML_STRING) g_free((char *)value->text);
   *value = (rr_flrig_xml_value_t){0};
}
