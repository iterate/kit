#include "iterate/kit/acoustic_rx.h"
#include "iterate/kit/configuration.h"
#include "iterate/kit/provisioning_frame.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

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

/* Systematic RS(88, 64) encoder matching ggwave's GF(256)/0x11d/FCR=0. */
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

/* Synthesizes a ggwave AUDIBLE_FAST (6 frames/tx) waveform at `sample_rate_hz` (16k or 24k). */
static size_t synth_ggwave_audible_fast(
    const uint8_t encoded[88],
    uint32_t sample_rate_hz,
    int16_t *out_pcm,
    size_t out_capacity) {
  const double df = 24000.0 / 512.0; /* 46.875 Hz */
  const double sym_sec = 6.0 * 512.0 / 24000.0; /* 128 ms per 3-byte symbol */
  const size_t sym_samples = (size_t)((double)sample_rate_hz * sym_sec + 0.5);
  size_t pos = 0U;

  for (int k = 0; k < 30; ++k) {
    int bins[6];
    for (int j = 0; j < 3; ++j) {
      const int idx = k * 3 + j;
      const uint8_t byte = idx < 88 ? encoded[idx] : 0U;
      bins[2 * j + 0] = 40 + (2 * j + 0) * 16 + (int)(byte & 0x0fU);
      bins[2 * j + 1] = 40 + (2 * j + 1) * 16 + (int)(byte >> 4U);
    }
    assert(pos + sym_samples <= out_capacity);
    for (size_t n = 0U; n < sym_samples; ++n) {
      const double t = (double)n / (double)sample_rate_hz;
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

static void test_configuration_encode_roundtrip(void) {
  struct iterate_kit_configuration in;
  struct iterate_kit_configuration out;
  uint8_t image[4096];
  size_t encoded_size = 0U;

  memset(&in, 0, sizeof(in));
  snprintf(in.wifi_ssid, sizeof(in.wifi_ssid), "Home-2.4G");
  snprintf(in.wifi_password, sizeof(in.wifi_password), "horse-battery");
  snprintf(in.os_base_url, sizeof(in.os_base_url), "https://iterate.templestein.family");
  snprintf(in.oauth_client_id, sizeof(in.oauth_client_id),
           "https://k.iterate.com/devices/satellite1/clients/abc.json");
  snprintf(in.oauth_refresh_token, sizeof(in.oauth_refresh_token), "usr:grt:secret");
  in.platform = ITERATE_KIT_CONFIGURATION_PLATFORM_MIND;
  in.status_voice = ITERATE_KIT_STATUS_VOICE_SPOKEN;
  snprintf(in.wifi_networks[1].ssid, sizeof(in.wifi_networks[1].ssid), "BackupNet");
  snprintf(in.wifi_networks[1].password, sizeof(in.wifi_networks[1].password), "backup-pass");
  in.wifi_network_count = 2U;

  assert(iterate_kit_configuration_encode(&in, image, sizeof(image), &encoded_size) ==
         ITERATE_KIT_CONFIGURATION_OK);
  assert(encoded_size > ITERATE_KIT_CONFIGURATION_HEADER_SIZE);
  assert(iterate_kit_configuration_decode(&out, image, sizeof(image)) ==
         ITERATE_KIT_CONFIGURATION_OK);
  assert(strcmp(out.wifi_ssid, in.wifi_ssid) == 0);
  assert(strcmp(out.wifi_password, in.wifi_password) == 0);
  assert(strcmp(out.os_base_url, in.os_base_url) == 0);
  assert(strcmp(out.oauth_client_id, in.oauth_client_id) == 0);
  assert(strcmp(out.oauth_refresh_token, in.oauth_refresh_token) == 0);
  assert(out.platform == ITERATE_KIT_CONFIGURATION_PLATFORM_MIND);
  assert(out.status_voice == ITERATE_KIT_STATUS_VOICE_SPOKEN);
  assert(out.wifi_network_count == 2U);
  assert(strcmp(out.wifi_networks[1].ssid, "BackupNet") == 0);
  assert(strcmp(out.wifi_networks[1].password, "backup-pass") == 0);
}

static void test_provisioning_frame_multichunk(void) {
  uint8_t payload[256];
  size_t len = 0U;
  len = pack_str(payload, len, "OfficeWifi");
  len = pack_str(payload, len, "secretpass");
  len = pack_str(payload, len, "example.family");
  len = pack_str(payload, len, "usr_1:grt_2:rt_super_long_refresh_token_0123456789abcdef");
  len = pack_str(payload, len, "https://k.iterate.com/devices/havpe/clients/12345678.json");

  uint8_t f0[64], f1[64], f2[64];
  assert(len > 116U && len <= 174U);
  assert(iterate_kit_provisioning_frame_build(7U, 0U, 3U, payload, 58U, f0));
  assert(iterate_kit_provisioning_frame_build(7U, 1U, 3U, payload + 58U, 58U, f1));
  assert(iterate_kit_provisioning_frame_build(7U, 2U, 3U, payload + 116U, len - 116U, f2));

  struct iterate_kit_provisioning_assembler a;
  struct iterate_kit_configuration cfg;
  iterate_kit_provisioning_assembler_reset(&a);

  /* Corrupt CRC must be ignored */
  f1[10] ^= 0x01U;
  assert(iterate_kit_provisioning_assembler_feed(&a, f1, &cfg) ==
         ITERATE_KIT_PROVISIONING_FRAME_IGNORED);
  f1[10] ^= 0x01U;

  /* Out-of-order delivery + duplicate rejection */
  assert(iterate_kit_provisioning_assembler_feed(&a, f2, &cfg) ==
         ITERATE_KIT_PROVISIONING_FRAME_CHUNK_ACCEPTED);
  assert(iterate_kit_provisioning_assembler_feed(&a, f2, &cfg) ==
         ITERATE_KIT_PROVISIONING_FRAME_IGNORED);
  assert(iterate_kit_provisioning_assembler_feed(&a, f0, &cfg) ==
         ITERATE_KIT_PROVISIONING_FRAME_CHUNK_ACCEPTED);
  assert(iterate_kit_provisioning_assembler_feed(&a, f1, &cfg) ==
         ITERATE_KIT_PROVISIONING_FRAME_COMPLETE);

  assert(strcmp(cfg.wifi_ssid, "OfficeWifi") == 0);
  assert(strcmp(cfg.wifi_password, "secretpass") == 0);
  assert(strcmp(cfg.os_base_url, "https://iterate.example.family") == 0);
  assert(strcmp(cfg.oauth_client_id, "https://k.iterate.com/devices/havpe/clients/12345678.json") == 0);
}

static void test_acoustic_rx_16khz_with_rs_errors(void) {
  uint8_t payload[64];
  size_t plen = 0U;
  plen = pack_str(payload, plen, "Kitchen-2.4G");
  plen = pack_str(payload, plen, "horse-bat");
  plen = pack_str(payload, plen, "t.family");
  plen = pack_str(payload, plen, "k_4e5f607a");
  plen = pack_str(payload, plen, "p_8f3a");

  uint8_t frame[64];
  assert(iterate_kit_provisioning_frame_build(42U, 0U, 1U, payload, plen, frame));

  uint8_t encoded[88];
  rs88_64_encode(frame, encoded);

  /* Corrupt 4 bytes (well within RS(88,64) 12-byte correction capability) */
  encoded[3] ^= 0x55U;
  encoded[19] ^= 0xA3U;
  encoded[44] ^= 0x0FU;
  encoded[71] ^= 0xCCU;

  static int16_t pcm16[16000 * 5];
  memset(pcm16, 0, sizeof(pcm16));
  const size_t n = synth_ggwave_audible_fast(encoded, 16000U, pcm16 + 4000, 16000 * 4);
  assert(n > 0U);

  struct iterate_kit_acoustic_rx rx;
  assert(sizeof(rx) < 2048U); /* Strict <2 KiB persistent RAM budget! */
  assert(iterate_kit_acoustic_rx_init(&rx, 16000U));

  uint8_t decoded[64];
  bool got = false;
  for (size_t off = 0U; off + 320U <= 4000U + n + 4000U; off += 320U) {
    if (iterate_kit_acoustic_rx_feed_pcm16(&rx, pcm16 + off, 320U, decoded)) {
      got = true;
      break;
    }
  }
  assert(got);
  assert(memcmp(decoded, frame, 64U) == 0);

  struct iterate_kit_provisioning_assembler assembler;
  struct iterate_kit_configuration cfg;
  iterate_kit_provisioning_assembler_reset(&assembler);
  assert(iterate_kit_provisioning_assembler_feed(&assembler, decoded, &cfg) ==
         ITERATE_KIT_PROVISIONING_FRAME_COMPLETE);
  assert(strcmp(cfg.wifi_ssid, "Kitchen-2.4G") == 0);
  assert(strcmp(cfg.wifi_password, "horse-bat") == 0);
  assert(strcmp(cfg.os_base_url, "https://iterate.t.family") == 0);

  uint8_t flash_img[4096];
  assert(iterate_kit_configuration_encode(&cfg, flash_img, sizeof(flash_img), NULL) ==
         ITERATE_KIT_CONFIGURATION_OK);
}

static void test_wifi_add_1chunk_and_lru_aging(void) {
  uint8_t payload[64];
  size_t plen = 0U;
  plen = pack_str(payload, plen, "NewHouse-5G");
  plen = pack_str(payload, plen, "sourdough42");

  uint8_t frame[64];
  assert(iterate_kit_provisioning_wifi_add_frame_build(9U, 0U, 1U, payload, plen, frame));

  struct iterate_kit_provisioning_assembler assembler;
  struct iterate_kit_configuration delta;
  iterate_kit_provisioning_assembler_reset(&assembler);
  assert(iterate_kit_provisioning_assembler_feed(&assembler, frame, &delta) ==
         ITERATE_KIT_PROVISIONING_FRAME_COMPLETE);
  assert(strcmp(delta.wifi_ssid, "NewHouse-5G") == 0);
  assert(strcmp(delta.wifi_password, "sourdough42") == 0);
  assert(delta.os_base_url[0] == '\0');

  /* Start with 5 existing Wi-Fi slots + Mind OAuth credentials. */
  struct iterate_kit_configuration cfg;
  memset(&cfg, 0, sizeof(cfg));
  snprintf(cfg.os_base_url, sizeof(cfg.os_base_url), "https://iterate.iterate.com");
  snprintf(cfg.oauth_client_id, sizeof(cfg.oauth_client_id), "https://k.iterate.com/oauth/client.json");
  snprintf(cfg.oauth_refresh_token, sizeof(cfg.oauth_refresh_token), "u:g:secret");
  cfg.platform = ITERATE_KIT_CONFIGURATION_PLATFORM_MIND;
  cfg.status_voice = ITERATE_KIT_STATUS_VOICE_SPOKEN;
  const char *initial[5] = {"Home", "Office", "Parents", "Cabin", "Hotel"};
  for (uint8_t i = 0U; i < 5U; ++i) {
    snprintf(cfg.wifi_networks[i].ssid, sizeof(cfg.wifi_networks[i].ssid), "%s", initial[i]);
    snprintf(cfg.wifi_networks[i].password, sizeof(cfg.wifi_networks[i].password), "pw%u", (unsigned)i);
  }
  cfg.wifi_network_count = 5U;
  snprintf(cfg.wifi_ssid, sizeof(cfg.wifi_ssid), "Home");
  snprintf(cfg.wifi_password, sizeof(cfg.wifi_password), "pw0");

  /* Adding a 6th network prepends at slot 0 and ages out LRU slot 4 ("Hotel"). */
  assert(iterate_kit_configuration_add_wifi_lru(&cfg, delta.wifi_ssid, delta.wifi_password, 5U));
  assert(cfg.wifi_network_count == 5U);
  assert(strcmp(cfg.wifi_ssid, "NewHouse-5G") == 0);
  assert(strcmp(cfg.wifi_networks[0].ssid, "NewHouse-5G") == 0);
  assert(strcmp(cfg.wifi_networks[1].ssid, "Home") == 0);
  assert(strcmp(cfg.wifi_networks[4].ssid, "Cabin") == 0);
  /* Mind OAuth credentials untouched! */
  assert(strcmp(cfg.os_base_url, "https://iterate.iterate.com") == 0);
  assert(strcmp(cfg.oauth_refresh_token, "u:g:secret") == 0);

  /* Re-adding an existing SSID ("Parents") promotes it to slot 0 without duplicating. */
  assert(iterate_kit_configuration_add_wifi_lru(&cfg, "Parents", "newpw", 5U));
  assert(cfg.wifi_network_count == 5U);
  assert(strcmp(cfg.wifi_networks[0].ssid, "Parents") == 0);
  assert(strcmp(cfg.wifi_networks[0].password, "newpw") == 0);
  assert(strcmp(cfg.wifi_networks[1].ssid, "NewHouse-5G") == 0);
}

int main(void) {
  test_configuration_encode_roundtrip();
  test_provisioning_frame_multichunk();
  test_acoustic_rx_16khz_with_rs_errors();
  test_wifi_add_1chunk_and_lru_aging();
  printf("acoustic_provisioning_test: OK (sizeof(acoustic_rx)=%zu B)\n",
         sizeof(struct iterate_kit_acoustic_rx));
  return 0;
}
