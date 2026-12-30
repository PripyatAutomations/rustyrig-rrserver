// SPDX-License-Identifier: GPL-2.0-only
/* Native C against a test-only Python XML-RPC server. No real transceiver. */
#include "../flrig.transport.h"
#include <glib.h>
#include <stdlib.h>
#include <string.h>

static rr_flrig_transport_t t;

static rr_flrig_xml_value_t call(const char *method,
                                 const rr_flrig_xml_value_t *arg, size_t count) {
   rr_flrig_xml_value_t result = {0};
   char *error = NULL;
   gboolean ok = rr_flrig_transport_call(&t, method, arg, count, &result, &error);
   if (!ok) g_printerr("%s: %s\n", method, error ? error : "unknown error");
   g_assert_true(ok);
   g_assert_null(error);
   return result;
}
static void control_int(const char *method, long long value) {
   rr_flrig_xml_value_t arg = {.type = RR_FLRIG_XML_INT, .integer = value};
   rr_flrig_xml_value_t r = call(method, &arg, 1);
   rr_flrig_xml_value_clear(&r);
}
static void check_fault(const char *method) {
   rr_flrig_xml_value_t r = {0};
   char *error = NULL;
   g_assert_false(rr_flrig_transport_call(&t, method, NULL, 0, &r, &error));
   g_assert_nonnull(error);
   rr_flrig_xml_value_clear(&r);
   g_free(error);
}

int main(int argc, char **argv) {
   if (argc != 2) return 2;
   int port = atoi(argv[1]);
   g_assert_cmpint(port, >, 0);
   t = (rr_flrig_transport_t) {
      .host = "127.0.0.1", .port = (uint16_t)port,
      .timeout_ms = 2000, .parser = rr_flrig_xml_parser()
   };
   rr_flrig_xml_value_t r = call("rig.get_vfoA", NULL, 0);
   g_assert_cmpstr(r.text, ==, "14074000");
   rr_flrig_xml_value_clear(&r);

   rr_flrig_xml_value_t freq = {.type = RR_FLRIG_XML_DOUBLE, .real = 7074000.0};
   r = call("rig.set_verify_vfoA", &freq, 1);
   rr_flrig_xml_value_clear(&r);
   r = call("rig.get_vfoA", NULL, 0);
   g_assert_cmpstr(r.text, ==, "7074000");
   rr_flrig_xml_value_clear(&r);

   r = call("rig.get_modes", NULL, 0);
   g_assert_cmpint(r.type, ==, RR_FLRIG_XML_ARRAY);
   g_assert_cmpuint(r.item_count, >=, 5);
   g_assert_cmpstr(r.items[0].text, ==, "USB");
   rr_flrig_xml_value_clear(&r);
   r = call("rig.get_bws", NULL, 0);
   g_assert_cmpint(r.type, ==, RR_FLRIG_XML_ARRAY);
   g_assert_cmpuint(r.item_count, >=, 3);
   rr_flrig_xml_value_clear(&r);

   /* Bandwidth writes operate on the selected VFO; verify both isolated
    * VFO readbacks and flrig's nearest-supported-width behavior. */
   control_int("rig.set_verify_bandwidth", 2450);
   r = call("rig.get_bwA", NULL, 0);
   g_assert_cmpint(r.type, ==, RR_FLRIG_XML_ARRAY);
   g_assert_cmpint(r.items[0].integer, ==, 2400);
   rr_flrig_xml_value_clear(&r);
   rr_flrig_xml_value_t select_b = {.type = RR_FLRIG_XML_STRING, .text = "B"};
   r = call("rig.set_AB", &select_b, 1);
   rr_flrig_xml_value_clear(&r);
   control_int("rig.set_verify_bandwidth", 490);
   r = call("rig.get_bwB", NULL, 0);
   g_assert_cmpint(r.items[0].integer, ==, 500);
   rr_flrig_xml_value_clear(&r);
   r = call("rig.get_bwA", NULL, 0);
   g_assert_cmpint(r.items[0].integer, ==, 2400);
   rr_flrig_xml_value_clear(&r);
   rr_flrig_xml_value_t select_a = {.type = RR_FLRIG_XML_STRING, .text = "A"};
   r = call("rig.set_AB", &select_a, 1);
   rr_flrig_xml_value_clear(&r);

   control_int("rig.set_verify_ptt", 1);
   r = call("rig.get_ptt", NULL, 0);
   g_assert_cmpint(r.integer, ==, 1);
   rr_flrig_xml_value_clear(&r);
   control_int("rig.set_ptt", 0);
   r = call("rig.get_ptt", NULL, 0);
   g_assert_cmpint(r.integer, ==, 0);
   rr_flrig_xml_value_clear(&r);

   control_int("rig.set_verify_split", 1);
   r = call("rig.get_split", NULL, 0);
   g_assert_cmpint(r.integer, ==, 1);
   rr_flrig_xml_value_clear(&r);
   control_int("rig.set_verify_split", 0);

   control_int("rig.set_verify_power", 20);
   r = call("rig.get_power", NULL, 0);
   g_assert_cmpint(r.integer, ==, 20);
   rr_flrig_xml_value_clear(&r);

   control_int("test.disable_b", 1);
   check_fault("rig.get_vfoB");
   r = call("rig.get_vfoA", NULL, 0);
   g_assert_cmpstr(r.text, ==, "7074000");
   rr_flrig_xml_value_clear(&r);
   control_int("test.disable_b", 0);
   rr_flrig_xml_value_t name = {.type = RR_FLRIG_XML_STRING, .text = "rig.get_modeA"};
   r = call("test.fail_next", &name, 1);
   rr_flrig_xml_value_clear(&r);
   check_fault("rig.get_modeA");
   r = call("rig.get_modeA", NULL, 0);
   g_assert_cmpstr(r.text, ==, "USB");
   rr_flrig_xml_value_clear(&r);

   control_int("test.ptt_stuck", 1);
   control_int("rig.set_ptt", 1);
   r = call("rig.get_ptt", NULL, 0);
   g_assert_cmpint(r.integer, ==, 0); /* Catch silent PTT failures. */
   rr_flrig_xml_value_clear(&r);
   control_int("test.ptt_stuck", 0);
   control_int("rig.set_ptt", 0);

   /* Timeout belongs last: the single-threaded mock is still finishing the
    * deliberately slow request when our client reports the timeout. */
   control_int("test.delay_ms", 2500);
   t.timeout_ms = 1000;
   check_fault("rig.get_vfoA");
   return 0;
}
