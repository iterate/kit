#include "iterate/kit/platforms/audio_debug.h"

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "iterate/kit/platforms/i2s_codec.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "audio_debug";

enum {
  AUDIO_DEBUG_PORT = 8081,
  AUDIO_DEBUG_SAMPLE_RATE = 16000,
  /* Power-of-two sample frames: 131072 frames @ 16 kHz = 8.192 seconds. */
  AUDIO_DEBUG_RING_FRAMES = 131072,
  AUDIO_DEBUG_RING_MASK = AUDIO_DEBUG_RING_FRAMES - 1,
};

struct audio_debug_ring {
  int16_t *mic;   /* AUDIO_DEBUG_RING_FRAMES samples in PSRAM */
  int16_t *spk;   /* AUDIO_DEBUG_RING_FRAMES samples in PSRAM */
  int16_t *diag;  /* AUDIO_DEBUG_RING_FRAMES samples in PSRAM */
  uint32_t mic_pos;
  uint32_t spk_pos;
  uint32_t mic_peak;
  uint32_t mic_rms;
  uint32_t diag_peak;
  uint32_t diag_rms;
  uint32_t spk_peak;
  uint32_t spk_rms;
  uint32_t mic_clipped;
  bool initialized;
  bool server_started;
  httpd_handle_t server;
};

static struct audio_debug_ring dbg;

static void ensure_ring_allocated(void) {
  if (dbg.initialized) return;
  const size_t bytes = (size_t)AUDIO_DEBUG_RING_FRAMES * sizeof(int16_t);
  int16_t *mic = heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  int16_t *spk = heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  int16_t *diag = heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (mic == NULL || spk == NULL || diag == NULL) {
    free(mic);
    free(spk);
    free(diag);
    return;
  }
  dbg.mic = mic;
  dbg.spk = spk;
  dbg.diag = diag;
  __atomic_store_n(&dbg.initialized, true, __ATOMIC_RELEASE);
}

static uint32_t compute_stats(
    const int16_t *samples, size_t count, uint32_t *peak_out, uint32_t *clipped_out) {
  uint64_t sum_sq = 0U;
  uint32_t peak = 0U;
  uint32_t clipped = 0U;
  for (size_t i = 0U; i < count; ++i) {
    const int32_t v = samples[i];
    const uint32_t mag = v < 0 ? (uint32_t)(-v) : (uint32_t)v;
    if (mag > peak) peak = mag;
    if (mag >= 32760U) ++clipped;
    sum_sq += (uint64_t)mag * (uint64_t)mag;
  }
  if (peak_out != NULL) *peak_out = peak;
  if (clipped_out != NULL) *clipped_out = clipped;
  if (count == 0U) return 0U;
  return (uint32_t)sqrt((double)(sum_sq / count));
}

void iterate_kit_audio_debug_tap_mic(
    const int16_t *mic, const int16_t *diag, size_t count) {
  if (mic == NULL || count == 0U) return;
  if (!__atomic_load_n(&dbg.initialized, __ATOMIC_ACQUIRE)) {
    return;
  }
  uint32_t pos = __atomic_load_n(&dbg.mic_pos, __ATOMIC_RELAXED);
  for (size_t i = 0U; i < count; ++i) {
    const uint32_t idx = (pos + (uint32_t)i) & AUDIO_DEBUG_RING_MASK;
    dbg.mic[idx] = mic[i];
    dbg.diag[idx] = diag != NULL ? diag[i] : 0;
  }
  __atomic_store_n(&dbg.mic_pos, pos + (uint32_t)count, __ATOMIC_RELEASE);

  uint32_t peak = 0U;
  uint32_t clipped = 0U;
  const uint32_t rms = compute_stats(mic, count, &peak, &clipped);
  __atomic_store_n(&dbg.mic_peak, peak, __ATOMIC_RELAXED);
  __atomic_store_n(&dbg.mic_rms, rms, __ATOMIC_RELAXED);
  if (clipped > 0U) {
    __atomic_fetch_add(&dbg.mic_clipped, clipped, __ATOMIC_RELAXED);
  }
  if (diag != NULL) {
    uint32_t dpeak = 0U;
    const uint32_t drms = compute_stats(diag, count, &dpeak, NULL);
    __atomic_store_n(&dbg.diag_peak, dpeak, __ATOMIC_RELAXED);
    __atomic_store_n(&dbg.diag_rms, drms, __ATOMIC_RELAXED);
  }
}

