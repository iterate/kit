#include "iterate/kit/platforms/wake_word.h"
#include <string.h>

enum {
  ITERATE_KIT_WAKE_WORD_STRING_SIZE = 32,
  ITERATE_KIT_WAKE_WORD_MODEL_LIMIT = 16,
  ITERATE_KIT_WAKE_WORD_FILES_PER_MODEL_LIMIT = 16,
  ITERATE_KIT_WAKE_WORD_FILE_RECORD_SIZE = 40,
  ITERATE_KIT_WAKE_WORD_MODEL_RECORD_SIZE = 36,
};

static uint32_t iterate_kit_wake_word_read_u32_le(const unsigned char bytes[4]) {
  return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
      ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static bool iterate_kit_wake_word_range_valid(
    size_t offset, size_t length, size_t total) {
  return offset <= total && length <= total - offset;
}

static bool iterate_kit_wake_word_packed_string_valid(
    const unsigned char value[ITERATE_KIT_WAKE_WORD_STRING_SIZE], bool require_nul) {
  bool nul = false, has_text = false;
  for (size_t i = 0; i < ITERATE_KIT_WAKE_WORD_STRING_SIZE; ++i) {
    if (value[i] == 0U) {
      nul = true;
    } else if (nul || value[i] < 0x21U || value[i] > 0x7eU) {
      return false;
    } else {
      has_text = true;
    }
  }
  return has_text && (!require_nul || nul);
}

static bool iterate_kit_wake_word_packed_string_equals(
    const unsigned char value[ITERATE_KIT_WAKE_WORD_STRING_SIZE], const char *wanted) {
  const size_t length = strlen(wanted);
  return length < ITERATE_KIT_WAKE_WORD_STRING_SIZE &&
      memcmp(value, wanted, length) == 0 && value[length] == '\0';
}

bool iterate_kit_wake_word_model_partition_valid(
    size_t partition_size, iterate_kit_wake_word_read_fn read, void *context,
    const char *model_name) {
  unsigned char bytes[ITERATE_KIT_WAKE_WORD_FILE_RECORD_SIZE];
  if (read == NULL || model_name == NULL || model_name[0] == '\0' ||
      !iterate_kit_wake_word_range_valid(0U, 4U, partition_size) ||
      !read(context, 0U, bytes, 4U)) return false;
  const uint32_t model_count = iterate_kit_wake_word_read_u32_le(bytes);
  if (model_count == 0U || model_count > ITERATE_KIT_WAKE_WORD_MODEL_LIMIT) return false;
  size_t header_end = 4U;
  size_t first_data_offset = partition_size;
  bool found_model = false;
  uint32_t data_count = 0U, index_count = 0U, info_count = 0U;
  for (uint32_t i = 0U; i < model_count; ++i) {
    if (!iterate_kit_wake_word_range_valid(
            header_end, ITERATE_KIT_WAKE_WORD_MODEL_RECORD_SIZE, partition_size) ||
        !read(context, header_end, bytes, ITERATE_KIT_WAKE_WORD_MODEL_RECORD_SIZE)) return false;
    if (!iterate_kit_wake_word_packed_string_valid(bytes, false)) return false;
    const bool wanted = iterate_kit_wake_word_packed_string_equals(bytes, model_name);
    const uint32_t file_count = iterate_kit_wake_word_read_u32_le(bytes + ITERATE_KIT_WAKE_WORD_STRING_SIZE);
    if (file_count == 0U || file_count > ITERATE_KIT_WAKE_WORD_FILES_PER_MODEL_LIMIT) return false;
    header_end += ITERATE_KIT_WAKE_WORD_MODEL_RECORD_SIZE;
    if (wanted && found_model) return false;
    found_model = found_model || wanted;
    for (uint32_t j = 0U; j < file_count; ++j) {
      if (!iterate_kit_wake_word_range_valid(
              header_end, ITERATE_KIT_WAKE_WORD_FILE_RECORD_SIZE, partition_size) ||
          !read(context, header_end, bytes, ITERATE_KIT_WAKE_WORD_FILE_RECORD_SIZE)) return false;
      if (!iterate_kit_wake_word_packed_string_valid(bytes, true)) return false;
      const uint32_t offset = iterate_kit_wake_word_read_u32_le(bytes + 32U);
      const uint32_t length = iterate_kit_wake_word_read_u32_le(bytes + 36U);
      if (length == 0U || !iterate_kit_wake_word_range_valid(offset, length, partition_size)) return false;
      if (iterate_kit_wake_word_packed_string_equals(bytes, "_MODEL_INFO_") &&
          length > 4096U) return false;
      if ((size_t)offset < first_data_offset) first_data_offset = offset;
      if (wanted) {
        if (iterate_kit_wake_word_packed_string_equals(bytes, "wn9_data")) ++data_count;
        if (iterate_kit_wake_word_packed_string_equals(bytes, "wn9_index")) ++index_count;
        if (iterate_kit_wake_word_packed_string_equals(bytes, "_MODEL_INFO_")) ++info_count;
      }
      header_end += ITERATE_KIT_WAKE_WORD_FILE_RECORD_SIZE;
    }
  }
  /* esp-sr uses data offsets while parsing. No file may point back into its
   * variable-size header, even when an individual offset is in flash. */
  if (header_end > partition_size || first_data_offset < header_end) return false;
  return found_model && data_count == 1U && index_count == 1U && info_count == 1U;
}

bool iterate_kit_wake_word_buffer_feed(
    struct iterate_kit_wake_word_buffer *buffer,
    const int16_t *samples, size_t count,
    bool (*consume)(void *context, int16_t *samples), void *context) {
  if (buffer == NULL || buffer->samples == NULL || buffer->capacity == 0U ||
      buffer->capacity > SIZE_MAX / sizeof(int16_t) ||
      buffer->used >= buffer->capacity || consume == NULL ||
      (count != 0U && samples == NULL)) return false;
  while (count != 0U) {
    const size_t room = buffer->capacity - buffer->used;
    const size_t take = count < room ? count : room;
    memcpy(buffer->samples + buffer->used, samples, take * sizeof(*samples));
    buffer->used += take;
    samples += take;
    count -= take;
    if (buffer->used == buffer->capacity) {
      buffer->used = 0U;
      if (!consume(context, buffer->samples)) break;
    }
  }
  return true;
}

#ifdef CONFIG_ITERATE_KIT_WAKE_WORD
#include <inttypes.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "iterate/kit/capabilities/health.h"
#include "iterate/kit/platforms/i2s_codec.h"

#ifdef CONFIG_ITERATE_KIT_WAKE_WORD_ENGINE_CUSTOM_TCN
#include <stdio.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_partition.h"
#include "freertos/semphr.h"
#include "psa/crypto.h"
#include "wake_word_bundle.h"
#include "wake_word_dsp.h"
#include "wake_word_tcn.h"
#ifdef CONFIG_ITERATE_KIT_WW_ITERATE
#include "model_iterate.h"
#endif
#ifdef CONFIG_ITERATE_KIT_WW_OK_ITERATE
#include "model_ok_iterate.h"
#endif
#ifdef CONFIG_ITERATE_KIT_WW_JEEVES
#include "model_jeeves.h"
#endif
#ifdef CONFIG_ITERATE_KIT_WW_OK_JEEVES
#include "model_ok_jeeves.h"
#endif

struct iterate_kit_wake_word_frame {
  int16_t samples[320];
  size_t count;
  uint32_t generation;
  int64_t captured_us;
};

static const char iterate_kit_wake_word_tag[] = "wake_word";
static QueueHandle_t iterate_kit_wake_word_queue;
static SemaphoreHandle_t iterate_kit_tcn_model_mutex;
static atomic_bool iterate_kit_wake_word_enabled_flag;
static portMUX_TYPE iterate_kit_wake_word_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t iterate_kit_wake_word_generation;
static bool iterate_kit_wake_word_pending;
static char iterate_kit_wake_word_pending_name[ITERATE_KIT_WW_BUNDLE_NAME_SIZE];
static char iterate_kit_wake_word_pending_route[ITERATE_KIT_WW_BUNDLE_ROUTE_SIZE];
static char iterate_kit_wake_word_last_name[ITERATE_KIT_WW_BUNDLE_NAME_SIZE];
static char iterate_kit_wake_word_last_route[ITERATE_KIT_WW_BUNDLE_ROUTE_SIZE];
static uint32_t iterate_kit_wake_word_detections;
static uint32_t iterate_kit_wake_word_frames;
static uint32_t iterate_kit_wake_word_max_us;
static uint32_t iterate_kit_wake_word_overruns;

/* Built-in fallback models used when the `model` partition has no IKWW1 bundle. */
static const struct iterate_kit_tcn_model *const iterate_kit_tcn_builtin_models[] = {
#ifdef CONFIG_ITERATE_KIT_WW_ITERATE
  &iterate_kit_ww_iterate_model,
#endif
#ifdef CONFIG_ITERATE_KIT_WW_OK_ITERATE
  &iterate_kit_ww_ok_iterate_model,
#endif
#ifdef CONFIG_ITERATE_KIT_WW_JEEVES
  &iterate_kit_ww_jeeves_model,
#endif
#ifdef CONFIG_ITERATE_KIT_WW_OK_JEEVES
  &iterate_kit_ww_ok_jeeves_model,
#endif
};

enum {
  ITERATE_KIT_TCN_BUILTIN_COUNT =
      (int)(sizeof(iterate_kit_tcn_builtin_models) / sizeof(iterate_kit_tcn_builtin_models[0])),
  ITERATE_KIT_WW_OTA_MAX_BYTES = 1024 * 1024, /* 1 MiB (~34 wake words) */
};

/* Active runtime model table (populated from `model` partition IKWW1 or built-ins). */
static struct iterate_kit_ww_bundle_entry iterate_kit_tcn_entries[ITERATE_KIT_WW_BUNDLE_MAX_MODELS];
static size_t iterate_kit_tcn_active_count;
static bool iterate_kit_tcn_from_partition;
static esp_partition_mmap_handle_t iterate_kit_tcn_mmap_handle;
static const void *iterate_kit_tcn_mmap_ptr;

static struct iterate_kit_ww_dsp iterate_kit_tcn_dsp;
static struct iterate_kit_tcn_state iterate_kit_tcn_states[ITERATE_KIT_WW_BUNDLE_MAX_MODELS];

static void iterate_kit_tcn_load_builtins(void) {
  iterate_kit_tcn_active_count = 0U;
  iterate_kit_tcn_from_partition = false;
  for (int i = 0; i < ITERATE_KIT_TCN_BUILTIN_COUNT &&
                  iterate_kit_tcn_active_count < ITERATE_KIT_WW_BUNDLE_MAX_MODELS; ++i) {
    struct iterate_kit_ww_bundle_entry *e = &iterate_kit_tcn_entries[iterate_kit_tcn_active_count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->name, sizeof(e->name), "%s", iterate_kit_tcn_builtin_models[i]->name);
    e->model = *iterate_kit_tcn_builtin_models[i];
    e->model.name = e->name;
  }
}

static bool iterate_kit_tcn_try_load_partition(void) {
  const esp_partition_t *part = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "model");
  if (part == NULL || part->size < ITERATE_KIT_WW_BUNDLE_HEADER_SIZE) return false;

  if (iterate_kit_tcn_mmap_ptr != NULL) {
    esp_partition_munmap(iterate_kit_tcn_mmap_handle);
    iterate_kit_tcn_mmap_ptr = NULL;
  }

  const void *mapped = NULL;
  esp_partition_mmap_handle_t handle = 0;
  if (esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &mapped, &handle) != ESP_OK) {
    return false;
  }

  size_t count = 0U;
  if (!iterate_kit_ww_bundle_parse(
          (const uint8_t *)mapped, part->size,
          iterate_kit_tcn_entries, ITERATE_KIT_WW_BUNDLE_MAX_MODELS, &count) ||
      count == 0U) {
    esp_partition_munmap(handle);
    return false;
  }

  iterate_kit_tcn_mmap_ptr = mapped;
  iterate_kit_tcn_mmap_handle = handle;
  iterate_kit_tcn_active_count = count;
  iterate_kit_tcn_from_partition = true;
  return true;
}

