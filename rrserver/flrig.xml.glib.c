// SPDX-License-Identifier: GPL-2.0-only
/* XML-RPC writer + GLib GMarkup response parser. HTTP is a separate layer.
 * Rejects malformed documents, oversized input and unbounded nesting.
 * Python is used only for the separate mock test fixture. */
#include "flrig.xml.h"
#include <glib.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <math.h>

static bool encode_value(GString *out, const rr_flrig_xml_value_t *a, unsigned depth) {
   if (!a || depth > 32) return false;
   g_string_append(out, "<value>");
   switch (a->type) {
   case RR_FLRIG_XML_STRING: {
      char *escaped = g_markup_escape_text(a->text ? a->text : "", -1);
      g_string_append_printf(out, "<string>%s</string>", escaped);
      g_free(escaped);
      break;
   }
   case RR_FLRIG_XML_INT:
      g_string_append_printf(out, "<int>%lld</int>", a->integer);
      break;
   case RR_FLRIG_XML_BOOL:
      g_string_append_printf(out, "<boolean>%d</boolean>", a->integer != 0);
      break;
   case RR_FLRIG_XML_DOUBLE: {
      if (!isfinite(a->real)) return false;
      char buf[G_ASCII_DTOSTR_BUF_SIZE];
      g_ascii_dtostr(buf, sizeof(buf), a->real);
      g_string_append_printf(out, "<double>%s</double>", buf);
      break;
   }
   case RR_FLRIG_XML_ARRAY:
      if (a->item_count > 4096 || (a->item_count && !a->items)) return false;
      g_string_append(out, "<array><data>");
      for (size_t i = 0; i < a->item_count; i++)
         if (!encode_value(out, &a->items[i], depth + 1)) return false;
      g_string_append(out, "</data></array>");
      break;
   case RR_FLRIG_XML_STRUCT:
      if (a->item_count > 4096 || (a->item_count && !a->items)) return false;
      g_string_append(out, "<struct>");
      for (size_t i = 0; i < a->item_count; i++) {
         if (!a->items[i].name) return false;
         char *escaped = g_markup_escape_text(a->items[i].name, -1);
         g_string_append_printf(out, "<member><name>%s</name>", escaped);
         g_free(escaped);
         if (!encode_value(out, &a->items[i], depth + 1)) return false;
         g_string_append(out, "</member>");
      }
      g_string_append(out, "</struct>");
      break;
   case RR_FLRIG_XML_NONE:
      g_string_append(out, "<nil/>");
      break;
   default:
      return false;
   }
   g_string_append(out, "</value>");
   return true;
}

static char *glib_encode(const char *method, const rr_flrig_xml_value_t *args,
                         size_t count, size_t *bytes) {
   if (!method || !*method || (count && !args) || count > 16) return NULL;
   for (const unsigned char *p = (const unsigned char *)method; *p; p++)
      if (!g_ascii_isalnum(*p) && *p != '.' && *p != '_') return NULL;
   GString *out = g_string_new("<?xml version=\"1.0\"?><methodCall><methodName>");
   g_string_append(out, method);
   g_string_append(out, "</methodName><params>");
   for (size_t i = 0; i < count; i++) {
      g_string_append(out, "<param>");
      if (!encode_value(out, &args[i], 0)) {
         g_string_free(out, TRUE);
         return NULL;
      }
      g_string_append(out, "</param>");
   }
   g_string_append(out, "</params></methodCall>");
   if (bytes) *bytes = out->len;
   return g_string_free(out, FALSE);
}

