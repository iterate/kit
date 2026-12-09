#include "iterate/kit/platforms/audio_url_stream.h"

bool iterate_kit_audio_url_stream_start(
    const struct iterate_kit_audio_url_stream_request *request) {
  (void)request;
  return false;
}

bool iterate_kit_audio_url_stream_poll(
    uint8_t *out,
    size_t capacity,
    size_t *out_len,
    uint32_t *out_generation,
    bool *out_done) {
  (void)out;
  (void)capacity;
  (void)out_len;
  (void)out_generation;
  (void)out_done;
  return false;
}

void iterate_kit_audio_url_stream_stop(void) {}
