// SPDX-License-Identifier: GPL-2.0-only
/* Optional libxml2 response parser. The XML-RPC writer and GIO transport are
 * shared with the default GLib parser; no change to CAT backend semantics. */
#include "flrig.xml.h"
#include <glib.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <stdlib.h>
#include <errno.h>
#include <math.h>
#include <string.h>

static xmlNode *element_child(xmlNode *parent, const char *name) {
   if (!parent) return NULL;
   for (xmlNode *node = parent->children; node; node = node->next)
      if (node->type == XML_ELEMENT_NODE && !xmlStrcmp(node->name, BAD_CAST name))
         return node;
   return NULL;
}
static xmlNode *first_element(xmlNode *parent) {
   if (!parent) return NULL;
   for (xmlNode *node = parent->children; node; node = node->next)
      if (node->type == XML_ELEMENT_NODE) return node;
   return NULL;
}
static size_t count_elements(xmlNode *parent, const char *name) {
   size_t n = 0;
   if (parent) for (xmlNode *node = parent->children; node; node = node->next)
      if (node->type == XML_ELEMENT_NODE && !xmlStrcmp(node->name, BAD_CAST name))
         n++;
   return n;
}
static bool decode_value(xmlNode *node, rr_flrig_xml_value_t *v, unsigned depth) {
   if (!node || !v || depth > 32 || xmlStrcmp(node->name, BAD_CAST "value")) return false;
   xmlNode *typed = first_element(node);
   if (typed && !xmlStrcmp(typed->name, BAD_CAST "array")) {
      xmlNode *data = element_child(typed, "data");
      size_t n = count_elements(data, "value");
      if (!data || n > 4096) return false;
      v->type = RR_FLRIG_XML_ARRAY;
      v->items = g_new0(rr_flrig_xml_value_t, n);
      v->item_count = n;
      size_t i = 0;
      for (xmlNode *cur = data->children; cur; cur = cur->next) {
         if (cur->type != XML_ELEMENT_NODE ||
             xmlStrcmp(cur->name, BAD_CAST "value")) continue;
         if (!decode_value(cur, &v->items[i++], depth + 1)) return false;
      }
      return true;
   }
   if (typed && !xmlStrcmp(typed->name, BAD_CAST "struct")) {
      size_t n = count_elements(typed, "member");
      if (n > 4096) return false;
      v->type = RR_FLRIG_XML_STRUCT;
      v->items = g_new0(rr_flrig_xml_value_t, n);
      v->item_count = n;
      size_t i = 0;
      for (xmlNode *cur = typed->children; cur; cur = cur->next) {
         if (cur->type != XML_ELEMENT_NODE ||
             xmlStrcmp(cur->name, BAD_CAST "member")) continue;
         xmlNode *name = element_child(cur, "name");
         xmlNode *child = element_child(cur, "value");
         if (!name || !child) return false;
         xmlChar *name_text = xmlNodeGetContent(name);
         if (!name_text) return false;
         bool ok = decode_value(child, &v->items[i], depth + 1);
         if (ok) v->items[i].name = g_strdup((const char *)name_text);
         xmlFree(name_text);
         if (!ok) return false;
         i++;
      }
      return true;
   }
   if (typed && !xmlStrcmp(typed->name, BAD_CAST "nil")) {
      v->type = RR_FLRIG_XML_NONE;
      return true;
   }
   if (typed && xmlStrcmp(typed->name, BAD_CAST "string") &&
       xmlStrcmp(typed->name, BAD_CAST "int") &&
       xmlStrcmp(typed->name, BAD_CAST "i4") &&
       xmlStrcmp(typed->name, BAD_CAST "i8") &&
       xmlStrcmp(typed->name, BAD_CAST "boolean") &&
       xmlStrcmp(typed->name, BAD_CAST "double")) return false;
   xmlChar *data = xmlNodeGetContent(typed ? typed : node);
   if (!data) return false;
   const char *text = (const char *)data;
   char *end = NULL;
   bool ok = true;
   if (typed && (!xmlStrcmp(typed->name, BAD_CAST "int") ||
                 !xmlStrcmp(typed->name, BAD_CAST "i4") ||
                 !xmlStrcmp(typed->name, BAD_CAST "i8") ||
                 !xmlStrcmp(typed->name, BAD_CAST "boolean"))) {
      v->type = !xmlStrcmp(typed->name, BAD_CAST "boolean") ?
         RR_FLRIG_XML_BOOL : RR_FLRIG_XML_INT;
      errno = 0;
      v->integer = g_ascii_strtoll(text, &end, 10);
      ok = end != text && !*end && !errno &&
         (v->type != RR_FLRIG_XML_BOOL || v->integer == 0 || v->integer == 1);
   } else if (typed && !xmlStrcmp(typed->name, BAD_CAST "double")) {
      v->type = RR_FLRIG_XML_DOUBLE;
      errno = 0;
      v->real = g_ascii_strtod(text, &end);
      ok = end != text && !*end && !errno && isfinite(v->real);
   } else {
      v->type = RR_FLRIG_XML_STRING;
      v->text = g_strdup(text);
   }
   xmlFree(data);
   return ok;
}
static bool libxml2_decode(const char *xml, size_t bytes,
                           rr_flrig_xml_value_t *result, char **error) {
   if (error) *error = NULL;
   if (!xml || !result || !bytes || bytes > 1024 * 1024) return false;
   *result = (rr_flrig_xml_value_t){0};
   xmlDocPtr doc = xmlReadMemory(xml, (int)bytes, "flrig.xml", "UTF-8",
                    XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
   if (!doc) {
      if (error) *error = g_strdup("Invalid XML-RPC document");
      return false;
   }
   bool ok = false;
   xmlNode *root = xmlDocGetRootElement(doc);
   if (root && !xmlStrcmp(root->name, BAD_CAST "methodResponse")) {
      xmlNode *fault = element_child(root, "fault");
      xmlNode *params = element_child(root, "params");
      xmlNode *param = fault ? fault : element_child(params, "param");
      xmlNode *value = element_child(param, "value");
      if (value) ok = decode_value(value, result, 0);
      else if (!fault && params && !element_child(params, "param")) {
         result->type = RR_FLRIG_XML_NONE;
         ok = true;
      }
      if (fault) {
         if (error && ok && result->type == RR_FLRIG_XML_STRUCT)
            for (size_t i = 0; i < result->item_count; i++) {
               const rr_flrig_xml_value_t *v = &result->items[i];
               if (v->name && !strcmp(v->name, "faultString") &&
                   v->type == RR_FLRIG_XML_STRING && v->text)
                  *error = g_strdup(v->text);
            }
         if (error && !*error) *error = g_strdup("XML-RPC fault");
         ok = false;
      }
   }
   if (!ok) {
      if (error && !*error) *error = g_strdup("Invalid XML-RPC response");
      rr_flrig_xml_value_clear(result);
   }
   xmlFreeDoc(doc);
   return ok;
}
const rr_flrig_xml_codec_t *rr_flrig_xml_codec_libxml2(void) {
   /* Both parser engines share the one serializer. */
   static rr_flrig_xml_codec_t parser = {
      .name = "libxml2", .decode = libxml2_decode
   };
   static gsize initialized;
   if (g_once_init_enter(&initialized)) {
      parser.encode = rr_flrig_xml_codec_glib()->encode;
      g_once_init_leave(&initialized, 1);
   }
   return &parser;
}
