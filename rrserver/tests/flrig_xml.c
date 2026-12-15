// SPDX-License-Identifier: GPL-2.0-only
#include "../flrig.xml.h"
#include <glib.h>
#include <string.h>
#include <math.h>

static const rr_flrig_xml_codec_t *codec;

static void scalar_roundtrip(void) {
   rr_flrig_xml_value_t args[] = {
      {.type = RR_FLRIG_XML_DOUBLE, .real = 14074000.0},
      {.type = RR_FLRIG_XML_STRING, .text = "USB & <CAT>"},
      {.type = RR_FLRIG_XML_INT, .integer = 1}
   };
   size_t len = 0;
   char *request = codec->encode("rig.set_vfoA", args, G_N_ELEMENTS(args), &len);
   g_assert_nonnull(request);
   g_assert_cmpuint(strlen(request), ==, len);
   g_assert_nonnull(strstr(request, "<methodName>rig.set_vfoA</methodName>"));
   g_assert_nonnull(strstr(request, "USB &amp; &lt;CAT&gt;"));
   g_free(request);
}

static void decoding(void) {
   const char *replies[] = {
      "<?xml version=\"1.0\"?><methodResponse><params><param><value><string>14074000</string></value></param></params></methodResponse>",
      "<methodResponse><params><param><value><int>1</int></value></param></params></methodResponse>",
      "<methodResponse><params><param><value><double>14074000.25</double></value></param></params></methodResponse>",
      "<methodResponse><params><param><value><string>USB &amp; DATA</string></value></param></params></methodResponse>"
   };
   rr_flrig_xml_value_t v = {0};
   g_assert_true(codec->decode(replies[0], strlen(replies[0]), &v, NULL));
   g_assert_cmpstr(v.text, ==, "14074000");
   rr_flrig_xml_value_clear(&v);
   g_assert_true(codec->decode(replies[1], strlen(replies[1]), &v, NULL));
   g_assert_cmpint(v.integer, ==, 1);
   rr_flrig_xml_value_clear(&v);
   g_assert_true(codec->decode(replies[2], strlen(replies[2]), &v, NULL));
   g_assert_true(fabs(v.real - 14074000.25) < .001);
   rr_flrig_xml_value_clear(&v);
   g_assert_true(codec->decode(replies[3], strlen(replies[3]), &v, NULL));
   g_assert_cmpstr(v.text, ==, "USB & DATA");
   rr_flrig_xml_value_clear(&v);
   const char *void_reply = "<methodResponse><params/></methodResponse>";
   g_assert_true(codec->decode(void_reply, strlen(void_reply), &v, NULL));
   g_assert_cmpint(v.type, ==, RR_FLRIG_XML_NONE);
}

static void nested_arrays_and_structs(void) {
   const char *xml =
      "<methodResponse><params><param><value><array><data>"
      "<value><string>USB</string></value>"
      "<value><string>LSB</string></value>"
      "<value><boolean>1</boolean></value>"
      "<value><struct><member><name>bandwidth</name>"
      "<value><int>2400</int></value></member></struct></value>"
      "</data></array></value></param></params></methodResponse>";
   rr_flrig_xml_value_t v = {0};
   char *error = NULL;
   g_assert_true(codec->decode(xml, strlen(xml), &v, &error));
   g_assert_null(error);
   g_assert_cmpint(v.type, ==, RR_FLRIG_XML_ARRAY);
   g_assert_cmpuint(v.item_count, ==, 4);
   g_assert_cmpstr(v.items[0].text, ==, "USB");
   g_assert_cmpstr(v.items[1].text, ==, "LSB");
   g_assert_cmpint(v.items[2].type, ==, RR_FLRIG_XML_BOOL);
   g_assert_cmpint(v.items[2].integer, ==, 1);
   g_assert_cmpint(v.items[3].type, ==, RR_FLRIG_XML_STRUCT);
   g_assert_cmpuint(v.items[3].item_count, ==, 1);
   g_assert_cmpstr(v.items[3].items[0].name, ==, "bandwidth");
   g_assert_cmpint(v.items[3].items[0].integer, ==, 2400);
   rr_flrig_xml_value_clear(&v);
}
static void invalid_documents(void) {
   const char *inputs[] = {
      "<methodResponse><params><param><value><boolean>2</boolean></value></param></params></methodResponse>",
      "<methodResponse><params><param><value><double>NaN</double></value></param></params></methodResponse>",
      "<methodResponse><params><param><value><int>abc</int></value></param></params></methodResponse>",
      "<methodResponse><params><param><value><int>1</int></value>",
      "<methodResponse><params><param><value><array><data><value><int>1</int></value></data></array>",
      "<methodCall><params/></methodCall>"
   };
   for (guint i = 0; i < G_N_ELEMENTS(inputs); i++) {
      rr_flrig_xml_value_t v = {0};
      char *error = NULL;
      g_assert_false(codec->decode(inputs[i], strlen(inputs[i]), &v, &error));
      g_assert_nonnull(error);
      g_free(error);
      rr_flrig_xml_value_clear(&v);
   }
}
static void nested_encode(void) {
   rr_flrig_xml_value_t children[] = {
      {.type = RR_FLRIG_XML_BOOL, .integer = 1},
      {.type = RR_FLRIG_XML_STRING, .text = "Hi & bye"}
   };
   rr_flrig_xml_value_t v = {
      .type = RR_FLRIG_XML_ARRAY, .items = children, .item_count = 2
   };
   char *encoded = codec->encode("rig.some_method", &v, 1, NULL);
   g_assert_nonnull(encoded);
   g_assert_nonnull(strstr(encoded, "<array><data>"));
   g_assert_nonnull(strstr(encoded, "<boolean>1</boolean>"));
   g_assert_nonnull(strstr(encoded, "Hi &amp; bye"));
   g_free(encoded);
}

static void failures(void) {
   const char *fault = "<methodResponse><fault><value><struct><member><name>faultString</name><value><string>PTT disabled</string></value></member></struct></value></fault></methodResponse>";
   const char *malformed = "<methodResponse><params><param><value><int>nope</int></value></param></params></methodResponse>";
   rr_flrig_xml_value_t v = {0};
   char *error = NULL;
   g_assert_false(codec->decode(fault, strlen(fault), &v, &error));
   g_assert_nonnull(error);
   g_free(error);
   error = NULL;
   g_assert_false(codec->decode(malformed, strlen(malformed), &v, &error));
   g_free(error);
}

int main(int argc, char **argv) {
   g_test_init(&argc, &argv, NULL);
   codec = rr_flrig_xml_codec();
   g_assert_nonnull(codec->encode);
   g_assert_nonnull(codec->decode);
   g_test_add_func("/flrig/xml/encode", scalar_roundtrip);
   g_test_add_func("/flrig/xml/decode", decoding);
   g_test_add_func("/flrig/xml/faults", failures);
   g_test_add_func("/flrig/xml/nested", nested_arrays_and_structs);
   g_test_add_func("/flrig/xml/invalid", invalid_documents);
   g_test_add_func("/flrig/xml/encode-nested", nested_encode);
   return g_test_run();
}
