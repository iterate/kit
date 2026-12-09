#include "iterate/kit/platforms/webrtc_media.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_audio_types.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_peer.h"
#include "esp_peer_default.h"
#include "decoder/impl/esp_opus_dec.h"
#include "encoder/impl/esp_opus_enc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "kit-webrtc";

/* Override espressif__esp_peer's broken weak media_lib_mutex_unlock(), which
 * created a recursive mutex and locked with xSemaphoreTakeRecursive() but
 * unlocked with non-recursive xSemaphoreGive(). */
int media_lib_mutex_unlock(void *mutex) {
  if (mutex == NULL) return -1;
  (void)xSemaphoreGiveRecursive((QueueHandle_t)mutex);
  return 0;
}

enum {
  WEBRTC_DEFAULT_SAMPLE_RATE = 16000,
  WEBRTC_DEFAULT_OPUS_BITRATE = 24000,
  WEBRTC_OPUS_FRAME_MS = 20,
  WEBRTC_ENC_OUT_BUF_SIZE = 1024,
  /* 60 ms at 16 kHz mono 16-bit = 1920 bytes; 4096 gives comfortable headroom. */
  WEBRTC_DEC_OUT_BUF_SIZE = 4096,
  WEBRTC_TASK_STACK_SIZE = 28672,
  /* Above wake_word (5) and app loop (1), below I2S hardware (16/17) and Wi-Fi/lwIP (18/23). */
  WEBRTC_TASK_PRIORITY = 8,
  WEBRTC_MAX_ICE_SERVERS = 8,
  /* Keep TX queue shallow (160 ms) so queuedPcmMs reflects true uplink lag and
   * bursts never trip the server's 120 ms INPUT_TRIM_HIGH ring trim. */
  WEBRTC_TX_PCM_QUEUE_DEPTH = 8,
  WEBRTC_TX_PCM_MAX_PER_TICK = 2,
  WEBRTC_TX_PCM_FRAME_BYTES = 640,
};

struct iterate_kit_webrtc_session {
  iterate_kit_webrtc_callbacks_t cb;
  esp_peer_handle_t peer;
  esp_peer_ice_server_cfg_t ice_servers[WEBRTC_MAX_ICE_SERVERS];
  char *ice_strings[WEBRTC_MAX_ICE_SERVERS * 3];
  size_t ice_string_count;

  void *opus_enc;
  void *opus_dec;
  uint8_t *enc_out_buf;
  uint8_t *dec_out_buf;
  QueueHandle_t tx_pcm_queue;
  uint32_t sample_rate_hz;
  uint32_t tx_pts_ms;

  SemaphoreHandle_t lock;
  TaskHandle_t task;
  atomic_bool running;
  atomic_bool task_done;
  atomic_int state;
  atomic_uint_fast32_t opus_tx_frames;
  atomic_uint_fast32_t opus_rx_frames;
  atomic_uint_fast32_t opus_tx_errors;
  atomic_uint_fast32_t opus_rx_errors;
  bool awaiting_renegotiation_answer;
};

static char *dup_psram_str(const char *src) {
  if (!src) return NULL;
  size_t len = strlen(src) + 1;
  char *dst = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!dst) dst = malloc(len);
  if (dst) memcpy(dst, src, len);
  return dst;
}

static void set_state(iterate_kit_webrtc_session_t *s, iterate_kit_webrtc_state_t next) {
  int prev = atomic_exchange(&s->state, (int)next);
  if (prev != (int)next && s->cb.on_state) {
    s->cb.on_state(s->cb.context, next);
  }
}

/* Strip any `a=candidate:... tcp ...` lines (matching CallDurableObject's udpOnly(sdp))
 * and extract the first audio m-line's `a=mid:` value. */