void iterate_kit_audio_debug_tap_spk(const int16_t *spk, size_t count) {
  if (spk == NULL || count == 0U) return;
  if (!__atomic_load_n(&dbg.initialized, __ATOMIC_ACQUIRE)) {
    return;
  }
  uint32_t pos = __atomic_load_n(&dbg.spk_pos, __ATOMIC_RELAXED);
  for (size_t i = 0U; i < count; ++i) {
    dbg.spk[(pos + (uint32_t)i) & AUDIO_DEBUG_RING_MASK] = spk[i];
  }
  __atomic_store_n(&dbg.spk_pos, pos + (uint32_t)count, __ATOMIC_RELEASE);

  uint32_t peak = 0U;
  const uint32_t rms = compute_stats(spk, count, &peak, NULL);
  __atomic_store_n(&dbg.spk_peak, peak, __ATOMIC_RELAXED);
  __atomic_store_n(&dbg.spk_rms, rms, __ATOMIC_RELAXED);
}

static void write_u16_le(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFU);
  p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void write_u32_le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFU);
  p[1] = (uint8_t)((v >> 8) & 0xFFU);
  p[2] = (uint8_t)((v >> 16) & 0xFFU);
  p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void build_wav_header(
    uint8_t header[44], uint16_t channels, uint32_t data_bytes) {
  const uint32_t byte_rate =
      (uint32_t)AUDIO_DEBUG_SAMPLE_RATE * channels * sizeof(int16_t);
  const uint16_t block_align = (uint16_t)(channels * sizeof(int16_t));
  const uint32_t riff_size =
      data_bytes == 0xFFFFFFFFU ? 0xFFFFFFFFU : data_bytes + 36U;
  memcpy(header + 0, "RIFF", 4);
  write_u32_le(header + 4, riff_size);
  memcpy(header + 8, "WAVE", 4);
  memcpy(header + 12, "fmt ", 4);
  write_u32_le(header + 16, 16U);
  write_u16_le(header + 20, 1U); /* PCM */
  write_u16_le(header + 22, channels);
  write_u32_le(header + 24, AUDIO_DEBUG_SAMPLE_RATE);
  write_u32_le(header + 28, byte_rate);
  write_u16_le(header + 32, block_align);
  write_u16_le(header + 34, 16U);
  memcpy(header + 36, "data", 4);
  write_u32_le(header + 40, data_bytes);
}

