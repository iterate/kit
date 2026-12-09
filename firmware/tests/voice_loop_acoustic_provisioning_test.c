/*
 * End-to-end proof of:
 *   1) Unprovisioned boot -> unmistakable royal-blue LED pulse -> 16 kHz
 *      ggwave chirp decoded in voice_loop_capture_step -> ITERKIT1 written ->
 *      clean restart.
 *   2) Healthy provisioned board playing Spotify Ogg Vorbis audio through the
 *      speaker -> button long-press (`enter_provisioning`) -> unmistakable
 *      royal-blue LED pulse -> acoustic reprovisioning of new Wi-Fi + Mind
 *      credentials -> ITERKIT1 written -> clean restart.
 */

#include "esp_idf.h"
#include "fake_esp_idf_platform.h"

#include "iterate/kit/acoustic_rx.h"
#include "iterate/kit/audio_player.h"
#include "iterate/kit/audio_processor.h"
#include "iterate/kit/configuration.h"
#include "iterate/kit/conversation_ring.h"
#include "iterate/kit/ogg_vorbis_stream.h"
#include "iterate/kit/provisioning_frame.h"
#include "iterate/kit/voice/loop.h"
#include "iterate/kit/voice_device_profile.h"
#include "ogg_vorbis_fixture.h"

#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* --- Minimal ggwave AUDIBLE_FAST 16 kHz encoder for test input ------------ */

static uint8_t gf_mul(uint8_t a, uint8_t b) {
  uint8_t p = 0U;
  for (int i = 0; i < 8; ++i) {
    if ((b & 1U) != 0U) p ^= a;
    const uint8_t hi = (uint8_t)(a & 0x80U);
    a = (uint8_t)(a << 1U);
    if (hi != 0U) a ^= 0x1dU;
    b >>= 1U;
  }
  return p;
}

static uint8_t gf_pow2(int exp) {
  uint8_t res = 1U;
  uint8_t a = 2U;
  int e = exp % 255;
  while (e > 0) {
    if ((e & 1) != 0) res = gf_mul(res, a);
    a = gf_mul(a, a);
    e >>= 1;
  }
  return res;
}

static void rs88_64_encode(const uint8_t msg[64], uint8_t out[88]) {
  uint8_t gen[25];
  memset(gen, 0, sizeof(gen));
  gen[0] = 1U;
  int gen_len = 1;
  for (int i = 0; i < 24; ++i) {
    const uint8_t root = gf_pow2(i);
    for (int j = gen_len; j >= 1; --j) {
      gen[j] = (uint8_t)(gen[j] ^ gf_mul(gen[j - 1], root));
    }
    gen_len++;
  }
  memset(out, 0, 88);
  memcpy(out, msg, 64);
  for (int i = 0; i < 64; ++i) {
    const uint8_t coef = out[i];
    if (coef != 0U) {
      for (int j = 1; j <= 24; ++j) {
        out[i + j] ^= gf_mul(gen[j], coef);
      }
    }
  }
  memcpy(out, msg, 64);
}

static size_t synth_ggwave_audible_fast_16k(
    const uint8_t frame64[64], int16_t *out_pcm, size_t out_cap) {
  uint8_t encoded[88];
  rs88_64_encode(frame64, encoded);
  const double df = 24000.0 / 512.0;
  const double sym_sec = 6.0 * 512.0 / 24000.0;
  const size_t sym_samples = (size_t)(16000.0 * sym_sec + 0.5);
  size_t pos = 0U;
  for (int k = 0; k < 30; ++k) {
    int bins[6];
    for (int j = 0; j < 3; ++j) {
      const int idx = k * 3 + j;
      const uint8_t byte = idx < 88 ? encoded[idx] : 0U;
      bins[2 * j + 0] = 40 + (2 * j + 0) * 16 + (int)(byte & 0x0fU);
      bins[2 * j + 1] = 40 + (2 * j + 1) * 16 + (int)(byte >> 4U);
    }
    assert(pos + sym_samples <= out_cap);
    for (size_t n = 0U; n < sym_samples; ++n) {
      const double t = (double)n / 16000.0;
      double s = 0.0;
      for (int b = 0; b < 6; ++b) {
        s += sin(2.0 * M_PI * ((double)bins[b] * df) * t);
      }
      out_pcm[pos + n] = (int16_t)(s * 2400.0);
    }
    pos += sym_samples;
  }
  return pos;
}

static size_t pack_str(uint8_t *dst, size_t off, const char *s) {
  const size_t len = strlen(s);
  dst[off++] = (uint8_t)len;
  memcpy(dst + off, s, len);
  return off + len;
}