static char *filter_sdp_udp_and_extract_mid(
    const char *sdp,
    size_t sdp_len,
    char *mid_out,
    size_t mid_cap) {
  if (mid_out && mid_cap > 0) {
    snprintf(mid_out, mid_cap, "0");
  }
  char *out = heap_caps_malloc(sdp_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!out) out = malloc(sdp_len + 1);
  if (!out) return NULL;

  bool in_audio = false;
  bool found_mid = false;
  size_t w = 0;
  const char *p = sdp;
  const char *end = sdp + sdp_len;

  while (p < end) {
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    const char *line_end = nl ? nl + 1 : end;
    size_t line_len = (size_t)(line_end - p);

    /* Trim trailing \r\n for inspection. */
    size_t trimmed = line_len;
    while (trimmed > 0 && (p[trimmed - 1] == '\r' || p[trimmed - 1] == '\n')) {
      trimmed--;
    }

    if (trimmed >= 2 && p[0] == 'm' && p[1] == '=') {
      in_audio = (trimmed >= 7 && memcmp(p, "m=audio", 7) == 0);
    } else if (in_audio && !found_mid && trimmed > 6 && memcmp(p, "a=mid:", 6) == 0) {
      size_t mlen = trimmed - 6;
      if (mid_out && mid_cap > 1) {
        if (mlen >= mid_cap) mlen = mid_cap - 1;
        memcpy(mid_out, p + 6, mlen);
        mid_out[mlen] = '\0';
      }
      found_mid = true;
    }

    bool drop_tcp = false;
    if (trimmed > 12 && memcmp(p, "a=candidate:", 12) == 0) {
      /* Candidate format: a=candidate:<foundation> <component> <protocol> ... */
      const char *q = p + 12;
      const char *tend = p + trimmed;
      int spaces = 0;
      while (q < tend && spaces < 2) {
        if (*q == ' ') spaces++;
        q++;
      }
      if (spaces == 2 && (size_t)(tend - q) >= 3) {
        if ((q[0] == 't' || q[0] == 'T') &&
            (q[1] == 'c' || q[1] == 'C') &&
            (q[2] == 'p' || q[2] == 'P') &&
            (q + 3 == tend || q[3] == ' ')) {
          drop_tcp = true;
        }
      }
    }

    if (!drop_tcp) {
      memcpy(out + w, p, line_len);
      w += line_len;
    }
    p = line_end;
  }
  out[w] = '\0';
  return out;
}

static int on_peer_state(esp_peer_state_t state, void *ctx) {
  iterate_kit_webrtc_session_t *s = (iterate_kit_webrtc_session_t *)ctx;
  ESP_LOGI(TAG, "%s esp_peer state -> %d", s->opus_enc ? "pub" : "sub", (int)state);
  switch (state) {
    case ESP_PEER_STATE_PAIRING:
      set_state(s, ITERATE_KIT_WEBRTC_STATE_CONNECTING);
      break;
    case ESP_PEER_STATE_PAIRED:
    case ESP_PEER_STATE_CONNECTING:
      set_state(s, ITERATE_KIT_WEBRTC_STATE_CONNECTING);
      break;
    case ESP_PEER_STATE_CONNECTED:
      set_state(s, ITERATE_KIT_WEBRTC_STATE_CONNECTED);
      break;
    case ESP_PEER_STATE_DISCONNECTED:
      set_state(s, ITERATE_KIT_WEBRTC_STATE_FAILED);
      break;
    case ESP_PEER_STATE_CLOSED:
      set_state(s, ITERATE_KIT_WEBRTC_STATE_CLOSED);
      break;
    case ESP_PEER_STATE_CONNECT_FAILED:
      set_state(s, ITERATE_KIT_WEBRTC_STATE_FAILED);
      break;
    default:
      break;
  }
  return 0;
}

static int on_peer_msg(esp_peer_msg_t *msg, void *ctx) {
  iterate_kit_webrtc_session_t *s = (iterate_kit_webrtc_session_t *)ctx;
  if (!msg || !msg->data || msg->size <= 0) return 0;

  if (msg->type == ESP_PEER_MSG_TYPE_SDP) {
    char mid[32];
    char *filtered = filter_sdp_udp_and_extract_mid(
        (const char *)msg->data, (size_t)msg->size, mid, sizeof(mid));
    if (!filtered) {
      ESP_LOGE(TAG, "OOM filtering local SDP");
      return -1;
    }
    bool is_offer = !s->awaiting_renegotiation_answer;
    s->awaiting_renegotiation_answer = false;
    ESP_LOGI(TAG, "local SDP ready (%s, mid=%s, %u bytes)",
             is_offer ? "offer" : "answer", mid, (unsigned)strlen(filtered));
    if (s->cb.on_local_sdp) {
      s->cb.on_local_sdp(s->cb.context, filtered, mid, is_offer);
    }
    free(filtered);
  }
  return 0;
}

