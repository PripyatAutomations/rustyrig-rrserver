// SPDX-License-Identifier: GPL-2.0-only
#ifndef RR_FLRIG_XML_H
#define RR_FLRIG_XML_H
#include <stdbool.h>
#include <stddef.h>

/* Shared XML-RPC value model; transport and request writer do not depend
 * on the selected response parser. Nested array/struct values are owned. */
typedef enum {
   RR_FLRIG_XML_NONE,
   RR_FLRIG_XML_STRING,
   RR_FLRIG_XML_INT,
   RR_FLRIG_XML_DOUBLE,
   RR_FLRIG_XML_BOOL,
   RR_FLRIG_XML_ARRAY,
   RR_FLRIG_XML_STRUCT
} rr_flrig_xml_type_t;

typedef struct rr_flrig_xml_value {
   rr_flrig_xml_type_t type;
   const char *text;               /* String value, heap-owned on decode. */
   long long integer;
   double real;
   char *name;                     /* Struct member name, owned on decode. */
   struct rr_flrig_xml_value *items;
   size_t item_count;
} rr_flrig_xml_value_t;

typedef struct rr_flrig_xml_codec {
   const char *name;               /* Parser name, for diagnostics. */
   char *(*encode)(const char *method, const rr_flrig_xml_value_t *args,
                   size_t count, size_t *bytes);
   bool (*decode)(const char *xml, size_t bytes, rr_flrig_xml_value_t *value,
                  char **error);
} rr_flrig_xml_codec_t;

/* GLib is the default XML parser; libxml2 is an optional alternative. */
const rr_flrig_xml_codec_t *rr_flrig_xml_codec_glib(void);
#ifdef RR_FLRIG_XML_LIBXML2
const rr_flrig_xml_codec_t *rr_flrig_xml_codec_libxml2(void);
#endif
const rr_flrig_xml_codec_t *rr_flrig_xml_codec(void);
void rr_flrig_xml_value_clear(rr_flrig_xml_value_t *value);
#endif