/* Builds a complete 16 kHz chirp stream (silence + multi-chunk frames + silence). */
static size_t build_provisioning_chirp_16k(
    uint8_t session,
    const char *ssid,
    const char *pass,
    const char *mind_host,
    const char *token,
    const char *client_id,
    int16_t *out_pcm,
    size_t out_cap) {
  uint8_t payload[ITERATE_KIT_PROVISIONING_FRAME_MAX_PAYLOAD];
  size_t len = 0U;
  len = pack_str(payload, len, ssid);
  len = pack_str(payload, len, pass);
  len = pack_str(payload, len, mind_host);
  len = pack_str(payload, len, token);
  len = pack_str(payload, len, client_id);

  const uint8_t total = (uint8_t)((len + ITERATE_KIT_PROVISIONING_FRAME_MAX_DATA - 1U) /
                                  ITERATE_KIT_PROVISIONING_FRAME_MAX_DATA);
  size_t pos = 0U;
  /* 200 ms leading silence */
  memset(out_pcm + pos, 0, 3200U * sizeof(int16_t));
  pos += 3200U;

  for (uint8_t seq = 0U; seq < total; ++seq) {
    const size_t off = (size_t)seq * ITERATE_KIT_PROVISIONING_FRAME_MAX_DATA;
    const size_t chunk_len = (len - off > ITERATE_KIT_PROVISIONING_FRAME_MAX_DATA)
                                 ? ITERATE_KIT_PROVISIONING_FRAME_MAX_DATA
                                 : (len - off);
    uint8_t frame[64];
    assert(iterate_kit_provisioning_frame_build(
        session, seq, total, payload + off, chunk_len, frame));
    pos += synth_ggwave_audible_fast_16k(frame, out_pcm + pos, out_cap - pos);
    /* 350 ms gap between frames */
    assert(pos + 5600U <= out_cap);
    memset(out_pcm + pos, 0, 5600U * sizeof(int16_t));
    pos += 5600U;
  }
  return pos;
}

/* --- Fake board with microphone feed & speaker monitor -------------------- */

static const struct iterate_kit_audio_codec_properties codec_properties = {
  .capture_sample_rate_hz = ITERATE_KIT_VOICE_SAMPLE_RATE_HZ,
  .playback_sample_rate_hz = ITERATE_KIT_VOICE_SAMPLE_RATE_HZ,
  .capture_channels = 1U,
  .playback_channels = 1U,
  .has_reference_channel = false,
  .has_output_gain_control = false,
  .output_gain_ceiling_centi_db = 0,
};

struct board {
  struct iterate_kit_voice_view last_view;
  bool started;
  const int16_t *mic_pcm;
  size_t mic_len;
  size_t mic_pos;
  bool trigger_enter_provisioning;
  size_t speaker_samples_written;
  double speaker_energy;
};

static enum iterate_kit_status codec_read(
    void *context,
    int16_t *capture,
    int16_t *reference,
    size_t capacity_samples,
    size_t *sample_count) {
  struct board *b = (struct board *)context;
  (void)reference;
  if (b->mic_pcm == NULL || b->mic_pos + capacity_samples > b->mic_len) {
    return ITERATE_KIT_UNAVAILABLE;
  }
  memcpy(capture, b->mic_pcm + b->mic_pos, capacity_samples * sizeof(int16_t));
  b->mic_pos += capacity_samples;
  *sample_count = capacity_samples;
  return ITERATE_KIT_OK;
}

static enum iterate_kit_status codec_write(
    void *context, const int16_t *playback, size_t sample_count) {
  struct board *b = (struct board *)context;
  b->speaker_samples_written += sample_count;
  for (size_t i = 0U; i < sample_count; ++i) {
    const double v = (double)playback[i] / 32768.0;
    b->speaker_energy += v * v;
  }
  return ITERATE_KIT_OK;
}

static const struct iterate_kit_audio_codec_ops codec_ops = {
  .read = codec_read,
  .write = codec_write,
};

static bool board_start(void *context, struct iterate_kit_board_audio *out) {
  struct board *b = (struct board *)context;
  b->started = true;
  out->codec.ops = &codec_ops;
  out->codec.properties = &codec_properties;
  out->codec.context = b;
  out->processor = iterate_kit_audio_processor_passthrough();
  return true;
}

static void board_present(
    void *context, const struct iterate_kit_voice_view *view) {
  struct board *b = (struct board *)context;
  b->last_view = *view;
}