static int on_peer_audio_info(esp_peer_audio_stream_info_t *info, void *ctx) {
  (void)ctx;
  if (info) {
    ESP_LOGI(TAG, "remote audio info: codec=%d rate=%lu ch=%u",
             (int)info->codec, (unsigned long)info->sample_rate, (unsigned)info->channel);
  }
  return 0;
}

static int on_peer_audio_data(esp_peer_audio_frame_t *frame, void *ctx) {
  iterate_kit_webrtc_session_t *s = (iterate_kit_webrtc_session_t *)ctx;
  if (!s || !s->opus_dec || !s->dec_out_buf || !frame || !frame->data || frame->size <= 0) {
    return 0;
  }

  esp_audio_dec_in_raw_t raw = {
      .buffer = frame->data,
      .len = (uint32_t)frame->size,
      .consumed = 0,
      .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
  };
  esp_audio_dec_out_frame_t out = {
      .buffer = s->dec_out_buf,
      .len = WEBRTC_DEC_OUT_BUF_SIZE,
      .needed_size = 0,
      .decoded_size = 0,
  };
  esp_audio_dec_info_t dec_info = {0};

  esp_audio_err_t err = esp_opus_dec_decode(s->opus_dec, &raw, &out, &dec_info);
  if (err != ESP_AUDIO_ERR_OK) {
    atomic_fetch_add(&s->opus_rx_errors, 1U);
    ESP_LOGW(TAG, "opus decode failed: %d (in=%d)", (int)err, frame->size);
    return 0;
  }
  if (out.decoded_size >= 2 && s->cb.on_remote_pcm) {
    atomic_fetch_add(&s->opus_rx_frames, 1U);
    s->cb.on_remote_pcm(
        s->cb.context,
        (const int16_t *)out.buffer,
        out.decoded_size / sizeof(int16_t));
  }
  return 0;
}

static void webrtc_loop_task(void *arg) {
  iterate_kit_webrtc_session_t *s = (iterate_kit_webrtc_session_t *)arg;
  int16_t pcm_buf[WEBRTC_TX_PCM_FRAME_BYTES / sizeof(int16_t)];
  while (atomic_load(&s->running)) {
    esp_peer_main_loop(s->peer);
    int sent_this_tick = 0;
    if (s->tx_pcm_queue && s->opus_enc &&
        (iterate_kit_webrtc_state_t)atomic_load(&s->state) == ITERATE_KIT_WEBRTC_STATE_CONNECTED) {
      while (sent_this_tick < WEBRTC_TX_PCM_MAX_PER_TICK &&
             xQueueReceive(s->tx_pcm_queue, pcm_buf, 0) == pdTRUE) {
        ++sent_this_tick;
        esp_audio_enc_in_frame_t in = {
            .buffer = (uint8_t *)pcm_buf,
            .len = WEBRTC_TX_PCM_FRAME_BYTES,
        };
        esp_audio_enc_out_frame_t out = {
            .buffer = s->enc_out_buf,
            .len = WEBRTC_ENC_OUT_BUF_SIZE,
            .encoded_bytes = 0,
            .pts = 0,
        };
        if (esp_opus_enc_process(s->opus_enc, &in, &out) == ESP_AUDIO_ERR_OK &&
            out.encoded_bytes > 0) {
          esp_peer_audio_frame_t frame = {
              .pts = s->tx_pts_ms,
              .data = out.buffer,
              .size = (int)out.encoded_bytes,
          };
          s->tx_pts_ms += WEBRTC_OPUS_FRAME_MS;
          if (esp_peer_send_audio(s->peer, &frame) == ESP_PEER_ERR_NONE) {
            atomic_fetch_add(&s->opus_tx_frames, 1U);
          } else {
            atomic_fetch_add(&s->opus_tx_errors, 1U);
          }
        } else {
          atomic_fetch_add(&s->opus_tx_errors, 1U);
        }
      }
    }
    if (sent_this_tick == 0) {
      vTaskDelay(1);
    }
  }
  atomic_store(&s->task_done, true);
  vTaskDeleteWithCaps(NULL);
}

