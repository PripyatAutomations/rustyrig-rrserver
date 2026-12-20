// SPDX-License-Identifier: GPL-2.0-only
/* Standalone: cc -std=c11 -Wall -Wextra -pedantic -Iinc \
 * rrserver/tests/audio_test_generators.c -lm -o /tmp/audio-testgen && /tmp/audio-testgen */
#include <librustyrig/audio.test-generators.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
   int16_t samples[480 * 2];
   for (unsigned kind = RR_TESTGEN_SINE; kind <= RR_TESTGEN_SILENCE; ++kind) {
      rr_testgen_t generator;
      assert(rr_testgen_init(&generator, (rr_testgen_kind_t)kind, 48000, 2));
      assert(!rr_testgen_configure(&generator, 1.01, 600, 1000, 3000, 5));
      assert(rr_testgen_configure(&generator, .10, 600, 1000, 3000, 5));
      bool nonzero = false;
      for (unsigned packet = 0; packet < 32; ++packet) {
         assert(rr_testgen_render(&generator, samples, 480));
         for (unsigned i = 0; i < 480; ++i) {
            assert(samples[i * 2] == samples[i * 2 + 1]);
            assert(samples[i * 2] >= -3277 && samples[i * 2] <= 3277);
            nonzero |= samples[i * 2] != 0;
         }
      }
      assert(nonzero == (kind != RR_TESTGEN_SILENCE));
   }
   /* The shared palette must stay aligned across the two graph editors.
    * LQ and HQ are independent per-instance contracts, never one worker
    * simultaneously operating at multiple rates. */
   assert(rr_testgen_kind_count() == 6);
   assert(rr_testgen_kind_label(RR_TESTGEN_SINE) &&
          !strcmp(rr_testgen_kind_label(RR_TESTGEN_SINE), "Sine Wave"));
   assert(rr_testgen_kind_label(RR_TESTGEN_TWO_TONE) &&
          !strcmp(rr_testgen_kind_label(RR_TESTGEN_TWO_TONE), "Two-Tone Test"));
   assert(rr_testgen_kind_label(RR_TESTGEN_SWEEP) &&
          !strcmp(rr_testgen_kind_label(RR_TESTGEN_SWEEP), "Frequency Sweep"));
   assert(rr_testgen_kind_label(RR_TESTGEN_PINK) &&
          !strcmp(rr_testgen_kind_label(RR_TESTGEN_PINK), "Pink Noise"));
   assert(!rr_testgen_kind_label((rr_testgen_kind_t)99));
   for (unsigned rate_index = 0; rate_index < 3; rate_index++) {
      const unsigned rate = rate_index == 0 ? 16000u :
                            rate_index == 1 ? 44100u : 48000u;
      rr_testgen_t tone, sweep;
      assert(rr_testgen_init(&tone, RR_TESTGEN_TWO_TONE, rate, 1));
      assert(tone.frequency == 700. && tone.secondary_frequency == 1900.);
      assert(rr_testgen_init(&sweep, RR_TESTGEN_SWEEP, rate, 1));
      assert(sweep.frequency == 1000. && sweep.sweep_end == 3000.);
      assert(rr_testgen_render(&tone, samples, 160));
      assert(rr_testgen_render(&sweep, samples, 160));
      assert(tone.rate == rate && sweep.rate == rate);
      assert(tone.phase > 0. && sweep.sweep_position > 0.);
   }
   /* Persisted testgen: source IDs are exact and fail closed. */
   rr_testgen_kind_t parsed = RR_TESTGEN_SINE;
   for (unsigned kind = 0; kind < rr_testgen_kind_count(); kind++) {
      char source[64];
      snprintf(source, sizeof(source), "testgen:%s:%u",
               rr_testgen_kind_id((rr_testgen_kind_t)kind), kind + 1);
      assert(rr_testgen_source_parse(source, &parsed));
      assert(parsed == (rr_testgen_kind_t)kind);
   }
   assert(!rr_testgen_source_parse("testgen:pink:0", &parsed));
   assert(!rr_testgen_source_parse("testgen:pink:", &parsed));
   assert(!rr_testgen_source_parse("testgen:pink:2junk", &parsed));
   assert(!rr_testgen_source_parse("testgen:unknown:1", &parsed));
   assert(!rr_testgen_source_parse("pulse:default", &parsed));
   rr_testgen_t a, b;
   assert(rr_testgen_init(&a, RR_TESTGEN_WHITE, 44100, 1));
   assert(rr_testgen_init(&b, RR_TESTGEN_WHITE, 44100, 1));
   int16_t x[128], y[128];
   assert(rr_testgen_render(&a, x, 128));
   assert(rr_testgen_render(&b, y, 128));
   assert(!memcmp(x, y, sizeof(x)));
   assert(!rr_testgen_init(&a, RR_TESTGEN_SINE, 12345, 2));
   puts("PASS: six PCM generator modes, stereo, bounds, deterministic noise");
   return 0;
}
