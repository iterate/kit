#include "iterate/kit/platforms/webrtc_media.h"

struct iterate_kit_webrtc_session {
  iterate_kit_webrtc_state_t state;
};

iterate_kit_webrtc_session_t *iterate_kit_webrtc_open(
    const iterate_kit_webrtc_config_t *config,
    const iterate_kit_webrtc_callbacks_t *callbacks) {
  (void)config;
  (void)callbacks;
  return NULL;
}

void iterate_kit_webrtc_close(iterate_kit_webrtc_session_t *session) {
  (void)session;
}

bool iterate_kit_webrtc_set_remote_sdp(
    iterate_kit_webrtc_session_t *session,
    const char *sdp) {
  (void)session;
  (void)sdp;
  return false;
}

bool iterate_kit_webrtc_send_pcm(
    iterate_kit_webrtc_session_t *session,
    const int16_t *samples,
    size_t sample_count) {
  (void)session;
  (void)samples;
  (void)sample_count;
  return false;
}

iterate_kit_webrtc_state_t iterate_kit_webrtc_state(
    const iterate_kit_webrtc_session_t *session) {
  return session ? session->state : ITERATE_KIT_WEBRTC_STATE_IDLE;
}

void iterate_kit_webrtc_stats(
    const iterate_kit_webrtc_session_t *session,
    iterate_kit_webrtc_stats_t *out) {
  (void)session;
  if (out) {
    out->opus_tx_frames = 0U;
    out->opus_rx_frames = 0U;
    out->opus_tx_errors = 0U;
    out->opus_rx_errors = 0U;
  }
}

struct iterate_kit_pcm_ws_session {
  iterate_kit_webrtc_state_t state;
};

iterate_kit_pcm_ws_session_t *iterate_kit_pcm_ws_open(
    const char *url,
    const iterate_kit_pcm_ws_callbacks_t *callbacks) {
  (void)url;
  (void)callbacks;
  return NULL;
}

void iterate_kit_pcm_ws_close(iterate_kit_pcm_ws_session_t *session) {
  (void)session;
}

bool iterate_kit_pcm_ws_send_pcm(
    iterate_kit_pcm_ws_session_t *session,
    const int16_t *samples,
    size_t sample_count) {
  (void)session;
  (void)samples;
  (void)sample_count;
  return false;
}

bool iterate_kit_pcm_ws_send_control(
    iterate_kit_pcm_ws_session_t *session,
    const char *json) {
  (void)session;
  (void)json;
  return false;
}

void iterate_kit_pcm_ws_flush_tx(iterate_kit_pcm_ws_session_t *session) {
  (void)session;
}

iterate_kit_webrtc_state_t iterate_kit_pcm_ws_state(
    const iterate_kit_pcm_ws_session_t *session) {
  return session ? session->state : ITERATE_KIT_WEBRTC_STATE_IDLE;
}

void iterate_kit_pcm_ws_stats(
    const iterate_kit_pcm_ws_session_t *session,
    iterate_kit_webrtc_stats_t *out) {
  (void)session;
  if (out) {
    out->opus_tx_frames = 0U;
    out->opus_rx_frames = 0U;
    out->opus_tx_errors = 0U;
    out->opus_rx_errors = 0U;
  }
}