iterate_kit_webrtc_session_t *iterate_kit_webrtc_open(
    const iterate_kit_webrtc_config_t *config,
    const iterate_kit_webrtc_callbacks_t *callbacks) {
  if (!config || !callbacks) return NULL;

  iterate_kit_webrtc_session_t *s = heap_caps_calloc(
      1, sizeof(*s), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s) return NULL;

  s->cb = *callbacks;
  s->sample_rate_hz = config->sample_rate_hz ? config->sample_rate_hz : WEBRTC_DEFAULT_SAMPLE_RATE;
  uint32_t bitrate = config->opus_bitrate ? config->opus_bitrate : WEBRTC_DEFAULT_OPUS_BITRATE;
  atomic_init(&s->running, false);
  atomic_init(&s->task_done, true);
  atomic_init(&s->state, (int)ITERATE_KIT_WEBRTC_STATE_IDLE);

  s->lock = xSemaphoreCreateMutex();
  s->enc_out_buf = heap_caps_malloc(WEBRTC_ENC_OUT_BUF_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!s->enc_out_buf) {
    s->enc_out_buf = heap_caps_malloc(WEBRTC_ENC_OUT_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  s->dec_out_buf = heap_caps_malloc(WEBRTC_DEC_OUT_BUF_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!s->dec_out_buf) {
    s->dec_out_buf = heap_caps_malloc(WEBRTC_DEC_OUT_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  if (config->direction != ITERATE_KIT_WEBRTC_DIR_RECV_ONLY) {
    s->tx_pcm_queue = xQueueCreateWithCaps(
        WEBRTC_TX_PCM_QUEUE_DEPTH, WEBRTC_TX_PCM_FRAME_BYTES, MALLOC_CAP_SPIRAM);
  }
  if (!s->lock || !s->enc_out_buf || !s->dec_out_buf ||
      (config->direction != ITERATE_KIT_WEBRTC_DIR_RECV_ONLY && !s->tx_pcm_queue)) {
    iterate_kit_webrtc_close(s);
    return NULL;
  }

  /* Open Opus CBR encoder only when sending audio. */
  if (config->direction != ITERATE_KIT_WEBRTC_DIR_RECV_ONLY) {
    esp_opus_enc_config_t enc_cfg = {
        .sample_rate = (int)s->sample_rate_hz,
        .channel = ESP_AUDIO_MONO,
        .bits_per_sample = ESP_AUDIO_BIT16,
        .bitrate = (int)bitrate,
        .frame_duration = ESP_OPUS_ENC_FRAME_DURATION_20_MS,
        /* VOIP (SILK WB) encodes 16 kHz natively without CELT's 16->48 kHz resampler. */
        .application_mode = ESP_OPUS_ENC_APPLICATION_VOIP,
        .complexity = 0,
        .enable_fec = false,
        .enable_dtx = false,
        .enable_vbr = false,
    };
    if (esp_opus_enc_open(&enc_cfg, sizeof(enc_cfg), &s->opus_enc) != ESP_AUDIO_ERR_OK) {
      ESP_LOGE(TAG, "esp_opus_enc_open failed");
      iterate_kit_webrtc_close(s);
      return NULL;
    }
  }

  /* Open Opus decoder with PLC only when receiving audio. */
  if (config->direction != ITERATE_KIT_WEBRTC_DIR_SEND_ONLY) {
    esp_opus_dec_cfg_t dec_cfg = {
        .sample_rate = s->sample_rate_hz,
        .channel = ESP_AUDIO_MONO,
        .frame_duration = ESP_OPUS_DEC_FRAME_DURATION_INVALID,
        .self_delimited = false,
        .enable_plc = true,
    };
    if (esp_opus_dec_open(&dec_cfg, sizeof(dec_cfg), &s->opus_dec) != ESP_AUDIO_ERR_OK) {
      ESP_LOGE(TAG, "esp_opus_dec_open failed");
      iterate_kit_webrtc_close(s);
      return NULL;
    }
  }

  /* Copy ICE server strings so caller can free them immediately. */
  size_t ice_count = config->ice_server_count;
  if (ice_count > WEBRTC_MAX_ICE_SERVERS) ice_count = WEBRTC_MAX_ICE_SERVERS;
  for (size_t i = 0; i < ice_count; i++) {
    char *u = dup_psram_str(config->ice_servers[i].url);
    char *user = dup_psram_str(config->ice_servers[i].username);
    char *cred = dup_psram_str(config->ice_servers[i].credential);
    if (u) s->ice_strings[s->ice_string_count++] = u;
    if (user) s->ice_strings[s->ice_string_count++] = user;
    if (cred) s->ice_strings[s->ice_string_count++] = cred;
    s->ice_servers[i].stun_url = u;
    s->ice_servers[i].user = user;
    s->ice_servers[i].psw = cred;
  }

  esp_peer_default_cfg_t default_cfg = {
      /* Keep select() timeout minimal on SEND_ONLY peers so Opus TX never stalls. */
      .agent_recv_timeout = config->direction == ITERATE_KIT_WEBRTC_DIR_SEND_ONLY ? 1 : 5,
      .rtp_cfg = {
          .audio_recv_jitter = {
              .cache_timeout = 40,
              .resend_delay = 15,
              .cache_size = 32 * 1024,
          },
          .send_pool_size = 32 * 1024,
          .send_queue_num = 64,
          .max_resend_count = 3,
      },
      .ipv6_support = false,
      .tcp_support = false,
      .max_candidates = 8,
      .alive_binding_retries = 5,
      /* Cloudflare Realtime SFU is ICE-Lite: setting ice_use_lite_mode lets
       * answerer (RECV_ONLY / CONTROLLED) sessions act as ICE Controlling and
       * nominate the selected pair against an ICE-Lite server. */
      .ice_use_lite_mode = true,
  };

  esp_peer_media_dir_t peer_dir = ESP_PEER_MEDIA_DIR_SEND_RECV;
  esp_peer_role_t peer_role = ESP_PEER_ROLE_CONTROLLING;
  if (config->direction == ITERATE_KIT_WEBRTC_DIR_SEND_ONLY) {
    peer_dir = ESP_PEER_MEDIA_DIR_SEND_ONLY;
    peer_role = ESP_PEER_ROLE_CONTROLLING;
  } else if (config->direction == ITERATE_KIT_WEBRTC_DIR_RECV_ONLY) {
    peer_dir = ESP_PEER_MEDIA_DIR_RECV_ONLY;
    peer_role = ESP_PEER_ROLE_CONTROLLED;
    s->awaiting_renegotiation_answer = true;
  }

  esp_peer_cfg_t peer_cfg = {
      .server_lists = ice_count ? s->ice_servers : NULL,
      .server_num = (uint8_t)ice_count,
      .ice_trans_policy = config->force_relay
          ? ESP_PEER_ICE_TRANS_POLICY_RELAY
          : ESP_PEER_ICE_TRANS_POLICY_ALL,
      .audio_dir = peer_dir,
      .video_dir = ESP_PEER_MEDIA_DIR_NONE,
      .audio_info = {
          .codec = ESP_PEER_AUDIO_CODEC_OPUS,
          .sample_rate = s->sample_rate_hz,
          .channel = 1,
      },
      .enable_data_channel = false,
      .role = peer_role,
      .on_state = on_peer_state,
      .on_msg = on_peer_msg,
      .on_audio_info = on_peer_audio_info,
      .on_audio_data = on_peer_audio_data,
      .extra_cfg = &default_cfg,
      .extra_size = sizeof(default_cfg),
      .ctx = s,
  };

  if (esp_peer_open(&peer_cfg, esp_peer_get_default_impl(), &s->peer) != ESP_PEER_ERR_NONE) {
    ESP_LOGE(TAG, "esp_peer_open failed");
    iterate_kit_webrtc_close(s);
    return NULL;
  }

  set_state(s, ITERATE_KIT_WEBRTC_STATE_GATHERING);
  if (esp_peer_new_connection(s->peer) != ESP_PEER_ERR_NONE) {
    ESP_LOGE(TAG, "esp_peer_new_connection failed");
    iterate_kit_webrtc_close(s);
    return NULL;
  }

  atomic_store(&s->running, true);
  atomic_store(&s->task_done, false);
  /* Pin SEND_ONLY (Opus encode) to Core 1 away from Wi-Fi/lwIP on Core 0,
   * and RECV_ONLY (Opus decode) to Core 0 so full-duplex never contends on one core. */
  const BaseType_t task_core =
      config->direction == ITERATE_KIT_WEBRTC_DIR_SEND_ONLY ? 1 : 0;
  BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
      webrtc_loop_task,
      config->direction == ITERATE_KIT_WEBRTC_DIR_SEND_ONLY ? "kit-wrtc-tx" : "kit-wrtc-rx",
      WEBRTC_TASK_STACK_SIZE,
      s,
      WEBRTC_TASK_PRIORITY,
      &s->task,
      task_core,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (ok != pdPASS) {
    atomic_store(&s->running, false);
    atomic_store(&s->task_done, true);
    ESP_LOGE(TAG, "failed to create kit-webrtc task");
    iterate_kit_webrtc_close(s);
    return NULL;
  }

  return s;
}

void iterate_kit_webrtc_close(iterate_kit_webrtc_session_t *s) {
  if (!s) return;

  atomic_store(&s->running, false);
  if (s->peer) {
    (void)esp_peer_disconnect(s->peer);
  }
  while (!atomic_load(&s->task_done)) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  if (s->lock) xSemaphoreTake(s->lock, portMAX_DELAY);
  if (s->peer) {
    esp_peer_close(s->peer);
    s->peer = NULL;
  }
  if (s->opus_enc) {
    esp_opus_enc_close(s->opus_enc);
    s->opus_enc = NULL;
  }
  if (s->opus_dec) {
    esp_opus_dec_close(s->opus_dec);
    s->opus_dec = NULL;
  }
  if (s->lock) {
    xSemaphoreGive(s->lock);
    vSemaphoreDelete(s->lock);
    s->lock = NULL;
  }

  if (s->tx_pcm_queue) {
    vQueueDeleteWithCaps(s->tx_pcm_queue);
    s->tx_pcm_queue = NULL;
  }
  for (size_t i = 0; i < s->ice_string_count; i++) {
    free(s->ice_strings[i]);
  }
  free(s->enc_out_buf);
  free(s->dec_out_buf);
  free(s);
}

bool iterate_kit_webrtc_set_remote_sdp(
    iterate_kit_webrtc_session_t *s,
    const char *sdp) {
  if (!s || !s->peer || !sdp || !*sdp) return false;
  /* If we are already connected or have sent an offer and this is a remote SFU offer
   * (contains a=setup:actpass or a=sendonly from SFU), flag that the next local SDP is an answer. */
  if (strstr(sdp, "a=setup:actpass") != NULL) {
    s->awaiting_renegotiation_answer = true;
  }
  esp_peer_msg_t msg = {
      .type = ESP_PEER_MSG_TYPE_SDP,
      .data = (void *)sdp,
      .size = (int)strlen(sdp),
  };
  if (xSemaphoreTake(s->lock, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  int rc = esp_peer_send_msg(s->peer, &msg);
  xSemaphoreGive(s->lock);
  if (rc != ESP_PEER_ERR_NONE) {
    ESP_LOGE(TAG, "esp_peer_send_msg(SDP) failed: %d", rc);
    return false;
  }
  return true;
}

bool iterate_kit_webrtc_send_pcm(
    iterate_kit_webrtc_session_t *s,
    const int16_t *samples,
    size_t sample_count) {
  if (!s || !s->tx_pcm_queue || !samples ||
      sample_count * sizeof(int16_t) != WEBRTC_TX_PCM_FRAME_BYTES) {
    return false;
  }
  if ((iterate_kit_webrtc_state_t)atomic_load(&s->state) != ITERATE_KIT_WEBRTC_STATE_CONNECTED) {
    return false;
  }
  return xQueueSend(s->tx_pcm_queue, samples, 0) == pdTRUE;
}

iterate_kit_webrtc_state_t iterate_kit_webrtc_state(
    const iterate_kit_webrtc_session_t *s) {
  return s ? (iterate_kit_webrtc_state_t)atomic_load(&s->state) : ITERATE_KIT_WEBRTC_STATE_IDLE;
}

void iterate_kit_webrtc_stats(
    const iterate_kit_webrtc_session_t *s,
    iterate_kit_webrtc_stats_t *out) {
  if (!out) return;
  if (!s) {
    memset(out, 0, sizeof(*out));
    return;
  }
  out->opus_tx_frames = (uint32_t)atomic_load(&s->opus_tx_frames);
  out->opus_rx_frames = (uint32_t)atomic_load(&s->opus_rx_frames);
  out->opus_tx_errors = (uint32_t)atomic_load(&s->opus_tx_errors);
  out->opus_rx_errors = (uint32_t)atomic_load(&s->opus_rx_errors);
}