static bool iterate_kit_wake_word_speaker_playing(void) {
  const bool sound = iterate_kit_i2s_codec_sound_active();
  const int64_t now = esp_timer_get_time();
  static int64_t sound_until_us;
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  if (sound) sound_until_us = now + 100000;
  const bool holding = now < sound_until_us;
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
  return holding || iterate_kit_i2s_codec_speaker_is_playing();
}

bool iterate_kit_wake_word_enabled(void) {
  return atomic_load_explicit(&iterate_kit_wake_word_enabled_flag, memory_order_acquire);
}

void iterate_kit_wake_word_set_enabled(bool enabled) {
  if (iterate_kit_wake_word_queue == NULL) return;
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  if (iterate_kit_wake_word_enabled() != enabled) {
    ++iterate_kit_wake_word_generation;
    iterate_kit_wake_word_pending = false;
    iterate_kit_wake_word_pending_name[0] = '\0';
    iterate_kit_wake_word_pending_route[0] = '\0';
    atomic_store_explicit(&iterate_kit_wake_word_enabled_flag, enabled, memory_order_release);
  }
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
}

void iterate_kit_wake_word_feed(const int16_t *samples, size_t count) {
  const bool playing = iterate_kit_wake_word_speaker_playing();
  struct iterate_kit_wake_word_frame frame;
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  if (playing || samples == NULL || count != ITERATE_KIT_WW_HOP_LEN) {
    ++iterate_kit_wake_word_generation;
    iterate_kit_wake_word_pending = false;
    iterate_kit_wake_word_pending_name[0] = '\0';
    iterate_kit_wake_word_pending_route[0] = '\0';
    portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
    return;
  }
  frame.generation = iterate_kit_wake_word_generation;
  const bool enabled = iterate_kit_wake_word_enabled();
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
  if (!enabled) return;
  memcpy(frame.samples, samples, count * sizeof(*samples));
  frame.count = count;
  frame.captured_us = esp_timer_get_time();
  if (xQueueSend(iterate_kit_wake_word_queue, &frame, 0) != pdTRUE) {
    portENTER_CRITICAL(&iterate_kit_wake_word_lock);
    ++iterate_kit_wake_word_overruns;
    ++iterate_kit_wake_word_generation;
    iterate_kit_wake_word_pending = false;
    iterate_kit_wake_word_pending_name[0] = '\0';
    iterate_kit_wake_word_pending_route[0] = '\0';
    portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
  }
}

