#include "iterate/kit/platforms/audio_url_stream.h"

#include "iterate/kit/ogg_vorbis_stream.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "kit-audio-url";

enum {
  /* 12 KiB stack gives safe headroom for esp_http_client TLS + stb_vorbis. */
  AUDIO_URL_TASK_STACK = 12288,
  /* Below wake_word (5), WebRTC (8), I2S (16/17), Wi-Fi/lwIP (18/23). */
  AUDIO_URL_TASK_PRIORITY = 4,
  AUDIO_URL_READ_CHUNK = 4096,
  AUDIO_URL_MAX_LEN = 512,
  /* 16 * 640 B = 320 ms buffered (~10 KiB in PSRAM only while playing). */
  AUDIO_URL_QUEUE_DEPTH = 16,
};

struct url_chunk_msg {
  uint32_t token;
  uint32_t generation;
  uint16_t length;
  bool done;
  uint8_t data[ITERATE_KIT_AUDIO_URL_CHUNK_BYTES];
};

static atomic_uint_fast32_t active_stream_token = 0U;
static atomic_bool task_running = false;
static StaticSemaphore_t queue_mutex_buf;
static SemaphoreHandle_t queue_mutex = NULL;
static QueueHandle_t active_queue = NULL;
static StaticQueue_t *active_queue_struct = NULL;
static uint8_t *active_queue_storage = NULL;

static void ensure_queue_mutex(void) {
  if (queue_mutex == NULL) {
    queue_mutex = xSemaphoreCreateMutexStatic(&queue_mutex_buf);
  }
}

struct url_stream_job {
  uint32_t token;
  uint32_t generation;
  enum iterate_kit_audio_format format;
  bool has_aes_key;
  uint8_t aes_key[16];
  char url[AUDIO_URL_MAX_LEN];
  QueueHandle_t queue;
};

static bool enqueue_bytes_paced(
    const struct url_stream_job *job, const uint8_t *data, size_t len) {
  size_t off = 0U;
  while (off < len) {
    if (atomic_load_explicit(&active_stream_token, memory_order_acquire) != job->token) {
      return false;
    }
    struct url_chunk_msg msg = {0};
    const size_t take = (len - off < ITERATE_KIT_AUDIO_URL_CHUNK_BYTES)
                            ? (len - off)
                            : ITERATE_KIT_AUDIO_URL_CHUNK_BYTES;
    msg.token = job->token;
    msg.generation = job->generation;
    msg.length = (uint16_t)take;
    msg.done = false;
    memcpy(msg.data, data + off, take);
    while (xQueueSend(job->queue, &msg, pdMS_TO_TICKS(20)) != pdTRUE) {
      if (atomic_load_explicit(&active_stream_token, memory_order_acquire) != job->token) {
        return false;
      }
    }
    off += take;
  }
  return true;
}

static void enqueue_done_marker(const struct url_stream_job *job) {
  struct url_chunk_msg msg = {0};
  msg.token = job->token;
  msg.generation = job->generation;
  msg.length = 0U;
  msg.done = true;
  /* Best-effort push; if stopped, app task already flushed. */
  (void)xQueueSend(job->queue, &msg, pdMS_TO_TICKS(50));
}

struct ogg_emit_ctx {
  const struct url_stream_job *job;
  bool aborted;
};

static void on_ogg_pcm(
    const int16_t *pcm, size_t frames, uint8_t channels, void *context) {
  struct ogg_emit_ctx *emit = (struct ogg_emit_ctx *)context;
  if (emit->aborted) return;
  const size_t bytes = frames * (size_t)channels * sizeof(int16_t);
  if (!enqueue_bytes_paced(emit->job, (const uint8_t *)pcm, bytes)) {
    emit->aborted = true;
  }
}

static void destroy_active_queue(QueueHandle_t expected_q) {
  StaticQueue_t *q_struct = NULL;
  uint8_t *q_storage = NULL;
  ensure_queue_mutex();
  xSemaphoreTake(queue_mutex, portMAX_DELAY);
  if (active_queue == expected_q) {
    active_queue = NULL;
    q_struct = active_queue_struct;
    q_storage = active_queue_storage;
    active_queue_struct = NULL;
    active_queue_storage = NULL;
  }
  xSemaphoreGive(queue_mutex);
  if (q_struct != NULL) {
    vQueueDelete(expected_q);
    free(q_struct);
  }
  if (q_storage != NULL) {
    free(q_storage);
  }
}