static void board_poll(void *context, struct iterate_kit_voice_intent *out) {
  struct board *b = (struct board *)context;
  if (b->trigger_enter_provisioning) {
    out->enter_provisioning = true;
    b->trigger_enter_provisioning = false;
  }
}

static const struct iterate_kit_board_ops board_ops = {
  .start = board_start,
  .present = board_present,
  .poll = board_poll,
};

static const struct iterate_kit_board_facts voice_facts = {
  .device_name = "satellite1-proof",
  .speaker = {0},
  .speaker_dry_wait_ms = 40U,
  .processing_frame_samples = ITERATE_KIT_VOICE_FRAME_SAMPLES,
  .capture_chunk_samples = ITERATE_KIT_VOICE_FRAME_SAMPLES,
  .capture_stack_bytes = 4096U,
};

static void assert_royal_blue_pulse(const struct iterate_kit_voice_view *view) {
  assert(view->provisioning_listening);
  struct iterate_kit_conversation_visual_state lights;
  iterate_kit_voice_view_lights(view, &lights);
  assert(lights.provisioning_listening);
  struct iterate_kit_conversation_ring ring = {0};
  struct iterate_kit_rgb8 trough[12], peak[12];
  iterate_kit_conversation_ring_animate(&ring, &lights, 0U, trough);
  iterate_kit_conversation_ring_animate(&ring, &lights, 700U, peak);
  for (unsigned int i = 0U; i < 12U; ++i) {
    assert(trough[i].red == 0U && peak[i].red == 0U);
    assert(peak[i].blue > trough[i].blue + 20U);
    assert(peak[i].blue > peak[i].green);
  }
}

/* --- Spotify Ogg Vorbis -> audio_player -> speaker sink helper ------------ */

static void *psram_alloc(size_t bytes, void *ctx) {
  (void)ctx;
  return malloc(bytes);
}

static void psram_free(void *ptr, void *ctx) {
  (void)ctx;
  free(ptr);
}

struct player_pipe {
  struct iterate_kit_audio_player *player;
  const struct iterate_kit_audio_player_sink *sink;
  uint32_t gen;
};

static void ogg_to_player(
    const int16_t *pcm, size_t frames, uint8_t channels, void *ctx) {
  struct player_pipe *p = (struct player_pipe *)ctx;
  (void)channels;
  assert(iterate_kit_audio_player_feed(
      p->player, p->sink, p->gen, (const uint8_t *)pcm,
      frames * sizeof(int16_t)));
}

static void speaker_sink_flush(void *ctx) { (void)ctx; }

static void speaker_sink_emit(
    void *ctx, const uint8_t *pcm, size_t bytes) {
  struct board *b = (struct board *)ctx;
  assert(codec_write(b, (const int16_t *)pcm, bytes / sizeof(int16_t)) ==
         ITERATE_KIT_OK);
}

static struct board test_board;
static int16_t chirp_buf[320000];

static void prove_unprovisioned_boot_and_acoustic_setup(void) {
  iterate_kit_host_esp_idf_reset();
  iterate_kit_fake_platform_reset();
  iterate_kit_fake_platform_set_unprovisioned(true);
  memset(&test_board, 0, sizeof(test_board));
  iterate_kit_host_esp_idf_set_now_us(1000000);

  assert(iterate_kit_voice_loop_init(&board_ops, &voice_facts, &test_board));
  assert(test_board.started);
  assert_royal_blue_pulse(&test_board.last_view);
  assert(strcmp(test_board.last_view.status, "waiting for setup sound") == 0);

  const size_t n = build_provisioning_chirp_16k(
      0x42U,
      "Studio-5G",
      "supersecret99",
      "https://mind.iterate.com",
      "tok_xyz",
      "cli_abc",
      chirp_buf,
      sizeof(chirp_buf) / sizeof(chirp_buf[0]));
  test_board.mic_pcm = chirp_buf;
  test_board.mic_len = n;
  test_board.mic_pos = 0U;

  while (test_board.mic_pos + ITERATE_KIT_VOICE_FRAME_SAMPLES <= test_board.mic_len &&
         !iterate_kit_host_esp_idf_restart_requested()) {
    iterate_kit_voice_loop_capture_step();
    iterate_kit_host_esp_idf_advance_ms(20U);
    iterate_kit_voice_loop_step();
  }

  assert(iterate_kit_host_esp_idf_restart_requested());
  struct iterate_kit_configuration written;
  assert(iterate_kit_fake_platform_written_configuration(&written));
  assert(strcmp(written.wifi_ssid, "Studio-5G") == 0);
  assert(strcmp(written.wifi_password, "supersecret99") == 0);
  assert(strcmp(written.os_base_url, "https://mind.iterate.com") == 0);
  assert(strcmp(written.oauth_refresh_token, "tok_xyz") == 0);
  assert(strcmp(written.oauth_client_id, "cli_abc") == 0);
}