static void iterate_kit_wake_word_task(void *context) {
  (void)context;
  uint32_t previous_generation = UINT32_MAX;
  struct iterate_kit_wake_word_frame frame;
  float features[ITERATE_KIT_WW_N_MELS];
  for (;;) {
    if (xQueueReceive(iterate_kit_wake_word_queue, &frame, portMAX_DELAY) != pdTRUE) continue;
    if (xSemaphoreTake(iterate_kit_tcn_model_mutex, portMAX_DELAY) != pdTRUE) continue;

    portENTER_CRITICAL(&iterate_kit_wake_word_lock);
    const uint32_t generation = iterate_kit_wake_word_generation;
    portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
    if (generation != previous_generation) {
      iterate_kit_ww_dsp_init(&iterate_kit_tcn_dsp);
      for (size_t i = 0; i < iterate_kit_tcn_active_count; ++i) {
        iterate_kit_tcn_reset(&iterate_kit_tcn_states[i]);
      }
      previous_generation = generation;
    }
    if (frame.generation != generation || !iterate_kit_wake_word_enabled()) {
      xSemaphoreGive(iterate_kit_tcn_model_mutex);
      continue;
    }
    if (esp_timer_get_time() - frame.captured_us > 80000) {
      portENTER_CRITICAL(&iterate_kit_wake_word_lock);
      ++iterate_kit_wake_word_overruns;
      ++iterate_kit_wake_word_generation;
      iterate_kit_wake_word_pending = false;
      iterate_kit_wake_word_pending_name[0] = '\0';
      iterate_kit_wake_word_pending_route[0] = '\0';
      portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
      xSemaphoreGive(iterate_kit_tcn_model_mutex);
      continue;
    }
    if (iterate_kit_wake_word_speaker_playing()) {
      xSemaphoreGive(iterate_kit_tcn_model_mutex);
      continue;
    }

    const int64_t started = esp_timer_get_time();
    iterate_kit_ww_dsp_step(&iterate_kit_tcn_dsp, frame.samples, features);
    const struct iterate_kit_ww_bundle_entry *hit = NULL;
    for (size_t i = 0; i < iterate_kit_tcn_active_count; ++i) {
      float fp = 0.0f, sp = 0.0f;
      if (iterate_kit_tcn_detect(
              &iterate_kit_tcn_entries[i].model, &iterate_kit_tcn_states[i], features,
              iterate_kit_tcn_entries[i].model.default_threshold,
              iterate_kit_tcn_entries[i].model.default_window_frames,
              &fp, &sp)) {
        if (hit == NULL) hit = &iterate_kit_tcn_entries[i];
      }
    }
    const uint32_t elapsed = (uint32_t)(esp_timer_get_time() - started);
    const bool speaker = iterate_kit_wake_word_speaker_playing();

    portENTER_CRITICAL(&iterate_kit_wake_word_lock);
    ++iterate_kit_wake_word_frames;
    if (elapsed > iterate_kit_wake_word_max_us) iterate_kit_wake_word_max_us = elapsed;
    const bool current = !speaker && iterate_kit_wake_word_enabled() &&
        generation == iterate_kit_wake_word_generation && !iterate_kit_wake_word_pending;
    if (current && hit != NULL) {
      iterate_kit_wake_word_pending = true;
      memcpy(iterate_kit_wake_word_pending_name, hit->name, sizeof(iterate_kit_wake_word_pending_name));
      memcpy(iterate_kit_wake_word_pending_route, hit->route_context, sizeof(iterate_kit_wake_word_pending_route));
    }
    portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
    xSemaphoreGive(iterate_kit_tcn_model_mutex);
  }
}

