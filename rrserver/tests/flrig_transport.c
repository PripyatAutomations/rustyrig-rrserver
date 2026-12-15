// SPDX-License-Identifier: GPL-2.0-only
#include "../flrig.transport.h"
#include <glib.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
   if (argc != 2) return 2;
   int port = atoi(argv[1]);
   g_assert_cmpint(port, >, 0);
   rr_flrig_transport_t t = {
      .host = "127.0.0.1", .port = (uint16_t)port, .timeout_ms = 2000,
      .codec = rr_flrig_xml_codec()
   };
   rr_flrig_xml_value_t v = {0};
   char *error = NULL;
   g_assert_true(rr_flrig_transport_call(&t, "rig.get_vfoA", NULL, 0, &v, &error));
   g_assert_null(error);
   g_assert_cmpstr(v.text, ==, "14074000");
   rr_flrig_xml_value_clear(&v);
   rr_flrig_xml_value_t arg = {.type = RR_FLRIG_XML_DOUBLE, .real = 7074000.0};
   g_assert_true(rr_flrig_transport_call(&t, "rig.set_vfoA", &arg, 1, &v, &error));
   g_assert_true(v.type == RR_FLRIG_XML_DOUBLE);
   rr_flrig_xml_value_clear(&v);
   g_assert_true(rr_flrig_transport_call(&t, "rig.get_vfoA", NULL, 0, &v, &error));
   g_assert_cmpstr(v.text, ==, "7074000");
   rr_flrig_xml_value_clear(&v);
   g_assert_true(rr_flrig_transport_call(&t, "rig.get_ptt", NULL, 0, &v, &error));
   g_assert_true(v.type == RR_FLRIG_XML_INT);
   g_assert_cmpint(v.integer, ==, 0);
   rr_flrig_xml_value_clear(&v);
   return 0;
}
