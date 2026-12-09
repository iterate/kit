#include "iterate/kit/ogg_vorbis_stream.h"
#include "ogg_vorbis_fixture.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct tracked_alloc {
  size_t live_bytes;
  size_t peak_bytes;
  size_t alloc_count;
  size_t free_count;
};

static void *test_alloc(size_t bytes, void *ctx) {
  struct tracked_alloc *t = (struct tracked_alloc *)ctx;
  size_t *hdr = (size_t *)malloc(bytes + sizeof(size_t));
  assert(hdr != NULL);
  *hdr = bytes;
  t->live_bytes += bytes;
  if (t->live_bytes > t->peak_bytes) t->peak_bytes = t->live_bytes;
  t->alloc_count++;
  return hdr + 1;
}

static void test_free(void *ptr, void *ctx) {
  if (ptr == NULL) return;
  struct tracked_alloc *t = (struct tracked_alloc *)ctx;
  size_t *hdr = ((size_t *)ptr) - 1;
  t->live_bytes -= *hdr;
  t->free_count++;
  free(hdr);
}

struct pcm_sink {
  uint64_t frames;
  uint8_t channels;
  double energy;
};

static void on_pcm(
    const int16_t *pcm, size_t frames, uint8_t channels, void *ctx) {
  struct pcm_sink *s = (struct pcm_sink *)ctx;
  s->frames += frames;
  s->channels = channels;
  for (size_t i = 0U; i < frames * (size_t)channels; ++i) {
    const double v = (double)pcm[i] / 32768.0;
    s->energy += v * v;
  }
}

static void test_plain_ogg_16k_mono_zero_idle_ram(void) {
  struct tracked_alloc alloc = {0};
  const struct iterate_kit_ogg_stream_config cfg = {
    .output_sample_rate_hz = 16000U,
    .output_channels = 1U,
    .spotify_aes_encrypted = false,
    .alloc_psram = test_alloc,
    .free_psram = test_free,
    .alloc_context = &alloc,
  };
  struct iterate_kit_ogg_stream *s = iterate_kit_ogg_stream_open(&cfg);
  assert(s != NULL);
  assert(alloc.alloc_count == 1U);

  struct pcm_sink sink = {0};
  for (size_t off = 0U; off < sizeof(ogg_vorbis_test_fixture); off += 512U) {
    const size_t n = (sizeof(ogg_vorbis_test_fixture) - off < 512U)
                         ? (sizeof(ogg_vorbis_test_fixture) - off)
                         : 512U;
    assert(iterate_kit_ogg_stream_feed(
        s, ogg_vorbis_test_fixture + off, n, on_pcm, &sink));
  }

  struct iterate_kit_ogg_stream_stats st;
  iterate_kit_ogg_stream_stats(s, &st);
  assert(st.header_parsed);
  assert(st.source_sample_rate_hz == 44100U);
  assert(st.source_channels == 2U);
  assert(sink.channels == 1U);
  assert(sink.frames > 3000U && sink.frames < 5000U); /* ~0.25s @ 16 kHz */
  const double rms = sqrt(sink.energy / (double)sink.frames);
  assert(rms > 0.01);

  iterate_kit_ogg_stream_close(s);
  assert(alloc.live_bytes == 0U);
  assert(alloc.free_count == 1U);
}

static void test_plain_ogg_48k_stereo(void) {
  struct tracked_alloc alloc = {0};
  const struct iterate_kit_ogg_stream_config cfg = {
    .output_sample_rate_hz = 48000U,
    .output_channels = 2U,
    .spotify_aes_encrypted = false,
    .alloc_psram = test_alloc,
    .free_psram = test_free,
    .alloc_context = &alloc,
  };
  struct iterate_kit_ogg_stream *s = iterate_kit_ogg_stream_open(&cfg);
  assert(s != NULL);

  struct pcm_sink sink = {0};
  assert(iterate_kit_ogg_stream_feed(
      s, ogg_vorbis_test_fixture, sizeof(ogg_vorbis_test_fixture), on_pcm, &sink));
  assert(sink.channels == 2U);
  assert(sink.frames > 10000U && sink.frames < 14000U); /* ~0.25s @ 48 kHz */

  iterate_kit_ogg_stream_close(s);
  assert(alloc.live_bytes == 0U);
}