static void iterate_kit_tcn_log_active_models(void) {
  ESP_LOGI(iterate_kit_wake_word_tag,
      "custom INT8 TCN engine ready: %u model(s) from %s, hop=320 (20 ms), priority=5 core=1",
      (unsigned)iterate_kit_tcn_active_count,
      iterate_kit_tcn_from_partition ? "model-partition (IKWW1)" : "built-in defaults");
  for (size_t i = 0; i < iterate_kit_tcn_active_count; ++i) {
    ESP_LOGI(iterate_kit_wake_word_tag, "  active wake word[%u]: %s (th=%.3f, win=%u, route='%s')",
        (unsigned)i, iterate_kit_tcn_entries[i].name,
        (double)iterate_kit_tcn_entries[i].model.default_threshold,
        (unsigned)iterate_kit_tcn_entries[i].model.default_window_frames,
        iterate_kit_tcn_entries[i].route_context);
  }
}

bool iterate_kit_wake_word_start(const char *wake_word) {
  (void)wake_word;
  if (iterate_kit_wake_word_queue != NULL) return false;
  iterate_kit_tcn_model_mutex = xSemaphoreCreateMutex();
  if (iterate_kit_tcn_model_mutex == NULL) return false;

  if (!iterate_kit_tcn_try_load_partition()) {
    iterate_kit_tcn_load_builtins();
  }
  if (iterate_kit_tcn_active_count == 0U) return false;

  iterate_kit_ww_dsp_init(&iterate_kit_tcn_dsp);
  for (size_t i = 0; i < iterate_kit_tcn_active_count; ++i) {
    iterate_kit_tcn_reset(&iterate_kit_tcn_states[i]);
  }
  iterate_kit_wake_word_queue = xQueueCreate(3U, sizeof(struct iterate_kit_wake_word_frame));
  if (iterate_kit_wake_word_queue == NULL ||
      xTaskCreatePinnedToCore(iterate_kit_wake_word_task, "wake_word", 8192U,
          NULL, 5U, NULL, 1) != pdPASS) {
    if (iterate_kit_wake_word_queue != NULL) vQueueDelete(iterate_kit_wake_word_queue);
    iterate_kit_wake_word_queue = NULL;
    return false;
  }
  iterate_kit_tcn_log_active_models();
  return true;
}

bool iterate_kit_wake_word_install_bundle(const uint8_t *data, size_t length) {
  struct iterate_kit_ww_bundle_info info;
  if (!iterate_kit_ww_bundle_validate(data, length, &info)) {
    ESP_LOGE(iterate_kit_wake_word_tag, "rejected invalid IKWW1 bundle (%u bytes)", (unsigned)length);
    return false;
  }
  const esp_partition_t *part = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "model");
  if (part == NULL || info.total_bytes > part->size) {
    ESP_LOGE(iterate_kit_wake_word_tag, "model partition missing or too small for %u B bundle",
        (unsigned)info.total_bytes);
    return false;
  }
  if (iterate_kit_tcn_model_mutex == NULL ||
      xSemaphoreTake(iterate_kit_tcn_model_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
    return false;
  }

  /* Unmap before erasing/writing flash, then re-mmap and hot-reload live! */
  if (iterate_kit_tcn_mmap_ptr != NULL) {
    esp_partition_munmap(iterate_kit_tcn_mmap_handle);
    iterate_kit_tcn_mmap_ptr = NULL;
  }
  const size_t erase_len = (info.total_bytes + 4095U) & ~(size_t)4095U;
  esp_err_t err = esp_partition_erase_range(part, 0, erase_len);
  if (err == ESP_OK) {
    err = esp_partition_write(part, 0, data, info.total_bytes);
  }
  bool ok = (err == ESP_OK) && iterate_kit_tcn_try_load_partition();
  if (!ok) {
    ESP_LOGE(iterate_kit_wake_word_tag, "IKWW1 flash write/reload failed (%s); reverting to built-ins",
        esp_err_to_name(err));
    iterate_kit_tcn_load_builtins();
  }
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  ++iterate_kit_wake_word_generation;
  iterate_kit_wake_word_pending = false;
  iterate_kit_wake_word_pending_name[0] = '\0';
  iterate_kit_wake_word_pending_route[0] = '\0';
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);

  xSemaphoreGive(iterate_kit_tcn_model_mutex);
  if (ok) {
    ESP_LOGI(iterate_kit_wake_word_tag,
        "OTA wake-word bundle installed & hot-reloaded (%u models, %u B, crc=0x%08" PRIx32 ")",
        (unsigned)info.model_count, (unsigned)info.total_bytes, info.payload_crc32);
    iterate_kit_tcn_log_active_models();
  }
  return ok;
}

static struct {
  char url[512];
  bool has_sha256;
  uint8_t sha256[32];
  volatile bool in_flight;
} iterate_kit_ww_ota;

