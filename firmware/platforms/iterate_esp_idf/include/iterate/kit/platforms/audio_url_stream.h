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
  /** Maximum chunk size returned by `iterate_kit_audio_url_stream_poll`. */
  ITERATE_KIT_AUDIO_URL_CHUNK_BYTES = 640,
};

struct iterate_kit_audio_url_stream_request {
  const char *url;
  enum iterate_kit_audio_format format;
  uint32_t generation;
  bool has_aes_key;
  uint8_t aes_key[16];
};

/**
 * Start an on-demand HTTPS streaming task for `request->url`.
 * Allocates resources (bounded PSRAM chunk queue + PSRAM Ogg Vorbis arena when
 * format == OGG_VORBIS) ONLY while playing and frees 100% of them on finish,
 * error, or stop.
 */
bool iterate_kit_audio_url_stream_start(
    const struct iterate_kit_audio_url_stream_request *request);

/**
 * Non-blocking pull from the app task. When a chunk is ready, copies up to
 * `capacity` bytes into `out`, sets `*out_len`, `*out_generation`, and
 * `*out_done` (true on EOF/error), and returns true. Returns false when no
 * chunk is currently queued.
 *
 * Calling this ONLY when the speaker playout queue has headroom provides
 * automatic 1x real-time TCP backpressure with zero dropped frames.
 */
bool iterate_kit_audio_url_stream_poll(
    uint8_t *out,
    size_t capacity,
    size_t *out_len,
    uint32_t *out_generation,
    bool *out_done);

/** Signal any active URL stream task to abort and release its resources immediately. */
void iterate_kit_audio_url_stream_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* ITERATE_KIT_PLATFORMS_AUDIO_URL_STREAM_H */
