#ifndef ITERATE_KIT_CAPABILITIES_SPEAKER_H
#define ITERATE_KIT_CAPABILITIES_SPEAKER_H

#include "iterate/kit/audio_player.h"
#include "iterate/kit/peer.h"
#include "iterate/kit/status.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  /** Maximum HTTPS URL length accepted by `speaker.playUrl`. */
  ITERATE_KIT_SPEAKER_URL_CAPACITY = 512,
  /** Maximum base64 payload accepted by `speaker.playPcm` (matches screen's 4 KiB chunk budget). */
  ITERATE_KIT_SPEAKER_PCM_BASE64_CAPACITY = 5464,
  /** Maximum decoded inline audio bytes (~512 ms of 64 kbps ADPCM or ~128 ms PCM16). */
  ITERATE_KIT_SPEAKER_PCM_DECODED_CAPACITY = 4096,
};

struct iterate_kit_speaker_play_url_request {
  const char *url;
  enum iterate_kit_audio_format format;
  enum iterate_kit_audio_priority priority;
  /** Optional 16-byte Spotify AES-128-CTR key (from `aesKeyHex` on `format: "ogg"`). */
  bool has_aes_key;
  uint8_t aes_key[16];
};

struct iterate_kit_speaker_play_pcm_request {
  const uint8_t *bytes;
  size_t length;
  enum iterate_kit_audio_format format;
  enum iterate_kit_audio_priority priority;
};

/**
 * How loud this device plays, as a number somebody can change and hear, plus
 * optional on-demand audio playback (HTTPS audio URLs, inline PCM/ADPCM clips,
 * and stop).
 *
 * EVERY BOARD'S VOLUME IS A TUNED CONSTANT WITH A REASON, AND EVERY ONE OF
 * THOSE REASONS IS A CEILING RATHER THAN A TASTE:
 *
 *   - the M5StickS3's DAC is pinned 18 dB down because a 75%-scale tone at
 *     0 dB tripped the board's BROWNOUT detector;
 *   - the Waveshare distorts measurably above ~85 (2nd harmonic -16.8 dB at
 *     100, -34.9 dB at 60);
 *   - the StackChan's speaker level is also its AEC reference level, so
 *     raising it spends echo-cancellation headroom;
 *   - the HA Voice PE ran its DAC at 0 dB because positive digital gain made
 *     the provider transcribe the device's own speaker output.
 *
 * Those are all real and all measured, and the result was a set of devices
 * that were, in one word, quiet — with no way to find out where the ceiling
 * actually was without a reflash. So the number is a knob now. A driver
 * refuses to exceed its own physical ceiling and REPORTS what it applied, so
 * asking for 100 on a board that can only give 70 is answered with 70 rather
 * than with a brownout.
 */
struct iterate_kit_speaker_driver {
  void *context;
  /**
   * Applies a 0-100 level and reports what the hardware actually took.
   *
   * `applied` is never NULL and is always written on success. A driver that
   * clamps must write the clamped value: the caller is entitled to learn the
   * ceiling by asking for more than it.
   */
  enum iterate_kit_status (*set_volume)(
      void *context, uint8_t percent, uint8_t *applied);
  /** The level in force now. */
  uint8_t (*volume)(void *context);
  /** The most this board will accept, so a caller need not probe for it. */
  uint8_t ceiling;

  /* --- Optional on-demand playback hooks (NULL = method returns UNAVAILABLE) --- */

  /**
   * Optional mind hostname (e.g. "iterate.templestein.family") allowed in
   * addition to `iterate.com` and `*.iterate.com` for `speaker.playUrl`.
   */
  const char *mind_host;
  /** Begin streaming an HTTPS audio URL into the shared speaker playout ring. */
  enum iterate_kit_status (*play_url)(
      void *context, const struct iterate_kit_speaker_play_url_request *request);
  /** Enqueue an inline PCM16 or IMA ADPCM clip into the speaker playout ring. */
  enum iterate_kit_status (*play_pcm)(
      void *context, const struct iterate_kit_speaker_play_pcm_request *request);
  /** Stop any active non-call playback and flush the speaker playout ring. */
  enum iterate_kit_status (*stop)(void *context);
};

/** Bounded state for the speaker capability; zero-initialise before init. */
struct iterate_kit_speaker {
  struct iterate_kit_speaker_driver driver;
};

enum iterate_kit_status iterate_kit_speaker_init(
    struct iterate_kit_speaker *speaker,
    const struct iterate_kit_speaker_driver *driver);

/**
 * Mounts:
 *   - `speaker.setVolume({percent})` -> `{percent, ceiling}`
 *   - `speaker.volume()` -> `{percent, ceiling}`
 *   - `speaker.playUrl({url, format?, priority?})` -> `true`
 *   - `speaker.playPcm({data, format?, priority?})` -> `true`
 *   - `speaker.stop()` -> `true`
 */
struct iterate_kit_module iterate_kit_speaker_module(
    struct iterate_kit_speaker *speaker);

#ifdef __cplusplus
}
#endif

#endif
