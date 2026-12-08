#include "iterate/kit/platforms/webrtc_media.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "iterate/kit/platforms/esp_tls_stream.h"
#include "iterate/kit/websocket_client.h"

static const char *TAG = "kit-pcm-ws";

enum {
  PCM_WS_FRAME_SAMPLES = 320,
  PCM_WS_FRAME_BYTES = PCM_WS_FRAME_SAMPLES * 2,
  PCM_WS_TX_QUEUE_DEPTH = 64,
  PCM_WS_CTRL_QUEUE_DEPTH = 4,
  PCM_WS_CTRL_SLOT_BYTES = 48,
  PCM_WS_RX_STORAGE = 4096,
  PCM_WS_TX_STORAGE = 2048,
  PCM_WS_ACCUM_CAPACITY = 4096,
  PCM_WS_TASK_STACK = 10240,
  PCM_WS_TASK_PRIORITY = 7,
  PCM_WS_TASK_CORE = 1,
  PCM_WS_TLS_TIMEOUT_MS = 8000,
  PCM_WS_KEEPALIVE_MS = 20000,
  PCM_WS_APP_PING_US = 25000000LL,
};

struct iterate_kit_pcm_ws_session {
  iterate_kit_pcm_ws_callbacks_t cb;
  char url[512];
  struct iterate_kit_websocket_client ws;
  struct iterate_kit_esp_tls_stream tls;
  uint8_t rx_storage[PCM_WS_RX_STORAGE];
  uint8_t tx_storage[PCM_WS_TX_STORAGE];
  uint8_t rx_accum[PCM_WS_ACCUM_CAPACITY];
  size_t rx_accum_len;
  uint8_t rx_accum_opcode;
  bool rx_accum_overflow;

  QueueHandle_t tx_pcm_queue;
  QueueHandle_t tx_ctrl_queue;
  int16_t tx_pending[PCM_WS_FRAME_SAMPLES];
  bool tx_has_pending;
  char ctrl_pending[PCM_WS_CTRL_SLOT_BYTES];
  bool ctrl_has_pending;
  int64_t last_tx_us;

  TaskHandle_t task;
  atomic_bool running;
  atomic_bool task_done;
  atomic_int state;
  atomic_uint_fast32_t tx_frames;
  atomic_uint_fast32_t rx_frames;
  atomic_uint_fast32_t tx_errors;
  atomic_uint_fast32_t rx_errors;
};

static void set_state(iterate_kit_pcm_ws_session_t *s, iterate_kit_webrtc_state_t next) {
  int prev = atomic_exchange(&s->state, (int)next);
  if (prev != (int)next && s->cb.on_state) {
    s->cb.on_state(s->cb.context, next);
  }
}

static void handle_complete_frame(iterate_kit_pcm_ws_session_t *s) {
  if (s->rx_accum_overflow || s->rx_accum_len == 0U) {
    s->rx_accum_len = 0U;
    s->rx_accum_overflow = false;
    return;
  }
  if (s->rx_accum_opcode == ITERATE_KIT_WEBSOCKET_BINARY) {
    /* Detect 4-byte in-band "IT" header: [0x49, 0x54, flags, seq] + optional PCM16. */
    const bool framed = s->rx_accum_len >= 4U &&
        s->rx_accum[0] == 0x49U && s->rx_accum[1] == 0x54U &&
        ((s->rx_accum_len - 4U) % sizeof(int16_t) == 0U);
    if (framed) {
      const uint8_t flags = s->rx_accum[2];
      const size_t pcm_bytes = s->rx_accum_len - 4U;
      const int16_t *pcm = pcm_bytes > 0U ? (const int16_t *)(s->rx_accum + 4U) : NULL;
      if (pcm_bytes > 0U) atomic_fetch_add(&s->rx_frames, 1U);
      if (s->cb.on_remote_pcm_framed) {
        s->cb.on_remote_pcm_framed(s->cb.context, pcm, pcm_bytes / sizeof(int16_t), flags);
      } else {
        if ((flags & ITERATE_KIT_PCM_WS_FLAG_CLEAR_BEFORE) != 0U && s->cb.on_clear) {
          s->cb.on_clear(s->cb.context);
        }
        if (pcm != NULL && s->cb.on_remote_pcm) {
          s->cb.on_remote_pcm(s->cb.context, pcm, pcm_bytes / sizeof(int16_t));
        }
      }
    } else if (s->rx_accum_len >= 2U) {
      atomic_fetch_add(&s->rx_frames, 1U);
      if (s->cb.on_remote_pcm_framed) {
        s->cb.on_remote_pcm_framed(
            s->cb.context,
            (const int16_t *)s->rx_accum,
            s->rx_accum_len / sizeof(int16_t),
            0U);
      } else if (s->cb.on_remote_pcm) {
        s->cb.on_remote_pcm(
            s->cb.context,
            (const int16_t *)s->rx_accum,
            s->rx_accum_len / sizeof(int16_t));
      }
    }
  } else if (s->rx_accum_opcode == ITERATE_KIT_WEBSOCKET_TEXT) {
    const size_t n = s->rx_accum_len < sizeof(s->rx_accum) - 1U
        ? s->rx_accum_len
        : sizeof(s->rx_accum) - 1U;
    s->rx_accum[n] = '\0';
    if (strstr((const char *)s->rx_accum, "clear") != NULL && s->cb.on_clear) {
      s->cb.on_clear(s->cb.context);
    }
  }
  s->rx_accum_len = 0U;
  s->rx_accum_overflow = false;
}