static esp_err_t handle_status(httpd_req_t *req) {
  uint8_t slot = 0U;
  uint8_t gain = 0U;
  iterate_kit_i2s_codec_get_capture_tuning(&slot, &gain);

  char buf[640];
  const int n = snprintf(
      buf, sizeof(buf),
      "{\"sampleRate\":%u,\"ringFrames\":%u,"
      "\"micPos\":%" PRIu32 ",\"spkPos\":%" PRIu32 ","
      "\"micRms\":%" PRIu32 ",\"micPeak\":%" PRIu32 ","
      "\"diagRms\":%" PRIu32 ",\"diagPeak\":%" PRIu32 ","
      "\"spkRms\":%" PRIu32 ",\"spkPeak\":%" PRIu32 ","
      "\"micClipped\":%" PRIu32 ","
      "\"captureSlot\":%u,\"captureGain\":%u,"
      "\"internalFree\":%u,\"internalMin\":%u,\"internalLargest\":%u,"
      "\"dmaLargest\":%u,\"psramFree\":%u}\n",
      AUDIO_DEBUG_SAMPLE_RATE, AUDIO_DEBUG_RING_FRAMES,
      __atomic_load_n(&dbg.mic_pos, __ATOMIC_RELAXED),
      __atomic_load_n(&dbg.spk_pos, __ATOMIC_RELAXED),
      __atomic_load_n(&dbg.mic_rms, __ATOMIC_RELAXED),
      __atomic_load_n(&dbg.mic_peak, __ATOMIC_RELAXED),
      __atomic_load_n(&dbg.diag_rms, __ATOMIC_RELAXED),
      __atomic_load_n(&dbg.diag_peak, __ATOMIC_RELAXED),
      __atomic_load_n(&dbg.spk_rms, __ATOMIC_RELAXED),
      __atomic_load_n(&dbg.spk_peak, __ATOMIC_RELAXED),
      __atomic_load_n(&dbg.mic_clipped, __ATOMIC_RELAXED),
      (unsigned)slot, (unsigned)gain,
      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
      (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
      (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

static esp_err_t handle_config(httpd_req_t *req) {
  uint8_t slot = 0U;
  uint8_t gain = 0U;
  iterate_kit_i2s_codec_get_capture_tuning(&slot, &gain);

  char query[128];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char val[16];
    if (httpd_query_key_value(query, "slot", val, sizeof(val)) == ESP_OK) {
      const long v = strtol(val, NULL, 10);
      if (v >= 0 && v <= 1) slot = (uint8_t)v;
    }
    if (httpd_query_key_value(query, "gain", val, sizeof(val)) == ESP_OK) {
      const long v = strtol(val, NULL, 10);
      if (v >= 1 && v <= 128) gain = (uint8_t)v;
    }
    if (httpd_query_key_value(query, "reset", val, sizeof(val)) == ESP_OK) {
      __atomic_store_n(&dbg.mic_clipped, 0U, __ATOMIC_RELAXED);
      iterate_kit_i2s_codec_reset_echo_peaks();
    }
    iterate_kit_i2s_codec_set_capture_tuning(slot, gain);
    ESP_LOGI(TAG, "capture tuning updated: slot=%u gain=%u", (unsigned)slot, (unsigned)gain);
  }
  return handle_status(req);
}

static esp_err_t send_ring_snapshot(httpd_req_t *req, int mode) {
  /* mode: 0 = stereo duplex (L=mic, R=spk), 1 = mono mic, 2 = mono diag */
  if (!__atomic_load_n(&dbg.initialized, __ATOMIC_ACQUIRE)) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ring unavailable");
    return ESP_FAIL;
  }
  const uint32_t mic_end = __atomic_load_n(&dbg.mic_pos, __ATOMIC_ACQUIRE);
  const uint32_t spk_end = __atomic_load_n(&dbg.spk_pos, __ATOMIC_ACQUIRE);
  const uint32_t frames =
      mic_end < AUDIO_DEBUG_RING_FRAMES ? mic_end : AUDIO_DEBUG_RING_FRAMES;
  const uint32_t mic_start = mic_end - frames;
  const uint32_t spk_start = spk_end >= frames ? spk_end - frames : 0U;
  const uint16_t channels = (mode == 0) ? 2U : 1U;
  const uint32_t data_bytes = frames * channels * (uint32_t)sizeof(int16_t);

  uint8_t hdr[44];
  build_wav_header(hdr, channels, data_bytes);
  httpd_resp_set_type(req, "audio/wav");
  if (httpd_resp_send_chunk(req, (const char *)hdr, sizeof(hdr)) != ESP_OK) {
    return ESP_FAIL;
  }

  EXT_RAM_BSS_ATTR static int16_t chunk[512]; /* 256 stereo frames or 512 mono frames = 1024 bytes */
  const uint32_t step = (mode == 0) ? 256U : 512U;
  for (uint32_t off = 0U; off < frames; off += step) {
    const uint32_t n = (frames - off) < step ? (frames - off) : step;
    if (mode == 0) {
      for (uint32_t i = 0U; i < n; ++i) {
        chunk[i * 2U] = dbg.mic[(mic_start + off + i) & AUDIO_DEBUG_RING_MASK];
        chunk[i * 2U + 1U] = dbg.spk[(spk_start + off + i) & AUDIO_DEBUG_RING_MASK];
      }
    } else if (mode == 1) {
      for (uint32_t i = 0U; i < n; ++i) {
        chunk[i] = dbg.mic[(mic_start + off + i) & AUDIO_DEBUG_RING_MASK];
      }
    } else {
      for (uint32_t i = 0U; i < n; ++i) {
        chunk[i] = dbg.diag[(mic_start + off + i) & AUDIO_DEBUG_RING_MASK];
      }
    }
    if (httpd_resp_send_chunk(
            req, (const char *)chunk, (ssize_t)(n * channels * sizeof(int16_t))) != ESP_OK) {
      return ESP_FAIL;
    }
  }
  return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t handle_capture_duplex(httpd_req_t *req) {
  return send_ring_snapshot(req, 0);
}

static esp_err_t handle_capture_mic(httpd_req_t *req) {
  return send_ring_snapshot(req, 1);
}

static esp_err_t handle_capture_diag(httpd_req_t *req) {
  return send_ring_snapshot(req, 2);
}

static esp_err_t handle_live_duplex(httpd_req_t *req) {
  if (!__atomic_load_n(&dbg.initialized, __ATOMIC_ACQUIRE)) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ring unavailable");
    return ESP_FAIL;
  }
  uint8_t hdr[44];
  build_wav_header(hdr, 2U, 0xFFFFFFFFU);
  httpd_resp_set_type(req, "audio/wav");
  if (httpd_resp_send_chunk(req, (const char *)hdr, sizeof(hdr)) != ESP_OK) {
    return ESP_FAIL;
  }

  uint32_t mic_cursor = __atomic_load_n(&dbg.mic_pos, __ATOMIC_ACQUIRE);
  uint32_t spk_cursor = __atomic_load_n(&dbg.spk_pos, __ATOMIC_ACQUIRE);
  int16_t chunk[320 * 2]; /* 20 ms stereo */
  for (;;) {
    const uint32_t mic_now = __atomic_load_n(&dbg.mic_pos, __ATOMIC_ACQUIRE);
    const uint32_t avail = mic_now - mic_cursor;
    if (avail < 320U) {
      vTaskDelay(pdMS_TO_TICKS(15));
      continue;
    }
    if (avail > AUDIO_DEBUG_RING_FRAMES / 2U) {
      mic_cursor = mic_now - 320U;
      spk_cursor = __atomic_load_n(&dbg.spk_pos, __ATOMIC_ACQUIRE) - 320U;
    }
    for (uint32_t i = 0U; i < 320U; ++i) {
      chunk[i * 2U] = dbg.mic[(mic_cursor + i) & AUDIO_DEBUG_RING_MASK];
      chunk[i * 2U + 1U] = dbg.spk[(spk_cursor + i) & AUDIO_DEBUG_RING_MASK];
    }
    mic_cursor += 320U;
    spk_cursor += 320U;
    if (httpd_resp_send_chunk(req, (const char *)chunk, sizeof(chunk)) != ESP_OK) {
      break;
    }
  }
  return ESP_OK;
}

void iterate_kit_audio_debug_http_start(void) {
  ensure_ring_allocated();
  if (dbg.server_started) return;

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = AUDIO_DEBUG_PORT;
  config.ctrl_port = 32769;
  config.core_id = 0;
  config.task_priority = tskIDLE_PRIORITY + 2;
  config.stack_size = 4096;
  config.max_open_sockets = 3;
  config.lru_purge_enable = true;

  if (httpd_start(&dbg.server, &config) != ESP_OK) {
    ESP_LOGW(TAG, "failed to start debug HTTP server on port %d", AUDIO_DEBUG_PORT);
    return;
  }

  static const httpd_uri_t routes[] = {
      {.uri = "/status", .method = HTTP_GET, .handler = handle_status},
      {.uri = "/config", .method = HTTP_GET, .handler = handle_config},
      {.uri = "/capture/duplex.wav", .method = HTTP_GET, .handler = handle_capture_duplex},
      {.uri = "/capture/mic.wav", .method = HTTP_GET, .handler = handle_capture_mic},
      {.uri = "/capture/diag.wav", .method = HTTP_GET, .handler = handle_capture_diag},
      {.uri = "/audio/duplex.wav", .method = HTTP_GET, .handler = handle_live_duplex},
  };
  for (size_t i = 0U; i < sizeof(routes) / sizeof(routes[0]); ++i) {
    (void)httpd_register_uri_handler(dbg.server, &routes[i]);
  }
  dbg.server_started = true;

  esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  esp_netif_ip_info_t ip = {0};
  if (sta != NULL && esp_netif_get_ip_info(sta, &ip) == ESP_OK) {
    ESP_LOGI(TAG, "audio debug server listening on http://" IPSTR ":%d/status",
             IP2STR(&ip.ip), AUDIO_DEBUG_PORT);
  } else {
    ESP_LOGI(TAG, "audio debug server listening on port %d", AUDIO_DEBUG_PORT);
  }
}