void rr_flrig_xml_value_clear(rr_flrig_xml_value_t *v) {
   if (!v) return;
   for (size_t i = 0; i < v->item_count; i++)
      rr_flrig_xml_value_clear(&v->items[i]);
   g_free(v->items);
   g_free((char *)v->text);
   g_free(v->name);
   *v = (rr_flrig_xml_value_t){0};
}
static void free_value_ptr(gpointer ptr) {
   rr_flrig_xml_value_t *v = ptr;
   if (!v) return;
   rr_flrig_xml_value_clear(v);
   g_free(v);
}
static void free_member_name(gpointer ptr) {
   if (ptr) g_string_free(ptr, TRUE);
}
typedef struct {
   rr_flrig_xml_type_t type;
   bool typed;
   unsigned depth;
   char *name;
   GString *text;
   GPtrArray *items;
} value_frame_t;
static void free_frame(gpointer ptr) {
   value_frame_t *f = ptr;
   if (!f) return;
   g_free(f->name);
   g_string_free(f->text, TRUE);
   g_ptr_array_unref(f->items);
   g_free(f);
}
typedef struct {
   unsigned depth, name_depth;
   bool response, params, fault;
   GPtrArray *stack, *member_names;
   rr_flrig_xml_value_t *root;
} parse_state_t;
static value_frame_t *top_frame(parse_state_t *s) {
   return s->stack->len ? g_ptr_array_index(s->stack, s->stack->len - 1) : NULL;
}
static void parser_start(GMarkupParseContext *ctx, const gchar *name,
                         const gchar **attrs, const gchar **attr_values,
                         gpointer user, GError **error) {
   (void)ctx; (void)attrs; (void)attr_values;
   parse_state_t *s = user;
   s->depth++;
   if (s->depth > 64) {
      g_set_error_literal(error, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT,
                          "XML-RPC nesting limit exceeded");
      return;
   }
   if (s->depth == 1 && !strcmp(name, "methodResponse")) s->response = true;
   if (s->depth == 2 && !strcmp(name, "params")) s->params = true;
   if (!strcmp(name, "fault")) s->fault = true;
   if (!strcmp(name, "member")) {
      if (s->member_names->len >= 4096) {
         g_set_error_literal(error, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT,
                             "XML-RPC member limit exceeded");
         return;
      }
      g_ptr_array_add(s->member_names, g_string_new(NULL));
   }
   if (!strcmp(name, "name") && s->member_names->len) s->name_depth = s->depth;
   if (!strcmp(name, "value")) {
      value_frame_t *parent = top_frame(s);
      if (s->stack->len >= 32) {
         g_set_error_literal(error, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT,
                             "XML-RPC value nesting limit exceeded");
         return;
      }
      value_frame_t *f = g_new0(value_frame_t, 1);
      f->depth = s->depth;
      f->text = g_string_new(NULL);
      f->items = g_ptr_array_new_with_free_func(free_value_ptr);
      if (parent && parent->type == RR_FLRIG_XML_STRUCT && s->member_names->len) {
         GString *member = g_ptr_array_index(s->member_names, s->member_names->len - 1);
         f->name = g_strdup(member->str);
      }
      g_ptr_array_add(s->stack, f);
      return;
   }
   value_frame_t *f = top_frame(s);
   if (!f || s->depth != f->depth + 1 || f->typed) return;
   if (!strcmp(name, "string")) f->type = RR_FLRIG_XML_STRING;
   else if (!strcmp(name, "int") || !strcmp(name, "i4") || !strcmp(name, "i8"))
      f->type = RR_FLRIG_XML_INT;
   else if (!strcmp(name, "boolean")) f->type = RR_FLRIG_XML_BOOL;
   else if (!strcmp(name, "double")) f->type = RR_FLRIG_XML_DOUBLE;
   else if (!strcmp(name, "array")) f->type = RR_FLRIG_XML_ARRAY;
   else if (!strcmp(name, "struct")) f->type = RR_FLRIG_XML_STRUCT;
   else if (!strcmp(name, "nil")) f->type = RR_FLRIG_XML_NONE;
   else return;
   f->typed = true;
}
static void parser_text(GMarkupParseContext *ctx, const gchar *text, gsize len,
                        gpointer user, GError **error) {
   (void)ctx; (void)error;
   parse_state_t *s = user;
   if (s->name_depth == s->depth && s->member_names->len) {
      GString *member = g_ptr_array_index(s->member_names, s->member_names->len - 1);
      g_string_append_len(member, text, len);
      return;
   }
   value_frame_t *f = top_frame(s);
   if (f && (s->depth == f->depth ||
            (s->depth == f->depth + 1 && f->type != RR_FLRIG_XML_ARRAY &&
             f->type != RR_FLRIG_XML_STRUCT)))
      g_string_append_len(f->text, text, len);
}
static bool complete_frame(value_frame_t *f, rr_flrig_xml_value_t *out) {
   out->type = f->typed ? f->type : RR_FLRIG_XML_STRING;
   out->name = g_steal_pointer(&f->name);
   const char *text = f->text->str;
   char *end = NULL;
   errno = 0;
   switch (out->type) {
   case RR_FLRIG_XML_INT:
   case RR_FLRIG_XML_BOOL:
      out->integer = g_ascii_strtoll(text, &end, 10);
      if (end == text || *end || errno ||
          (out->type == RR_FLRIG_XML_BOOL && out->integer != 0 && out->integer != 1))
         return false;
      break;
   case RR_FLRIG_XML_DOUBLE:
      out->real = g_ascii_strtod(text, &end);
      if (end == text || *end || errno || !isfinite(out->real)) return false;
      break;
   case RR_FLRIG_XML_STRING:
      out->text = g_strdup(f->text->str);
      break;
   case RR_FLRIG_XML_ARRAY:
   case RR_FLRIG_XML_STRUCT:
      out->item_count = f->items->len;
      out->items = g_new0(rr_flrig_xml_value_t, out->item_count);
      for (size_t i = 0; i < out->item_count; i++) {
         rr_flrig_xml_value_t *child = g_ptr_array_index(f->items, i);
         out->items[i] = *child;
         *child = (rr_flrig_xml_value_t){0};
      }
      break;
   case RR_FLRIG_XML_NONE:
      break;
   default:
      return false;
   }
   return true;
}
static void parser_end(GMarkupParseContext *ctx, const gchar *name,
                       gpointer user, GError **error) {
   (void)ctx;
   parse_state_t *s = user;
   if (s->name_depth == s->depth && !strcmp(name, "name")) s->name_depth = 0;
   if (!strcmp(name, "value") && top_frame(s) &&
       top_frame(s)->depth == s->depth) {
      value_frame_t *f = g_ptr_array_steal_index(s->stack, s->stack->len - 1);
      rr_flrig_xml_value_t *v = g_new0(rr_flrig_xml_value_t, 1);
      if (!complete_frame(f, v)) {
         g_set_error_literal(error, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT,
                             "Invalid XML-RPC value");
         free_value_ptr(v);
      } else {
         value_frame_t *parent = top_frame(s);
         if (parent) {
            if (parent->items->len >= 4096) {
               g_set_error_literal(error, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT,
                                   "XML-RPC array/struct too large");
               free_value_ptr(v);
            } else g_ptr_array_add(parent->items, v);
         } else if (s->root) {
            g_set_error_literal(error, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT,
                                "More than one XML-RPC response value");
            free_value_ptr(v);
         } else s->root = v;
      }
      free_frame(f);
   }
   if (!strcmp(name, "member") && s->member_names->len)
      g_ptr_array_remove_index(s->member_names, s->member_names->len - 1);
   if (s->depth) s->depth--;
}
static bool glib_decode(const char *xml, size_t bytes, rr_flrig_xml_value_t *out,
                        char **error) {
   if (error) *error = NULL;
   if (!xml || !out || !bytes || bytes > 1024 * 1024) return false;
   *out = (rr_flrig_xml_value_t){0};
   parse_state_t s = {
      .stack = g_ptr_array_new_with_free_func(free_frame),
      .member_names = g_ptr_array_new_with_free_func(free_member_name)
   };
   GMarkupParser parser = {.start_element = parser_start, .end_element = parser_end,
                           .text = parser_text};
   GMarkupParseContext *ctx = g_markup_parse_context_new(&parser, 0, &s, NULL);
   GError *parse_error = NULL;
   gboolean ok = g_markup_parse_context_parse(ctx, xml, bytes, &parse_error);
   if (ok) ok = g_markup_parse_context_end_parse(ctx, &parse_error);
   if (ok && (!s.response || (!s.root && !s.params) || s.stack->len))
      ok = FALSE;
   if (ok && s.fault) {
      const char *detail = "XML-RPC fault";
      if (s.root && s.root->type == RR_FLRIG_XML_STRUCT)
         for (size_t i = 0; i < s.root->item_count; i++) {
            const rr_flrig_xml_value_t *v = &s.root->items[i];
            if (v->name && !strcmp(v->name, "faultString") &&
                v->type == RR_FLRIG_XML_STRING && v->text) detail = v->text;
         }
      if (error) *error = g_strdup(detail);
      ok = FALSE;
   }
   if (!ok && error && !*error)
      *error = g_strdup(parse_error ? parse_error->message : "Malformed XML-RPC response");
   if (ok && s.root) {
      *out = *s.root;
      *s.root = (rr_flrig_xml_value_t){0};
   } else if (ok) out->type = RR_FLRIG_XML_NONE;
   free_value_ptr(s.root);
   g_clear_error(&parse_error);
   g_markup_parse_context_free(ctx);
   g_ptr_array_unref(s.stack);
   g_ptr_array_unref(s.member_names);
   return ok != FALSE;
}

static const rr_flrig_xml_codec_t glib_parser = {
   .name = "glib", .encode = glib_encode, .decode = glib_decode
};
const rr_flrig_xml_codec_t *rr_flrig_xml_codec_glib(void) {
   return &glib_parser;
}
const rr_flrig_xml_codec_t *rr_flrig_xml_codec(void) {
#ifdef RR_FLRIG_XML_LIBXML2
   return rr_flrig_xml_codec_libxml2();
#else
   return rr_flrig_xml_codec_glib();
#endif
}