static void test_spotify_page0_stripper(void) {
  uint8_t page0[167];
  memset(page0, 0, sizeof(page0));
  memcpy(page0, "OggS", 4U);
  page0[26] = 1U;
  page0[27] = 139U; /* 27 + 1 + 139 = 167 */
  page0[28] = 0x81U;
  assert(iterate_kit_ogg_spotify_page0_len(page0, sizeof(page0)) == 167U);
  assert(iterate_kit_ogg_spotify_page0_len(ogg_vorbis_test_fixture, sizeof(ogg_vorbis_test_fixture)) == 0U);

  /* Feeding page0 + plain ogg strips page0 and decodes identically. */
  const size_t combined_len = sizeof(page0) + sizeof(ogg_vorbis_test_fixture);
  uint8_t *combined = (uint8_t *)malloc(combined_len);
  assert(combined != NULL);
  memcpy(combined, page0, sizeof(page0));
  memcpy(combined + sizeof(page0), ogg_vorbis_test_fixture, sizeof(ogg_vorbis_test_fixture));

  struct tracked_alloc alloc = {0};
  const struct iterate_kit_ogg_stream_config cfg = {
    .output_sample_rate_hz = 16000U,
    .output_channels = 1U,
    .spotify_aes_encrypted = false,
    .alloc_psram = test_alloc,
    .free_psram = test_free,
    .alloc_context = &alloc,
  };
  struct iterate_kit_ogg_stream *s = iterate_kit_ogg_stream_open(&cfg);
  assert(s != NULL);
  struct pcm_sink sink = {0};
  assert(iterate_kit_ogg_stream_feed(s, combined, combined_len, on_pcm, &sink));
  assert(sink.frames > 3000U);
  iterate_kit_ogg_stream_close(s);
  free(combined);
  assert(alloc.live_bytes == 0U);
}

static void test_subblock_chunking_and_rapid_cycles(void) {
  /* 20 rapid open/feed(37-byte chunks)/close cycles: verify 0 leaked bytes. */
  struct tracked_alloc alloc = {0};
  for (int cycle = 0; cycle < 20; ++cycle) {
    const struct iterate_kit_ogg_stream_config cfg = {
      .output_sample_rate_hz = (cycle & 1) ? 48000U : 16000U,
      .output_channels = (cycle & 1) ? 2U : 1U,
      .spotify_aes_encrypted = false,
      .alloc_psram = test_alloc,
      .free_psram = test_free,
      .alloc_context = &alloc,
    };
    struct iterate_kit_ogg_stream *s = iterate_kit_ogg_stream_open(&cfg);
    assert(s != NULL);
    struct pcm_sink sink = {0};
    for (size_t off = 0U; off < sizeof(ogg_vorbis_test_fixture); off += 37U) {
      const size_t n = (sizeof(ogg_vorbis_test_fixture) - off < 37U)
                           ? (sizeof(ogg_vorbis_test_fixture) - off)
                           : 37U;
      assert(iterate_kit_ogg_stream_feed(
          s, ogg_vorbis_test_fixture + off, n, on_pcm, &sink));
    }
    assert(sink.frames > 3000U);
    iterate_kit_ogg_stream_close(s);
    assert(alloc.live_bytes == 0U);
  }
  assert(alloc.alloc_count == 20U && alloc.free_count == 20U);
}

static void test_corrupt_stream_fails_closed_without_leak(void) {
  struct tracked_alloc alloc = {0};
  const struct iterate_kit_ogg_stream_config cfg = {
    .output_sample_rate_hz = 16000U,
    .output_channels = 1U,
    .spotify_aes_encrypted = false,
    .alloc_psram = test_alloc,
    .free_psram = test_free,
    .alloc_context = &alloc,
  };
  struct iterate_kit_ogg_stream *s = iterate_kit_ogg_stream_open(&cfg);
  assert(s != NULL);
  uint8_t garbage[1024];
  for (size_t i = 0U; i < sizeof(garbage); ++i) garbage[i] = (uint8_t)(i * 31U + 7U);
  struct pcm_sink sink = {0};
  assert(!iterate_kit_ogg_stream_feed(s, garbage, sizeof(garbage), on_pcm, &sink));
  assert(sink.frames == 0U);
  iterate_kit_ogg_stream_close(s);
  assert(alloc.live_bytes == 0U);
}

int main(void) {
  test_plain_ogg_16k_mono_zero_idle_ram();
  test_plain_ogg_48k_stereo();
  test_spotify_page0_stripper();
  test_subblock_chunking_and_rapid_cycles();
  test_corrupt_stream_fails_closed_without_leak();
  return 0;
}
