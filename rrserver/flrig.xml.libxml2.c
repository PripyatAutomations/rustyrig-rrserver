// SPDX-License-Identifier: GPL-2.0-only
/* Optional libxml2 reader. Shares the typed XML-RPC writer and transport API
 * with the GLib fallback, but parses responses with libxml2's tree reader. */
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
   xmlNode *fault = element_child(root, "fault");
   xmlNode *params = element_child(root, "params");
   xmlNode *param = fault ? fault : element_child(params, "param");
   xmlNode *value = element_child(param, "value");
   if (value) {
      xmlNode *typed = value->children;
      while (typed && typed->type != XML_ELEMENT_NODE) typed = typed->next;
      xmlChar *data = xmlNodeGetContent(typed ? typed : value);
      if (fault) {
         if (error) *error = g_strdup(data ? (const char *)data : "XML-RPC fault");
      } else if (data) {
         const char *v = (const char *)data;
         char *end = NULL;
         if (typed && (!xmlStrcmp(typed->name, BAD_CAST "int") ||
                       !xmlStrcmp(typed->name, BAD_CAST "i4") ||
                       !xmlStrcmp(typed->name, BAD_CAST "boolean"))) {
            errno = 0;
            long long n = g_ascii_strtoll(v, &end, 10);
            ok = end != v && !*end && !errno;
            if (ok) { result->type = RR_FLRIG_XML_INT; result->integer = n; }
         } else if (typed && !xmlStrcmp(typed->name, BAD_CAST "double")) {
            errno = 0;
            double d = g_ascii_strtod(v, &end);
            ok = end != v && !*end && !errno && isfinite(d);
            if (ok) { result->type = RR_FLRIG_XML_DOUBLE; result->real = d; }
         } else {
            result->type = RR_FLRIG_XML_STRING;
            result->text = g_strdup(v);
            ok = true;
         }
         if (!ok && error) *error = g_strdup("Invalid numeric XML-RPC result");
      }
      xmlFree(data);
   } else if (!fault && params && root && !xmlStrcmp(root->name, BAD_CAST "methodResponse")) {
      /* A flrig n:* setter can return an empty params list. */
      result->type = RR_FLRIG_XML_NONE;
      ok = true;
   } else if (error) {
      *error = g_strdup("Missing XML-RPC result");
   }
   xmlFreeDoc(doc);
   return ok;
}
const rr_flrig_xml_codec_t *rr_flrig_xml_codec_libxml2(void) {
   /* Initialize once: callbacks may be queried from more than one worker. */
   static rr_flrig_xml_codec_t actual = {
      .name = "libxml2", .decode = libxml2_decode
   };
   static gsize initialized;
   if (g_once_init_enter(&initialized)) {
      actual.encode = rr_flrig_xml_codec_glib()->encode;
      g_once_init_leave(&initialized, 1);
   }
   return &actual;
}