static void url_stream_task(void *arg) {
  struct url_stream_job *job = (struct url_stream_job *)arg;
  esp_http_client_handle_t client = NULL;
  struct iterate_kit_ogg_stream *ogg = NULL;
  uint8_t *buf = NULL;

  buf = (uint8_t *)heap_caps_malloc(AUDIO_URL_READ_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (buf == NULL) buf = (uint8_t *)malloc(AUDIO_URL_READ_CHUNK);
  if (buf == NULL) {
    ESP_LOGE(TAG, "failed to allocate read buffer");
    goto cleanup;
  }

  if (job->format == ITERATE_KIT_AUDIO_FORMAT_OGG_VORBIS) {
    struct iterate_kit_ogg_stream_config ogg_cfg = {
      .output_sample_rate_hz = 16000U,
      .output_channels = 1U,
      .spotify_aes_encrypted = job->has_aes_key,
    };
    if (job->has_aes_key) {
      memcpy(ogg_cfg.aes_key, job->aes_key, sizeof(ogg_cfg.aes_key));
    }
    ogg = iterate_kit_ogg_stream_open(&ogg_cfg);
    if (ogg == NULL) {
      ESP_LOGE(TAG, "failed to allocate PSRAM Ogg Vorbis decoder");
      goto cleanup;
    }
  }

  const esp_http_client_config_t http_cfg = {
    .url = job->url,
    .method = HTTP_METHOD_GET,
    .timeout_ms = 5000,
    .buffer_size = AUDIO_URL_READ_CHUNK,
    .max_redirection_count = 4,
    .crt_bundle_attach = esp_crt_bundle_attach,
  };
  client = esp_http_client_init(&http_cfg);
  if (client == NULL) {
    ESP_LOGE(TAG, "esp_http_client_init failed");
    goto cleanup;
  }

  if (esp_http_client_open(client, 0) != ESP_OK) {
    ESP_LOGE(TAG, "HTTPS open failed for %s", job->url);
    goto cleanup;
  }
  (void)esp_http_client_fetch_headers(client);
  const int status = esp_http_client_get_status_code(client);
  if (status < 200 || status >= 300) {
    ESP_LOGE(TAG, "HTTP status %d for %s", status, job->url);
    goto cleanup;
  }

  ESP_LOGI(TAG, "streaming fmt=%d gen=%" PRIu32 " from %s",
      (int)job->format, job->generation, job->url);

  while (atomic_load_explicit(&active_stream_token, memory_order_acquire) == job->token) {
    const int n = esp_http_client_read(client, (char *)buf, AUDIO_URL_READ_CHUNK);
    if (n < 0) {
      ESP_LOGW(TAG, "HTTPS read error %d", n);
      break;
    }
    if (n == 0) {
      if (esp_http_client_is_complete_data_received(client)) {
        break;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }
      break;
    }

    if (ogg != NULL) {
      struct ogg_emit_ctx emit = {.job = job, .aborted = false};
      if (!iterate_kit_ogg_stream_feed(ogg, buf, (size_t)n, on_ogg_pcm, &emit) ||
          emit.aborted) {
        break;
      }
    } else {
      if (!enqueue_bytes_paced(job, buf, (size_t)n)) {
        break;
      }
    }
  }

cleanup:
  if (ogg != NULL) {
    iterate_kit_ogg_stream_close(ogg);
    ogg = NULL;
  }
  if (client != NULL) {
    (void)esp_http_client_close(client);
    (void)esp_http_client_cleanup(client);
    client = NULL;
  }
  if (buf != NULL) {
    free(buf);
    buf = NULL;
  }
  if (atomic_load_explicit(&active_stream_token, memory_order_acquire) == job->token) {
    enqueue_done_marker(job);
    /* Wait briefly for app task to drain the final buffered chunks unless stopped. */
    for (int i = 0; i < 50; ++i) {
      if (atomic_load_explicit(&active_stream_token, memory_order_acquire) != job->token ||
          uxQueueMessagesWaiting(job->queue) == 0U) {
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(20));
    }
  }
  destroy_active_queue(job->queue);
  free(job);
  atomic_store_explicit(&task_running, false, memory_order_release);
  vTaskDelete(NULL);
}

bool iterate_kit_audio_url_stream_start(
    const struct iterate_kit_audio_url_stream_request *request) {
  if (request == NULL || request->url == NULL || request->url[0] == '\0') {
    return false;
  }
  const size_t url_len = strlen(request->url);
  if (url_len >= AUDIO_URL_MAX_LEN) return false;

  /* Abort any previous stream and wait briefly so two PSRAM arenas never overlap. */
  const uint32_t token =
      (uint32_t)atomic_fetch_add_explicit(&active_stream_token, 1U, memory_order_acq_rel) + 1U;
  for (int i = 0; i < 20 && atomic_load_explicit(&task_running, memory_order_acquire); ++i) {
    vTaskDelay(pdMS_TO_TICKS(15));
  }
  if (atomic_load_explicit(&task_running, memory_order_acquire)) {
    ESP_LOGW(TAG, "previous audio_url task still exiting; refusing overlap");
    return false;
  }

  StaticQueue_t *q_struct = (StaticQueue_t *)malloc(sizeof(StaticQueue_t));
  const size_t q_bytes = AUDIO_URL_QUEUE_DEPTH * sizeof(struct url_chunk_msg);
  uint8_t *q_storage = (uint8_t *)heap_caps_malloc(q_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (q_storage == NULL) q_storage = (uint8_t *)malloc(q_bytes);
  struct url_stream_job *job =
      (struct url_stream_job *)heap_caps_malloc(sizeof(*job), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (job == NULL) job = (struct url_stream_job *)malloc(sizeof(*job));

  if (q_struct == NULL || q_storage == NULL || job == NULL) {
    free(q_struct);
    free(q_storage);
    free(job);
    return false;
  }

  QueueHandle_t q = xQueueCreateStatic(
      AUDIO_URL_QUEUE_DEPTH, sizeof(struct url_chunk_msg), q_storage, q_struct);
  if (q == NULL) {
    free(q_struct);
    free(q_storage);
    free(job);
    return false;
  }

  memset(job, 0, sizeof(*job));
  job->token = token;
  job->generation = request->generation;
  job->format = request->format;
  job->has_aes_key = request->has_aes_key;
  if (request->has_aes_key) {
    memcpy(job->aes_key, request->aes_key, sizeof(job->aes_key));
  }
  memcpy(job->url, request->url, url_len + 1U);
  job->queue = q;

  ensure_queue_mutex();
  xSemaphoreTake(queue_mutex, portMAX_DELAY);
  active_queue = q;
  active_queue_struct = q_struct;
  active_queue_storage = q_storage;
  xSemaphoreGive(queue_mutex);

  atomic_store_explicit(&task_running, true, memory_order_release);
  if (xTaskCreate(
          url_stream_task,
          "audio_url",
          AUDIO_URL_TASK_STACK,
          job,
          AUDIO_URL_TASK_PRIORITY,
          NULL) != pdPASS) {
    atomic_store_explicit(&task_running, false, memory_order_release);
    destroy_active_queue(q);
    free(job);
    return false;
  }
  return true;
}

bool iterate_kit_audio_url_stream_poll(
    uint8_t *out,
    size_t capacity,
    size_t *out_len,
    uint32_t *out_generation,
    bool *out_done) {
  if (out == NULL || out_len == NULL || out_generation == NULL || out_done == NULL) {
    return false;
  }
  struct url_chunk_msg msg = {0};
  bool got = false;

  if (queue_mutex == NULL) return false;
  if (xSemaphoreTake(queue_mutex, 0) != pdTRUE) return false;
  if (active_queue != NULL) {
    got = (xQueueReceive(active_queue, &msg, 0) == pdTRUE);
  }
  xSemaphoreGive(queue_mutex);

  if (!got) return false;
  if (msg.token != atomic_load_explicit(&active_stream_token, memory_order_acquire)) {
    return false;
  }
  const size_t copy = msg.length < capacity ? msg.length : capacity;
  if (copy > 0U) {
    memcpy(out, msg.data, copy);
  }
  *out_len = copy;
  *out_generation = msg.generation;
  *out_done = msg.done;
  return true;
}

void iterate_kit_audio_url_stream_stop(void) {
  (void)atomic_fetch_add_explicit(&active_stream_token, 1U, memory_order_acq_rel);
}