static void pcm_ws_task(void *arg) {
  iterate_kit_pcm_ws_session_t *s = (iterate_kit_pcm_ws_session_t *)arg;
  const struct iterate_kit_websocket_client_options opts = {
      .url = s->url,
      .headers = NULL,
      .receive_storage = s->rx_storage,
      .receive_storage_capacity = sizeof(s->rx_storage),
      .transmit_storage = s->tx_storage,
      .transmit_storage_capacity = sizeof(s->tx_storage),
      .keepalive_ms = PCM_WS_KEEPALIVE_MS,
      .stream = &iterate_kit_esp_tls_stream_ops,
      .stream_context = &s->tls,
  };

  if (iterate_kit_websocket_client_prepare(&s->ws, &opts) != ITERATE_KIT_OK) {
    ESP_LOGE(TAG, "websocket prepare failed for url");
    set_state(s, ITERATE_KIT_WEBRTC_STATE_FAILED);
    atomic_store(&s->task_done, true);
    vTaskDelete(NULL);
    return;
  }
  iterate_kit_esp_tls_stream_prepare(&s->tls, &s->ws.endpoint, PCM_WS_TLS_TIMEOUT_MS);
  set_state(s, ITERATE_KIT_WEBRTC_STATE_CONNECTING);

  bool open_ok = false;
  while (atomic_load(&s->running)) {
    const int64_t now_us = esp_timer_get_time();
    const enum iterate_kit_websocket_open_result res =
        iterate_kit_websocket_client_open(&s->ws, now_us);
    if (res == ITERATE_KIT_WEBSOCKET_OPEN_READY) {
      open_ok = true;
      break;
    }
    if (res == ITERATE_KIT_WEBSOCKET_OPEN_FAILED) {
      ESP_LOGE(TAG, "websocket open failed (status=%ld err=%d tls=%ld)",
               (long)s->ws.last_upgrade_status, s->ws.last_error, (long)s->tls.last_error);
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }

  if (!open_ok || !atomic_load(&s->running)) {
    iterate_kit_websocket_client_close(&s->ws);
    set_state(s, atomic_load(&s->running) ? ITERATE_KIT_WEBRTC_STATE_FAILED
                                          : ITERATE_KIT_WEBRTC_STATE_CLOSED);
    atomic_store(&s->task_done, true);
    vTaskDelete(NULL);
    return;
  }

  ESP_LOGI(TAG, "PCM WebSocket connected");
  s->last_tx_us = esp_timer_get_time();
  set_state(s, ITERATE_KIT_WEBRTC_STATE_CONNECTED);

  while (atomic_load(&s->running)) {
    const int64_t now_us = esp_timer_get_time();
    bool progressed = false;

    /* 1. Service WebSocket ping/pong/close control frames. */
    const enum iterate_kit_websocket_tx_result ctrl =
        iterate_kit_websocket_client_service_control(&s->ws, now_us);
    if (ctrl == ITERATE_KIT_WEBSOCKET_TX_FAILED) {
      set_state(s, ITERATE_KIT_WEBRTC_STATE_FAILED);
      break;
    }

    /* 1b. Drain outbound JSON control messages (start/stop/ping) ahead of PCM. */
    if (!s->ctrl_has_pending && s->tx_ctrl_queue != NULL) {
      if (xQueueReceive(s->tx_ctrl_queue, s->ctrl_pending, 0) == pdTRUE) {
        s->ctrl_has_pending = true;
      } else if (now_us - s->last_tx_us >= PCM_WS_APP_PING_US) {
        snprintf(s->ctrl_pending, sizeof(s->ctrl_pending), "%s", "{\"type\":\"ping\"}");
        s->ctrl_has_pending = true;
      }
    }
    if (s->ctrl_has_pending) {
      const enum iterate_kit_websocket_tx_result tx =
          iterate_kit_websocket_client_send(
              &s->ws,
              ITERATE_KIT_WEBSOCKET_TEXT,
              (const uint8_t *)s->ctrl_pending,
              strlen(s->ctrl_pending));
      if (tx == ITERATE_KIT_WEBSOCKET_TX_SENT) {
        s->ctrl_has_pending = false;
        s->last_tx_us = now_us;
        progressed = true;
      } else if (tx == ITERATE_KIT_WEBSOCKET_TX_FAILED) {
        atomic_fetch_add(&s->tx_errors, 1U);
        set_state(s, ITERATE_KIT_WEBRTC_STATE_FAILED);
        goto done;
      }
    }

    /* 2. Receive inbound binary PCM16 frames and text control ("clear") frames. */
    for (int rx_i = 0; rx_i < 8; ++rx_i) {
      struct iterate_kit_websocket_chunk chunk;
      const enum iterate_kit_websocket_receive_result rx =
          iterate_kit_websocket_client_receive(&s->ws, now_us, &chunk);
      if (rx == ITERATE_KIT_WEBSOCKET_RECEIVE_IDLE) break;
      progressed = true;
      if (rx == ITERATE_KIT_WEBSOCKET_RECEIVE_DATA) {
        if (chunk.payload_offset == 0U) {
          s->rx_accum_len = 0U;
          s->rx_accum_opcode = chunk.opcode;
          s->rx_accum_overflow = false;
        }
        if (!s->rx_accum_overflow) {
          if (s->rx_accum_len + chunk.byte_count <= sizeof(s->rx_accum)) {
            if (chunk.byte_count > 0U && chunk.bytes != NULL) {
              memcpy(s->rx_accum + s->rx_accum_len, chunk.bytes, chunk.byte_count);
              s->rx_accum_len += chunk.byte_count;
            }
          } else {
            s->rx_accum_overflow = true;
            atomic_fetch_add(&s->rx_errors, 1U);
          }
        }
        if (chunk.final) {
          handle_complete_frame(s);
        }
      } else if (rx == ITERATE_KIT_WEBSOCKET_RECEIVE_PEER_CLOSE ||
                 rx == ITERATE_KIT_WEBSOCKET_RECEIVE_DISCONNECTED ||
                 rx == ITERATE_KIT_WEBSOCKET_RECEIVE_PROTOCOL_FAILURE) {
        ESP_LOGW(TAG, "PCM WebSocket ended (rx=%d close=%ld)",
                 (int)rx, (long)s->ws.last_peer_close_status_code);
        set_state(s, ITERATE_KIT_WEBRTC_STATE_FAILED);
        goto done;
      }
    }

    /* 3. Drain outbound 640-byte binary PCM16 mic frames (lossless, 8/iter for instant pre-roll burst). */
    for (int tx_i = 0; tx_i < 8; ++tx_i) {
      if (!s->tx_has_pending) {
        if (xQueueReceive(s->tx_pcm_queue, s->tx_pending, 0) != pdTRUE) break;
        s->tx_has_pending = true;
      }
      const enum iterate_kit_websocket_tx_result tx =
          iterate_kit_websocket_client_send(
              &s->ws,
              ITERATE_KIT_WEBSOCKET_BINARY,
              s->tx_pending,
              PCM_WS_FRAME_BYTES);
      if (tx == ITERATE_KIT_WEBSOCKET_TX_SENT) {
        s->tx_has_pending = false;
        s->last_tx_us = now_us;
        atomic_fetch_add(&s->tx_frames, 1U);
        progressed = true;
      } else if (tx == ITERATE_KIT_WEBSOCKET_TX_PROGRESS ||
                 tx == ITERATE_KIT_WEBSOCKET_TX_DEFERRED) {
        break;
      } else {
        atomic_fetch_add(&s->tx_errors, 1U);
        set_state(s, ITERATE_KIT_WEBRTC_STATE_FAILED);
        goto done;
      }
    }

    if (!progressed) {
      vTaskDelay(pdMS_TO_TICKS(2));
    }
  }

done:
  iterate_kit_websocket_client_close(&s->ws);
  if (!atomic_load(&s->running)) {
    set_state(s, ITERATE_KIT_WEBRTC_STATE_CLOSED);
  }
  atomic_store(&s->task_done, true);
  vTaskDelete(NULL);
}

iterate_kit_pcm_ws_session_t *iterate_kit_pcm_ws_open(
    const char *url,
    const iterate_kit_pcm_ws_callbacks_t *callbacks) {
  if (!url || url[0] == '\0' || !callbacks) return NULL;
  iterate_kit_pcm_ws_session_t *s = heap_caps_calloc(
      1, sizeof(*s), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s) return NULL;

  s->cb = *callbacks;
  snprintf(s->url, sizeof(s->url), "%s", url);
  atomic_init(&s->running, true);
  atomic_init(&s->task_done, false);
  atomic_init(&s->state, (int)ITERATE_KIT_WEBRTC_STATE_IDLE);

  s->tx_pcm_queue = xQueueCreateWithCaps(
      PCM_WS_TX_QUEUE_DEPTH, PCM_WS_FRAME_BYTES, MALLOC_CAP_SPIRAM);
  s->tx_ctrl_queue = xQueueCreateWithCaps(
      PCM_WS_CTRL_QUEUE_DEPTH, PCM_WS_CTRL_SLOT_BYTES, MALLOC_CAP_SPIRAM);
  if (!s->tx_pcm_queue || !s->tx_ctrl_queue) {
    if (s->tx_pcm_queue) vQueueDeleteWithCaps(s->tx_pcm_queue);
    if (s->tx_ctrl_queue) vQueueDeleteWithCaps(s->tx_ctrl_queue);
    free(s);
    return NULL;
  }

  /* Internal RAM stack (10 KB) for ESP-TLS certificate verification. */
  BaseType_t ok = xTaskCreatePinnedToCore(
      pcm_ws_task,
      "kit-pcm-ws",
      PCM_WS_TASK_STACK,
      s,
      PCM_WS_TASK_PRIORITY,
      &s->task,
      PCM_WS_TASK_CORE);
  if (ok != pdPASS) {
    vQueueDeleteWithCaps(s->tx_pcm_queue);
    vQueueDeleteWithCaps(s->tx_ctrl_queue);
    free(s);
    return NULL;
  }
  return s;
}

void iterate_kit_pcm_ws_close(iterate_kit_pcm_ws_session_t *s) {
  if (!s) return;
  atomic_store(&s->running, false);
  int waited = 0;
  while (!atomic_load(&s->task_done) && waited < 6000) {
    vTaskDelay(pdMS_TO_TICKS(10));
    waited += 10;
  }
  if (s->tx_pcm_queue) {
    vQueueDeleteWithCaps(s->tx_pcm_queue);
    s->tx_pcm_queue = NULL;
  }
  if (s->tx_ctrl_queue) {
    vQueueDeleteWithCaps(s->tx_ctrl_queue);
    s->tx_ctrl_queue = NULL;
  }
  free(s);
}

bool iterate_kit_pcm_ws_send_pcm(
    iterate_kit_pcm_ws_session_t *s,
    const int16_t *samples,
    size_t sample_count) {
  if (!s || !samples || sample_count != PCM_WS_FRAME_SAMPLES || !s->tx_pcm_queue) {
    return false;
  }
  if ((iterate_kit_webrtc_state_t)atomic_load(&s->state) != ITERATE_KIT_WEBRTC_STATE_CONNECTED) {
    return false;
  }
  return xQueueSend(s->tx_pcm_queue, samples, 0) == pdTRUE;
}

bool iterate_kit_pcm_ws_send_control(
    iterate_kit_pcm_ws_session_t *s,
    const char *json) {
  if (!s || !json || json[0] == '\0' || !s->tx_ctrl_queue) return false;
  if ((iterate_kit_webrtc_state_t)atomic_load(&s->state) != ITERATE_KIT_WEBRTC_STATE_CONNECTED) {
    return false;
  }
  char slot[PCM_WS_CTRL_SLOT_BYTES];
  snprintf(slot, sizeof(slot), "%s", json);
  return xQueueSend(s->tx_ctrl_queue, slot, 0) == pdTRUE;
}

void iterate_kit_pcm_ws_flush_tx(iterate_kit_pcm_ws_session_t *s) {
  if (!s || !s->tx_pcm_queue) return;
  xQueueReset(s->tx_pcm_queue);
}

iterate_kit_webrtc_state_t iterate_kit_pcm_ws_state(
    const iterate_kit_pcm_ws_session_t *s) {
  return s ? (iterate_kit_webrtc_state_t)atomic_load(&s->state)
           : ITERATE_KIT_WEBRTC_STATE_IDLE;
}

void iterate_kit_pcm_ws_stats(
    const iterate_kit_pcm_ws_session_t *s,
    iterate_kit_webrtc_stats_t *out) {
  if (!out) return;
  if (!s) {
    memset(out, 0, sizeof(*out));
    return;
  }
  out->opus_tx_frames = (uint32_t)atomic_load(&s->tx_frames);
  out->opus_rx_frames = (uint32_t)atomic_load(&s->rx_frames);
  out->opus_tx_errors = (uint32_t)atomic_load(&s->tx_errors);
  out->opus_rx_errors = (uint32_t)atomic_load(&s->rx_errors);
}