static void prove_spotify_playback_and_healthy_reprovisioning(void) {
  iterate_kit_host_esp_idf_reset();
  iterate_kit_fake_platform_reset();
  memset(&test_board, 0, sizeof(test_board));
  iterate_kit_host_esp_idf_set_now_us(1000000);

  assert(iterate_kit_voice_loop_init(&board_ops, &voice_facts, &test_board));
  iterate_kit_fake_platform_connect();
  iterate_kit_host_esp_idf_advance_ms(50U);
  iterate_kit_voice_loop_step();
  assert(!test_board.last_view.provisioning_listening);

  /* 1) Prove Spotify Ogg Vorbis playback through audio_player -> speaker codec. */
  struct iterate_kit_audio_player player;
  iterate_kit_audio_player_init(&player);
  const struct iterate_kit_audio_player_sink sink = {
    .context = &test_board,
    .flush = speaker_sink_flush,
    .emit_pcm = speaker_sink_emit,
  };
  uint32_t gen = 0U;
  assert(iterate_kit_audio_player_begin(
             &player, &sink, ITERATE_KIT_AUDIO_PRIORITY_MUSIC,
             ITERATE_KIT_AUDIO_FORMAT_PCM16, &gen) ==
         ITERATE_KIT_AUDIO_ARBITRATION_ADMITTED);

  const struct iterate_kit_ogg_stream_config ogg_cfg = {
    .output_sample_rate_hz = 16000U,
    .output_channels = 1U,
    .spotify_aes_encrypted = false,
    .alloc_psram = psram_alloc,
    .free_psram = psram_free,
  };
  struct iterate_kit_ogg_stream *ogg = iterate_kit_ogg_stream_open(&ogg_cfg);
  assert(ogg != NULL);
  struct player_pipe pipe = { .player = &player, .sink = &sink, .gen = gen };
  assert(iterate_kit_ogg_stream_feed(
      ogg, ogg_vorbis_test_fixture, sizeof(ogg_vorbis_test_fixture),
      ogg_to_player, &pipe));
  iterate_kit_ogg_stream_close(ogg);
  (void)iterate_kit_audio_player_finish(&player, gen);
  assert(test_board.speaker_samples_written > 3000U);
  const double rms = sqrt(test_board.speaker_energy /
                          (double)test_board.speaker_samples_written);
  assert(rms > 0.01);

  /* 2) Enter blue-pulse reprovisioning mode from healthy board via button hold. */
  test_board.trigger_enter_provisioning = true;
  iterate_kit_host_esp_idf_advance_ms(50U);
  iterate_kit_voice_loop_step();
  assert_royal_blue_pulse(&test_board.last_view);
  assert(strcmp(test_board.last_view.status, "waiting for setup sound") == 0);

  /* 3) Feed acoustic reprovisioning chirp with new Wi-Fi + Mind details. */
  const size_t n = build_provisioning_chirp_16k(
      0x77U,
      "Office-WiFi",
      "newpass2026",
      "templestein.family",
      "tok_new",
      "cli_new",
      chirp_buf,
      sizeof(chirp_buf) / sizeof(chirp_buf[0]));
  test_board.mic_pcm = chirp_buf;
  test_board.mic_len = n;
  test_board.mic_pos = 0U;

  while (test_board.mic_pos + ITERATE_KIT_VOICE_FRAME_SAMPLES <= test_board.mic_len &&
         !iterate_kit_host_esp_idf_restart_requested()) {
    iterate_kit_voice_loop_capture_step();
    iterate_kit_host_esp_idf_advance_ms(20U);
    iterate_kit_voice_loop_step();
  }

  assert(iterate_kit_host_esp_idf_restart_requested());
  struct iterate_kit_configuration written;
  assert(iterate_kit_fake_platform_written_configuration(&written));
  assert(strcmp(written.wifi_ssid, "Office-WiFi") == 0);
  assert(strcmp(written.wifi_password, "newpass2026") == 0);
  assert(strcmp(written.os_base_url, "https://iterate.templestein.family") == 0);
  assert(strcmp(written.oauth_refresh_token, "tok_new") == 0);
  assert(strcmp(written.oauth_client_id, "cli_new") == 0);
}

int main(void) {
  prove_unprovisioned_boot_and_acoustic_setup();
  prove_spotify_playback_and_healthy_reprovisioning();
  return 0;
}
