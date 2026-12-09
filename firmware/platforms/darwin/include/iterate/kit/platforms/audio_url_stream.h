#ifndef ITERATE_KIT_PLATFORMS_AUDIO_URL_STREAM_H
#define ITERATE_KIT_PLATFORMS_AUDIO_URL_STREAM_H

#include "iterate/kit/audio_player.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  ITERATE_KIT_AUDIO_URL_CHUNK_BYTES = 640,
};

struct iterate_kit_audio_url_stream_request {
  const char *url;
  enum iterate_kit_audio_format format;
  uint32_t generation;
  bool has_aes_key;
  uint8_t aes_key[16];
};

bool iterate_kit_audio_url_stream_start(
    const struct iterate_kit_audio_url_stream_request *request);

bool iterate_kit_audio_url_stream_poll(
    uint8_t *out,
    size_t capacity,
    size_t *out_len,
    uint32_t *out_generation,
    bool *out_done);

void iterate_kit_audio_url_stream_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* ITERATE_KIT_PLATFORMS_AUDIO_URL_STREAM_H */