static void iterate_kit_ww_ota_task(void *unused) {
  (void)unused;
  uint8_t *buf = heap_caps_malloc(ITERATE_KIT_WW_OTA_MAX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (buf == NULL) {
    ESP_LOGE(iterate_kit_wake_word_tag, "OTA bundle PSRAM alloc failed");
    iterate_kit_ww_ota.in_flight = false;
    vTaskDelete(NULL);
    return;
  }
  const esp_http_client_config_t cfg = {
    .url = iterate_kit_ww_ota.url,
    .timeout_ms = 20000,
    .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  size_t total = 0U;
  bool ok = client != NULL && esp_http_client_open(client, 0) == ESP_OK;
  if (ok) {
    (void)esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    if (status < 200 || status >= 300) {
      ESP_LOGE(iterate_kit_wake_word_tag, "OTA bundle HTTP %d", status);
      ok = false;
    }
    while (ok) {
      if (total >= ITERATE_KIT_WW_OTA_MAX_BYTES) {
        ok = false;
        break;
      }
      const int n = esp_http_client_read(client, (char *)(buf + total),
          (int)(ITERATE_KIT_WW_OTA_MAX_BYTES - total));
      if (n < 0) {
        ok = false;
        break;
      }
      if (n == 0) break;
      total += (size_t)n;
    }
    (void)esp_http_client_close(client);
  }
  if (client != NULL) (void)esp_http_client_cleanup(client);

  if (ok && iterate_kit_ww_ota.has_sha256) {
    uint8_t digest[32];
    size_t dlen = 0U;
    psa_hash_operation_t sha = PSA_HASH_OPERATION_INIT;
    ok = psa_hash_setup(&sha, PSA_ALG_SHA_256) == PSA_SUCCESS &&
         psa_hash_update(&sha, buf, total) == PSA_SUCCESS &&
         psa_hash_finish(&sha, digest, sizeof(digest), &dlen) == PSA_SUCCESS &&
         memcmp(digest, iterate_kit_ww_ota.sha256, 32U) == 0;
    (void)psa_hash_abort(&sha);
    if (!ok) ESP_LOGE(iterate_kit_wake_word_tag, "OTA bundle SHA-256 mismatch");
  }
  if (ok) {
    (void)iterate_kit_wake_word_install_bundle(buf, total);
  }
  free(buf);
  iterate_kit_ww_ota.in_flight = false;
  vTaskDelete(NULL);
}

bool iterate_kit_wake_word_update_from_url(const char *url, const uint8_t *expected_sha256) {
  if (url == NULL || url[0] == '\0' || strlen(url) >= sizeof(iterate_kit_ww_ota.url) ||
      iterate_kit_ww_ota.in_flight) {
    return false;
  }
  iterate_kit_ww_ota.in_flight = true;
  snprintf(iterate_kit_ww_ota.url, sizeof(iterate_kit_ww_ota.url), "%s", url);
  iterate_kit_ww_ota.has_sha256 = expected_sha256 != NULL;
  if (expected_sha256 != NULL) {
    memcpy(iterate_kit_ww_ota.sha256, expected_sha256, 32U);
  }
  if (xTaskCreatePinnedToCore(iterate_kit_ww_ota_task, "ww-ota", 8192U, NULL, 3U, NULL, 0) != pdPASS) {
    iterate_kit_ww_ota.in_flight = false;
    return false;
  }
  return true;
}

bool iterate_kit_wake_word_take_detection(void) {
  const bool playing = iterate_kit_wake_word_speaker_playing();
  uint32_t detections = 0U;
  char name[ITERATE_KIT_WW_BUNDLE_NAME_SIZE] = {0};
  char route[ITERATE_KIT_WW_BUNDLE_ROUTE_SIZE] = {0};
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  const bool detected = iterate_kit_wake_word_pending && !playing && iterate_kit_wake_word_enabled();
  if (detected) {
    memcpy(name, iterate_kit_wake_word_pending_name, sizeof(name));
    memcpy(route, iterate_kit_wake_word_pending_route, sizeof(route));
    memcpy(iterate_kit_wake_word_last_name, name, sizeof(iterate_kit_wake_word_last_name));
    memcpy(iterate_kit_wake_word_last_route, route, sizeof(iterate_kit_wake_word_last_route));
    detections = ++iterate_kit_wake_word_detections;
    ++iterate_kit_wake_word_generation;
  }
  iterate_kit_wake_word_pending = false;
  iterate_kit_wake_word_pending_name[0] = '\0';
  iterate_kit_wake_word_pending_route[0] = '\0';
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
  if (detected) {
    ESP_LOGI(iterate_kit_wake_word_tag,
        "Wake word '%s' detected (route='%s', detections=%" PRIu32 ")",
        name[0] != '\0' ? name : "unknown", route, detections);
  }
  return detected;
}

const char *iterate_kit_wake_word_last_detected(void) {
  return iterate_kit_wake_word_last_name;
}

const char *iterate_kit_wake_word_last_route_context(void) {
  return iterate_kit_wake_word_last_route;
}

size_t iterate_kit_wake_word_health(char *out, size_t capacity) {
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  const struct iterate_kit_health_field fields[] = {
    {"wakeWordDetections", iterate_kit_wake_word_detections},
    {"wakeWordFrames", iterate_kit_wake_word_frames},
    {"wakeWordModel", (uint32_t)iterate_kit_tcn_active_count},
    {"wakeWordChunkSamples", ITERATE_KIT_WW_HOP_LEN},
    {"wakeWordMaxUs", iterate_kit_wake_word_max_us},
    {"wakeWordOverruns", iterate_kit_wake_word_overruns},
  };
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
  return iterate_kit_health_append_fields(out, capacity, fields, sizeof(fields) / sizeof(fields[0]));
}

#else /* CONFIG_ITERATE_KIT_WAKE_WORD_ENGINE_WAKENET */
#if !defined(CONFIG_MODEL_IN_FLASH) || !defined(CONFIG_SR_WN_WN9_JARVIS_TTS)
#error "board_wake_word requires flash model storage and CONFIG_SR_WN_WN9_JARVIS_TTS"
#endif
#include "esp_attr.h"
#include "esp_partition.h"
#include "esp_wn_models.h"
#include "model_path.h"
#ifdef CONFIG_ITERATE_KIT_WW_COEXIST_ITERATE
#include "wake_word_dsp.h"
#include "wake_word_tcn.h"
#include "model_iterate.h"
EXT_RAM_BSS_ATTR static struct iterate_kit_ww_dsp iterate_kit_coexist_dsp;
EXT_RAM_BSS_ATTR static struct iterate_kit_tcn_state iterate_kit_coexist_state;
#endif

static const char iterate_kit_wake_word_model_name[] = "wn9_jarvis_tts";

/** A bounded capture copy with the history generation it belongs to. */
struct iterate_kit_wake_word_frame {
  int16_t samples[320];
  size_t count;
  uint32_t generation;
  int64_t captured_us;
};

static const char iterate_kit_wake_word_tag[] = "wake_word";
static QueueHandle_t iterate_kit_wake_word_queue;
static const esp_wn_iface_t *iterate_kit_wake_word_iface;
static model_iface_data_t *iterate_kit_wake_word_model;
static srmodel_list_t *iterate_kit_wake_word_models;
static struct iterate_kit_wake_word_buffer iterate_kit_wake_word_buffer;
static atomic_bool iterate_kit_wake_word_enabled_flag;
static atomic_bool iterate_kit_wake_word_recreating;
static portMUX_TYPE iterate_kit_wake_word_lock = portMUX_INITIALIZER_UNLOCKED;
/* The lock owns cross-task history/counters; only the worker touches WakeNet. */
static uint32_t iterate_kit_wake_word_generation;
static bool iterate_kit_wake_word_pending;
static uint32_t iterate_kit_wake_word_detections;
static uint32_t iterate_kit_wake_word_frames;
static uint32_t iterate_kit_wake_word_max_us;
static uint32_t iterate_kit_wake_word_overruns;
/* This worker alone owns WakeNet model lifetime and inference history. */
static bool iterate_kit_wake_word_inference_has_run;

static bool iterate_kit_wake_word_partition_read(
    void *context, size_t offset, void *destination, size_t length) {
  return esp_partition_read(context, offset, destination, length) == ESP_OK;
}

/** Local chimes are not included in the codec's answer-only speaker window.
 * Hold for 100 ms after the last local slice, covering the 60 ms TX ring.
 * The lock owns the hold timestamp shared by capture, worker and app tasks.
 */
static bool iterate_kit_wake_word_speaker_playing(void) {
  const bool sound = iterate_kit_i2s_codec_sound_active();
  const int64_t now = esp_timer_get_time();
  static int64_t sound_until_us;
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  if (sound) sound_until_us = now + 100000;
  const bool holding = now < sound_until_us;
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
  return holding || iterate_kit_i2s_codec_speaker_is_playing();
}

bool iterate_kit_wake_word_enabled(void) {
  return atomic_load_explicit(&iterate_kit_wake_word_enabled_flag, memory_order_acquire);
}

void iterate_kit_wake_word_set_enabled(bool enabled) {
  if (iterate_kit_wake_word_queue == NULL) return;
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  if (enabled && iterate_kit_wake_word_model == NULL) enabled = false;
  if (iterate_kit_wake_word_enabled() != enabled) {
    ++iterate_kit_wake_word_generation;
    iterate_kit_wake_word_pending = false;
    atomic_store_explicit(&iterate_kit_wake_word_enabled_flag, enabled, memory_order_release);
  }
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
}

void iterate_kit_wake_word_feed(const int16_t *samples, size_t count) {
  if (atomic_load_explicit(&iterate_kit_wake_word_recreating, memory_order_acquire)) return;
  const bool playing = iterate_kit_wake_word_speaker_playing();
  struct iterate_kit_wake_word_frame frame;
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  if (playing || samples == NULL || count == 0U || count > 320U) {
    ++iterate_kit_wake_word_generation;
    iterate_kit_wake_word_pending = false;
    portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
    return;
  }
  frame.generation = iterate_kit_wake_word_generation;
  const bool enabled = iterate_kit_wake_word_enabled();
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
  if (!enabled) return;
  memcpy(frame.samples, samples, count * sizeof(*samples));
  frame.count = count;
  frame.captured_us = esp_timer_get_time();
  if (xQueueSend(iterate_kit_wake_word_queue, &frame, 0) != pdTRUE) {
    portENTER_CRITICAL(&iterate_kit_wake_word_lock);
    ++iterate_kit_wake_word_overruns;
    ++iterate_kit_wake_word_generation;
    iterate_kit_wake_word_pending = false;
    portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
  }
}

/** Check the generation before AND after inference; a concurrent call start
 * or speaker edge must never publish a tap from obsolete model history.
 */
static bool iterate_kit_wake_word_detect(void *context, int16_t *samples) {
  const uint32_t generation = *(const uint32_t *)context;
  const bool playing = iterate_kit_wake_word_speaker_playing();
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  const bool allowed = !playing && iterate_kit_wake_word_enabled() &&
      generation == iterate_kit_wake_word_generation && !iterate_kit_wake_word_pending;
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
  if (!allowed) return false;
  const int64_t started = esp_timer_get_time();
  const wakenet_state_t detected = iterate_kit_wake_word_iface->detect(iterate_kit_wake_word_model, samples);
  iterate_kit_wake_word_inference_has_run = true;
  const uint32_t elapsed = (uint32_t)(esp_timer_get_time() - started);
  const bool speaker = iterate_kit_wake_word_speaker_playing();
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  ++iterate_kit_wake_word_frames;
  if (elapsed > iterate_kit_wake_word_max_us) iterate_kit_wake_word_max_us = elapsed;
  const bool current = !speaker && iterate_kit_wake_word_enabled() &&
      generation == iterate_kit_wake_word_generation;
  if (current && detected > 0) iterate_kit_wake_word_pending = true;
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
  return current && detected <= 0;
}

/** WakeNet's packaged clean() dereferences invalid internal queue state after
 * inference. A generation boundary therefore gets a fresh model, never clean.
 * This runs only on the worker, which is WakeNet's sole caller.
 */
static bool iterate_kit_wake_word_recreate_model(void) {
  model_iface_data_t *old = iterate_kit_wake_word_model;
  if (old != NULL) iterate_kit_wake_word_iface->destroy(old);
  model_iface_data_t *replacement = iterate_kit_wake_word_iface->create(
      iterate_kit_wake_word_model_name, DET_MODE_90);
  const bool valid = replacement != NULL &&
      iterate_kit_wake_word_iface->get_samp_chunksize(replacement) ==
          (int)iterate_kit_wake_word_buffer.capacity &&
      iterate_kit_wake_word_iface->get_samp_rate(replacement) == 16000 &&
      iterate_kit_wake_word_iface->get_channel_num(replacement) == 1;
  if (!valid && replacement != NULL) iterate_kit_wake_word_iface->destroy(replacement);
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  iterate_kit_wake_word_model = valid ? replacement : NULL;
  if (!valid) {
    iterate_kit_wake_word_pending = false;
    atomic_store_explicit(&iterate_kit_wake_word_enabled_flag, false, memory_order_release);
  }
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
  if (!valid) {
    ESP_LOGE(iterate_kit_wake_word_tag,
        "Jarvis reinitialization failed; wake word parked (wakeWordModel=0)");
  }
  return valid;
}

/** Own model history off priority-19 capture. Queue gaps and pause transitions
 * discard the partial chunk and replace the model before accepting new PCM.
 */
static void iterate_kit_wake_word_task(void *context) {
  (void)context;
  uint32_t previous_generation = UINT32_MAX;
  struct iterate_kit_wake_word_frame frame;
  for (;;) {
    if (xQueueReceive(iterate_kit_wake_word_queue, &frame, portMAX_DELAY) != pdTRUE) continue;
    portENTER_CRITICAL(&iterate_kit_wake_word_lock);
    const uint32_t generation = iterate_kit_wake_word_generation;
    portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
    if (generation != previous_generation) {
      iterate_kit_wake_word_buffer.used = 0U;
#ifdef CONFIG_ITERATE_KIT_WW_COEXIST_ITERATE
      iterate_kit_ww_dsp_init(&iterate_kit_coexist_dsp);
      iterate_kit_tcn_reset(&iterate_kit_coexist_state);
#endif
      if (iterate_kit_wake_word_inference_has_run) {
        atomic_store_explicit(&iterate_kit_wake_word_recreating, true, memory_order_release);
        const bool ok = iterate_kit_wake_word_recreate_model();
        (void)xQueueReset(iterate_kit_wake_word_queue);
        portENTER_CRITICAL(&iterate_kit_wake_word_lock);
        previous_generation = iterate_kit_wake_word_generation;
        atomic_store_explicit(&iterate_kit_wake_word_recreating, false, memory_order_release);
        portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
        iterate_kit_wake_word_inference_has_run = false;
        (void)ok;
        /* Discard the pre-recreate frame so model reinitialization never
         * triggers a spurious latency overrun on resume. */
        continue;
      }
      previous_generation = generation;
      iterate_kit_wake_word_inference_has_run = false;
    }
    if (frame.generation != generation || !iterate_kit_wake_word_enabled()) continue;
    if (esp_timer_get_time() - frame.captured_us > 80000) {
      portENTER_CRITICAL(&iterate_kit_wake_word_lock);
      ++iterate_kit_wake_word_overruns;
      ++iterate_kit_wake_word_generation;
      iterate_kit_wake_word_pending = false;
      portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
      continue;
    }
#ifdef CONFIG_ITERATE_KIT_WW_COEXIST_ITERATE
    if (frame.count == ITERATE_KIT_WW_HOP_LEN && !iterate_kit_wake_word_speaker_playing()) {
      float tcn_features[ITERATE_KIT_WW_N_MELS];
      float tcn_fp = 0.0f, tcn_sp = 0.0f;
      iterate_kit_ww_dsp_step(&iterate_kit_coexist_dsp, frame.samples, tcn_features);
      if (iterate_kit_tcn_detect(
              &iterate_kit_ww_iterate_model,
              &iterate_kit_coexist_state,
              tcn_features,
              iterate_kit_ww_iterate_model.default_threshold,
              iterate_kit_ww_iterate_model.default_window_frames,
              &tcn_fp,
              &tcn_sp)) {
        const bool speaker = iterate_kit_wake_word_speaker_playing();
        bool fired = false;
        portENTER_CRITICAL(&iterate_kit_wake_word_lock);
        if (!speaker &&
            iterate_kit_wake_word_enabled() &&
            generation == iterate_kit_wake_word_generation &&
            !iterate_kit_wake_word_pending) {
          iterate_kit_wake_word_pending = true;
          ++iterate_kit_wake_word_detections;
          ++iterate_kit_wake_word_generation;
          fired = true;
        }
        portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
        iterate_kit_tcn_reset(&iterate_kit_coexist_state);
        if (fired) {
          ESP_LOGI(
              iterate_kit_wake_word_tag,
              "wake word detected (iterate, prob=%.3f smoothed=%.3f)",
              (double)tcn_fp,
              (double)tcn_sp);
          continue;
        }
      }
    }
#endif
    (void)iterate_kit_wake_word_buffer_feed(&iterate_kit_wake_word_buffer,
        frame.samples, frame.count, iterate_kit_wake_word_detect, &frame.generation);
  }
}

bool iterate_kit_wake_word_start(const char *wake_word) {
  if (wake_word == NULL || strcmp(wake_word, "jarvis") != 0 ||
      iterate_kit_wake_word_queue != NULL) return false;
  const char *name = iterate_kit_wake_word_model_name;
  const esp_partition_t *partition = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "model");
  if (partition == NULL || !iterate_kit_wake_word_model_partition_valid(
          partition->size, iterate_kit_wake_word_partition_read,
          (void *)partition, name)) {
    ESP_LOGE(iterate_kit_wake_word_tag, "Jarvis model partition is absent or malformed");
    goto failed;
  }
  iterate_kit_wake_word_models = esp_srmodel_init("model");
  if (iterate_kit_wake_word_models == NULL) goto failed;
  bool found = false;
  for (int i = 0; i < iterate_kit_wake_word_models->num; ++i) {
    if (strcmp(iterate_kit_wake_word_models->model_name[i], name) == 0) found = true;
  }
  if (!found) goto failed;
  iterate_kit_wake_word_iface = esp_wn_handle_from_name(name);
  if (iterate_kit_wake_word_iface == NULL) goto failed;
  iterate_kit_wake_word_model = iterate_kit_wake_word_iface->create(name, DET_MODE_90);
  if (iterate_kit_wake_word_model == NULL) goto failed;
  const int chunk = iterate_kit_wake_word_iface->get_samp_chunksize(iterate_kit_wake_word_model);
  if (chunk <= 0 || chunk > 16000 ||
      iterate_kit_wake_word_iface->get_samp_rate(iterate_kit_wake_word_model) != 16000 ||
      iterate_kit_wake_word_iface->get_channel_num(iterate_kit_wake_word_model) != 1) goto failed;
  iterate_kit_wake_word_buffer.capacity = (size_t)chunk;
  iterate_kit_wake_word_buffer.samples = calloc((size_t)chunk, sizeof(int16_t));
  if (iterate_kit_wake_word_buffer.samples == NULL) goto failed;
#ifdef CONFIG_ITERATE_KIT_WW_COEXIST_ITERATE
  iterate_kit_ww_dsp_init(&iterate_kit_coexist_dsp);
  iterate_kit_tcn_reset(&iterate_kit_coexist_state);
  ESP_LOGI(
      iterate_kit_wake_word_tag,
      "coexist custom INT8 TCN wake word 'iterate' active alongside Jarvis (thr=%.2f win=%u)",
      (double)iterate_kit_ww_iterate_model.default_threshold,
      (unsigned)iterate_kit_ww_iterate_model.default_window_frames);
#endif
  iterate_kit_wake_word_queue = xQueueCreate(3U, sizeof(struct iterate_kit_wake_word_frame));
  if (iterate_kit_wake_word_queue == NULL ||
      xTaskCreatePinnedToCore(iterate_kit_wake_word_task, "wake_word", 8192U,
          NULL, 5U, NULL, 1) != pdPASS) goto failed;
  const float threshold = iterate_kit_wake_word_iface->get_det_threshold != NULL
      ? iterate_kit_wake_word_iface->get_det_threshold(iterate_kit_wake_word_model, 1)
      : 0.0f;
  ESP_LOGI(iterate_kit_wake_word_tag,
      "%s: chunk=%d (%d us), threshold=%.3f, priority=5 core=1; measure wakeWordMaxUs/wakeWordOverruns",
      name, chunk, chunk * 1000 / 16, (double)threshold);
  return true;
failed:
  ESP_LOGE(iterate_kit_wake_word_tag, "Jarvis initialization failed: check model partition and heap");
  if (iterate_kit_wake_word_queue != NULL) vQueueDelete(iterate_kit_wake_word_queue);
  iterate_kit_wake_word_queue = NULL;
  free(iterate_kit_wake_word_buffer.samples);
  iterate_kit_wake_word_buffer = (struct iterate_kit_wake_word_buffer){0};
  if (iterate_kit_wake_word_model != NULL) iterate_kit_wake_word_iface->destroy(iterate_kit_wake_word_model);
  iterate_kit_wake_word_model = NULL;
  if (iterate_kit_wake_word_models != NULL) esp_srmodel_deinit(iterate_kit_wake_word_models);
  iterate_kit_wake_word_models = NULL;
  return false;
}

bool iterate_kit_wake_word_take_detection(void) {
  const bool playing = iterate_kit_wake_word_speaker_playing();
  uint32_t detections = 0U;
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  const bool detected = iterate_kit_wake_word_pending && !playing && iterate_kit_wake_word_enabled();
  iterate_kit_wake_word_pending = false;
  if (detected) {
    detections = ++iterate_kit_wake_word_detections;
    ++iterate_kit_wake_word_generation;
  }
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
  if (detected) {
    ESP_LOGI(iterate_kit_wake_word_tag,
        "Jarvis detected (detections=%" PRIu32 ")", detections);
  }
  return detected;
}

const char *iterate_kit_wake_word_last_detected(void) {
  return "jarvis";
}

const char *iterate_kit_wake_word_last_route_context(void) {
  return "";
}

bool iterate_kit_wake_word_install_bundle(const uint8_t *data, size_t length) {
  (void)data;
  (void)length;
  return false;
}

bool iterate_kit_wake_word_update_from_url(const char *url, const uint8_t *expected_sha256) {
  (void)url;
  (void)expected_sha256;
  return false;
}

size_t iterate_kit_wake_word_health(char *out, size_t capacity) {
  portENTER_CRITICAL(&iterate_kit_wake_word_lock);
  const struct iterate_kit_health_field fields[] = {
    {"wakeWordDetections", iterate_kit_wake_word_detections},
    {"wakeWordFrames", iterate_kit_wake_word_frames},
    {"wakeWordModel", iterate_kit_wake_word_model != NULL ? 1U : 0U},
    {"wakeWordChunkSamples", iterate_kit_wake_word_buffer.capacity},
    {"wakeWordMaxUs", iterate_kit_wake_word_max_us},
    {"wakeWordOverruns", iterate_kit_wake_word_overruns},
  };
  portEXIT_CRITICAL(&iterate_kit_wake_word_lock);
  return iterate_kit_health_append_fields(out, capacity, fields, sizeof(fields) / sizeof(fields[0]));
}
#endif /* CONFIG_ITERATE_KIT_WAKE_WORD_ENGINE_CUSTOM_TCN */
#endif
