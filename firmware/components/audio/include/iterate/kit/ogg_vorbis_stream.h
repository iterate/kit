#ifndef ITERATE_KIT_OGG_VORBIS_STREAM_H
#define ITERATE_KIT_OGG_VORBIS_STREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ZERO-IDLE-RAM ON-DEMAND OGG VORBIS STREAMING DECODER.
 *
 * Designed for ESP32-S3 voice boards (Satellite1, HAVPE, etc.):
 *   - Idle heap RAM (when not playing): 0 bytes.
 *   - Active internal SRAM heap (while playing): 0 bytes.
 *   - Active PSRAM (while playing): one single contiguous allocation
 *     (default ~216 KiB for 44.1 kHz stereo Vorbis) freed completely on close.
 *   - Optional Spotify AES-128-CTR decryption (using ESP-IDF hardware mbedtls
 *     when built for ESP32) + Spotify Ogg page-0 (0x81) metadata stripping.
 *   - Built-in Q16.16 linear resampler to any target output rate (e.g. 16000 Hz
 *     mono for the shared voice playout ring, or 48000 Hz stereo for direct I2S).
 */

typedef void *(*iterate_kit_ogg_alloc_fn)(size_t bytes, void *context);
typedef void (*iterate_kit_ogg_free_fn)(void *ptr, void *context);

typedef void (*iterate_kit_ogg_pcm_cb)(
    const int16_t *pcm,
    size_t frames,
    uint8_t channels,
    void *context);

struct iterate_kit_ogg_stream_config {
  /** Target output sample rate in Hz (default 16000 if 0). */
  uint32_t output_sample_rate_hz;
  /** Target output channels: 1 (mono) or 2 (stereo). Default 1 if 0. */
  uint8_t output_channels;
  /** When true, decrypt input chunks with Spotify AES-128-CTR (`aes_key`). */
  bool spotify_aes_encrypted;
  uint8_t aes_key[16];
  /** Fixed stb_vorbis arena size in bytes (0 = default 196608 = 192 KiB). */
  size_t vorbis_arena_bytes;
  /** Optional PSRAM allocator (NULL = heap_caps_malloc(SPIRAM) on ESP32, malloc on host). */
  iterate_kit_ogg_alloc_fn alloc_psram;
  iterate_kit_ogg_free_fn free_psram;
  void *alloc_context;
};

struct iterate_kit_ogg_stream_stats {
  size_t total_allocated_bytes;
  size_t vorbis_arena_bytes;
  uint32_t source_sample_rate_hz;
  uint8_t source_channels;
  uint64_t bytes_fed;
  uint64_t pcm_frames_emitted;
  bool header_parsed;
};

struct iterate_kit_ogg_stream;

/**
 * Returns the byte length of Spotify's proprietary Ogg page 0 (packet marker
 * 0x81) if present at the start of `data`, or 0 otherwise.
 */
size_t iterate_kit_ogg_spotify_page0_len(const uint8_t *data, size_t length);

/**
 * Allocate and initialize a new streaming Ogg Vorbis decoder in a single
 * contiguous PSRAM block. Returns NULL on allocation failure or invalid config.
 */
struct iterate_kit_ogg_stream *iterate_kit_ogg_stream_open(
    const struct iterate_kit_ogg_stream_config *config);

/**
 * Destroy the decoder and release 100% of its PSRAM back to the allocator.
 * Safe to call with NULL.
 */
void iterate_kit_ogg_stream_close(struct iterate_kit_ogg_stream *stream);

/**
 * Feed an arbitrary chunk of Ogg Vorbis (or Spotify AES-128-CTR encrypted Ogg)
 * bytes. Decodes all complete frames, resamples to `output_sample_rate_hz` /
 * `output_channels`, and invokes `pcm_cb`.
 *
 * Returns true on success, false on fatal Vorbis decode error.
 */
bool iterate_kit_ogg_stream_feed(
    struct iterate_kit_ogg_stream *stream,
    const uint8_t *data,
    size_t length,
    iterate_kit_ogg_pcm_cb pcm_cb,
    void *cb_context);

/** Snapshot current stream statistics. */
void iterate_kit_ogg_stream_stats(
    const struct iterate_kit_ogg_stream *stream,
    struct iterate_kit_ogg_stream_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* ITERATE_KIT_OGG_VORBIS_STREAM_H */
