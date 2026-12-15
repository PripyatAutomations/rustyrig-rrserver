// SPDX-License-Identifier: GPL-2.0-only
#ifndef RR_FLRIG_XML_H
#define RR_FLRIG_XML_H

#include <stdbool.h>
#include <stddef.h>

/* XML-RPC serialization is independent of HTTP and CAT semantics.
 * A codec supplies request/response functions; the per-rig worker owns HTTP,
 * timeouts, authentication/TX checks, and connection lifecycle.
 * String results are UTF-8. Caller owns returned strings. */
typedef enum {
   RR_FLRIG_XML_NONE,
   RR_FLRIG_XML_STRING,
   RR_FLRIG_XML_INT,
   RR_FLRIG_XML_DOUBLE
} rr_flrig_xml_type_t;

typedef struct {
   rr_flrig_xml_type_t type;
   const char *text;          /* Input string; output is dynamically allocated. */
   long long integer;
   double real;
} rr_flrig_xml_value_t;

typedef struct rr_flrig_xml_codec {
   const char *name;
   char *(*encode)(const char *method, const rr_flrig_xml_value_t *args,
                   size_t count, size_t *bytes);
   bool (*decode)(const char *xml, size_t bytes, rr_flrig_xml_value_t *value,
                  char **error);
} rr_flrig_xml_codec_t;

/* GLib codec works on every supported platform. Alternate codecs can be
 * selected without changing flrig's command mapping or HTTP transport. */
const rr_flrig_xml_codec_t *rr_flrig_xml_codec_glib(void);
#ifdef RR_FLRIG_XML_LIBXML2
const rr_flrig_xml_codec_t *rr_flrig_xml_codec_libxml2(void);
#endif
const rr_flrig_xml_codec_t *rr_flrig_xml_codec(void);
void rr_flrig_xml_value_clear(rr_flrig_xml_value_t *value);

#endif
