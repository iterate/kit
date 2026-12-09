#ifndef ITERATE_KIT_PLATFORMS_WEBRTC_MEDIA_H
#define ITERATE_KIT_PLATFORMS_WEBRTC_MEDIA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  ITERATE_KIT_WEBRTC_STATE_IDLE = 0,
  ITERATE_KIT_WEBRTC_STATE_GATHERING = 1,
  ITERATE_KIT_WEBRTC_STATE_CONNECTING = 2,
  ITERATE_KIT_WEBRTC_STATE_CONNECTED = 3,
  ITERATE_KIT_WEBRTC_STATE_FAILED = 4,
  ITERATE_KIT_WEBRTC_STATE_CLOSED = 5,
} iterate_kit_webrtc_state_t;

typedef struct {
  const char *url;
  const char *username;
  const char *credential;
} iterate_kit_webrtc_ice_server_t;

typedef struct {
  void *context;
  void (*on_state)(void *context, iterate_kit_webrtc_state_t state);
  /* Called with a complete SDP (vanilla ICE, TCP candidates stripped).
   * `is_offer` is true for the initial publish offer, false for renegotiation answers.
   * `audio_mid` is the parsed audio m-line mid (e.g. "0"). */
  void (*on_local_sdp)(void *context, const char *sdp, const char *audio_mid, bool is_offer);
  /* Called with decoded 16 kHz 16-bit signed LE mono PCM frames (typically 320 samples / 20 ms). */
  void (*on_remote_pcm)(void *context, const int16_t *samples, size_t sample_count);
} iterate_kit_webrtc_callbacks_t;

typedef enum {
  ITERATE_KIT_WEBRTC_DIR_SEND_RECV = 0,
  ITERATE_KIT_WEBRTC_DIR_SEND_ONLY = 1,
  ITERATE_KIT_WEBRTC_DIR_RECV_ONLY = 2,
} iterate_kit_webrtc_dir_t;

typedef struct {
  const iterate_kit_webrtc_ice_server_t *ice_servers;
  size_t ice_server_count;
  uint32_t sample_rate_hz;  /* Default: 16000 */
  uint32_t opus_bitrate;    /* Default: 24000 (CBR) */
  iterate_kit_webrtc_dir_t direction;
  bool force_relay;
} iterate_kit_webrtc_config_t;

typedef struct iterate_kit_webrtc_session iterate_kit_webrtc_session_t;

/* Opens a single bidirectional (sendrecv) audio-only WebRTC session (Opus, no SCTP). */
iterate_kit_webrtc_session_t *iterate_kit_webrtc_open(
    const iterate_kit_webrtc_config_t *config,
    const iterate_kit_webrtc_callbacks_t *callbacks);

/* Closes and frees the session (blocks until internal worker tasks exit). */
void iterate_kit_webrtc_close(iterate_kit_webrtc_session_t *session);

/* Feeds a remote SDP answer (to our publish offer) or remote SDP offer (SFU subscribe renegotiation). */
bool iterate_kit_webrtc_set_remote_sdp(
    iterate_kit_webrtc_session_t *session,
    const char *sdp);

/* Encodes one 20 ms 16 kHz mono PCM frame (320 samples) to Opus and sends over SRTP. */
bool iterate_kit_webrtc_send_pcm(
    iterate_kit_webrtc_session_t *session,
    const int16_t *samples,
    size_t sample_count);

typedef struct {
  uint32_t opus_tx_frames;
  uint32_t opus_rx_frames;
  uint32_t opus_tx_errors;
  uint32_t opus_rx_errors;
} iterate_kit_webrtc_stats_t;

iterate_kit_webrtc_state_t iterate_kit_webrtc_state(
    const iterate_kit_webrtc_session_t *session);

void iterate_kit_webrtc_stats(
    const iterate_kit_webrtc_session_t *session,
    iterate_kit_webrtc_stats_t *out);

/* Direct binary PCM16 16 kHz WebSocket audio leg (zero Opus/DTLS/SFU on device). */
enum {
  ITERATE_KIT_PCM_WS_FLAG_CLEAR_BEFORE = 0x01,
  ITERATE_KIT_PCM_WS_FLAG_LAST_FRAME = 0x02,
};

typedef struct {
  void *context;
  void (*on_state)(void *context, iterate_kit_webrtc_state_t state);
  void (*on_remote_pcm)(void *context, const int16_t *samples, size_t sample_count);
  void (*on_remote_pcm_framed)(
      void *context, const int16_t *samples, size_t sample_count, uint8_t flags);
  void (*on_clear)(void *context);
} iterate_kit_pcm_ws_callbacks_t;

typedef struct iterate_kit_pcm_ws_session iterate_kit_pcm_ws_session_t;

iterate_kit_pcm_ws_session_t *iterate_kit_pcm_ws_open(
    const char *url,
    const iterate_kit_pcm_ws_callbacks_t *callbacks);

void iterate_kit_pcm_ws_close(iterate_kit_pcm_ws_session_t *session);

bool iterate_kit_pcm_ws_send_pcm(
    iterate_kit_pcm_ws_session_t *session,
    const int16_t *samples,
    size_t sample_count);

bool iterate_kit_pcm_ws_send_control(
    iterate_kit_pcm_ws_session_t *session,
    const char *json);

void iterate_kit_pcm_ws_flush_tx(iterate_kit_pcm_ws_session_t *session);

iterate_kit_webrtc_state_t iterate_kit_pcm_ws_state(
    const iterate_kit_pcm_ws_session_t *session);

void iterate_kit_pcm_ws_stats(
    const iterate_kit_pcm_ws_session_t *session,
    iterate_kit_webrtc_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif
