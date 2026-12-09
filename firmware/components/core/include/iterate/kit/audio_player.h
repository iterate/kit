#ifndef ITERATE_KIT_AUDIO_PLAYER_H
#define ITERATE_KIT_AUDIO_PLAYER_H

#include "iterate/kit/ima_adpcm.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * UNIFIED SPEAKER AUDIO ARBITRATOR & STREAM DECODER.
 *
 * One portable policy + decoder feeding `on_speaker_pcm` / `voice_playout`:
 *   - Layer 1: Offline flash-resident IMA ADPCM spoken prompts
 *   - Layer 2: Online HTTPS-streamed audio assets (WAV/PCM16/ADPCM)
 *   - Layer 3: Mind on-demand TTS announcements (URL or inline base64)
 *   - Layer 4: Background music / Spotify stream (preempted & resumed cleanly)
 *
 * Pure C99, zero heap allocation, zero platform or audio-driver headers.
 */

enum iterate_kit_audio_priority {
  ITERATE_KIT_AUDIO_PRIORITY_MUSIC = 0,
  ITERATE_KIT_AUDIO_PRIORITY_ANNOUNCEMENT = 1,
  ITERATE_KIT_AUDIO_PRIORITY_PROMPT = 2,
  ITERATE_KIT_AUDIO_PRIORITY_CALL = 3,
};

enum iterate_kit_audio_format {
  /** Raw 16 kHz mono signed 16-bit little-endian PCM. */
  ITERATE_KIT_AUDIO_FORMAT_PCM16 = 0,
  /** Standard RIFF/WAVE container wrapping 16 kHz mono PCM16. */
  ITERATE_KIT_AUDIO_FORMAT_WAV_PCM16 = 1,
  /** Raw 4-bit IMA ADPCM (16 kHz mono, 64 kbps, low nibble first). */
  ITERATE_KIT_AUDIO_FORMAT_IMA_ADPCM = 2,
  /**
   * Ogg Vorbis stream (plain or Spotify AES-128-CTR encrypted), decoded
   * on-demand in PSRAM by `iterate_kit_ogg_stream` and emitted as PCM16.
   */
  ITERATE_KIT_AUDIO_FORMAT_OGG_VORBIS = 3,
};

enum iterate_kit_audio_arbitration {
  /** Playback admitted; caller may now stream chunks with the returned generation. */
  ITERATE_KIT_AUDIO_ARBITRATION_ADMITTED = 0,
  /** Playback admitted after preempting a lower-or-equal priority source. */
  ITERATE_KIT_AUDIO_ARBITRATION_PREEMPTED,
  /** Refused because a higher-priority source (e.g. a live voice call) is active. */
  ITERATE_KIT_AUDIO_ARBITRATION_REJECTED,
  /** Invalid arguments. */
  ITERATE_KIT_AUDIO_ARBITRATION_INVALID,
};

struct iterate_kit_audio_player_sink {
  void *context;
  /** Flush queued speaker audio (maps to `abandon_speaker_audio()`). Optional. */
  void (*flush)(void *context);
  /** Emit decoded 16 kHz mono PCM16 bytes (maps to `on_speaker_pcm()`). */
  void (*emit_pcm)(void *context, const uint8_t *pcm, size_t bytes);
};

/* Internal WAV streaming header parser state. */
enum iterate_kit_wav_parse_stage {
  ITERATE_KIT_WAV_STAGE_RIFF = 0,
  ITERATE_KIT_WAV_STAGE_CHUNK_HEADER,
  ITERATE_KIT_WAV_STAGE_FMT_BODY,
  ITERATE_KIT_WAV_STAGE_SKIP_CHUNK,
  ITERATE_KIT_WAV_STAGE_DATA,
  ITERATE_KIT_WAV_STAGE_ERROR,
};

struct iterate_kit_wav_parser {
  enum iterate_kit_wav_parse_stage stage;
  uint8_t header[16];
  size_t header_filled;
  uint32_t chunk_remaining;
  bool seen_fmt;
  bool fmt_valid;
};

struct iterate_kit_audio_player {
  bool active;
  bool music_suspended;
  enum iterate_kit_audio_priority priority;
  enum iterate_kit_audio_format format;
  uint32_t generation;
  uint32_t pcm_bytes_emitted;
  /* Carry 1 trailing byte across odd-length PCM16 wire chunks. */
  uint8_t pcm_odd_byte;
  bool pcm_has_odd_byte;
  struct iterate_kit_ima_adpcm_state adpcm;
  struct iterate_kit_wav_parser wav;
};

/** Reset player state to idle. */
void iterate_kit_audio_player_init(struct iterate_kit_audio_player *player);

/**
 * Validate whether `url` is permitted for online audio streaming.
 *
 * Requires `https://` with no userinfo (`@`) or control/whitespace bytes, and
 * a host matching `iterate.com`, `*.iterate.com`, or `mind_host` (when non-NULL
 * and non-empty, compared case-insensitively with optional `:port` stripped).
 */
bool iterate_kit_audio_url_allowed(const char *url, const char *mind_host);

/**
 * Request the speaker for a new audio source at `priority` and `format`.
 *
 * If admitted and a previous source was active, `sink->flush` is called first.
 * Writes the active generation to `*generation_out` (if non-NULL) so callers
 * can detect preemption across asynchronous chunks.
 */
enum iterate_kit_audio_arbitration iterate_kit_audio_player_begin(
    struct iterate_kit_audio_player *player,
    const struct iterate_kit_audio_player_sink *sink,
    enum iterate_kit_audio_priority priority,
    enum iterate_kit_audio_format format,
    uint32_t *generation_out);

/**
 * Feed encoded bytes belonging to `generation` into the player.
 *
 * Returns false if `generation` is stale (preempted/stopped) or if a WAV
 * header is malformed (wrong sample rate, channel count, or bit depth).
 */
bool iterate_kit_audio_player_feed(
    struct iterate_kit_audio_player *player,
    const struct iterate_kit_audio_player_sink *sink,
    uint32_t generation,
    const uint8_t *data,
    size_t length);

/**
 * Mark natural end-of-stream for `generation`.
 * Returns true if a previously suspended MUSIC stream may now resume.
 */
bool iterate_kit_audio_player_finish(
    struct iterate_kit_audio_player *player,
    uint32_t generation);

/**
 * Immediately stop any active playback (at or below `max_priority`), flushing
 * the sink. Returns true if a suspended MUSIC stream may now resume.
 */
bool iterate_kit_audio_player_stop(
    struct iterate_kit_audio_player *player,
    const struct iterate_kit_audio_player_sink *sink,
    enum iterate_kit_audio_priority max_priority);

/**
 * Convenience helper for Layer 1 offline prompts: streams a complete flash
 * IMA ADPCM clip through the player in bounded 20 ms PCM16 frames.
 */
enum iterate_kit_audio_arbitration iterate_kit_audio_player_play_flash_adpcm(
    struct iterate_kit_audio_player *player,
    const struct iterate_kit_audio_player_sink *sink,
    enum iterate_kit_audio_priority priority,
    const uint8_t *adpcm_data,
    size_t adpcm_bytes);

#ifdef __cplusplus
}
#endif

#endif /* ITERATE_KIT_AUDIO_PLAYER_H */
