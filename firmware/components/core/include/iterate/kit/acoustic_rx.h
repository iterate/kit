#ifndef ITERATE_KIT_ACOUSTIC_RX_H
#define ITERATE_KIT_ACOUSTIC_RX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Ultra-lean pure-C99 fixed-64-byte ggwave AUDIBLE receiver.
 *
 * Wire-compatible with Georgi Gerganov's `ggwave.js` (`payloadLength = 64`,
 * `GGWAVE_PROTOCOL_AUDIBLE_FASTEST`, `_FAST`, and `_NORMAL`).
 *
 * Designed to run across every Kit board (all 7 ESP32-S3 boards + Mac) with:
 * - Zero heap allocations, zero PSRAM, zero C++ runtime, zero platform deps.
 * - ~1.9 KiB persistent RAM (824 B packed tone ring + 1 KiB 16->24 kHz buffer).
 * - Accepts either 16 kHz mono int16 PCM (every board's native voice_loop rate,
 *   upsampled 2:3 linearly on the fly) or native 24 kHz mono int16 PCM.
 * - Hann-windowed 512-pt real FFT + GF(256) Reed-Solomon(88, 64) ECC.
 */
enum {
  ITERATE_KIT_ACOUSTIC_RX_FRAME_BYTES = 64,
  ITERATE_KIT_ACOUSTIC_RX_FFT_N = 512,
  ITERATE_KIT_ACOUSTIC_RX_RING_FRAMES = 272, /* 30 symbols * 9 frames + 2 slack */
};

struct iterate_kit_acoustic_rx {
  uint8_t ring[ITERATE_KIT_ACOUSTIC_RX_RING_FRAMES][3];
  int16_t pcm24[ITERATE_KIT_ACOUSTIC_RX_FFT_N];
  int16_t prev_sample;
  uint16_t pcm24_fill;
  uint16_t head;
  uint16_t frames_seen;
  uint32_t sample_rate_hz;
  uint8_t upsample_phase;
  /* Live signal diagnostics & tone-activity detector for LED + USB debug. */
  bool hearing_signal;
  uint8_t tonal_bands;
  uint8_t coherent_bands;
  uint8_t signal_streak;
  uint8_t signal_hold_frames;
  uint8_t last_best_detected_pct;
  uint8_t last_bins[6];
  uint16_t last_peak_pcm;
  uint16_t last_band_snr_x10;
  uint32_t rs_attempts;
  uint32_t rs_failures;
};

/**
 * Initializes the receiver for `sample_rate_hz` (must be 16000 or 24000).
 * Returns false for unsupported sample rates or NULL `rx`.
 */
bool iterate_kit_acoustic_rx_init(
    struct iterate_kit_acoustic_rx *rx, uint32_t sample_rate_hz);

/** Clears accumulated tone history while keeping the configured sample rate. */
void iterate_kit_acoustic_rx_reset(struct iterate_kit_acoustic_rx *rx);

/**
 * Feeds `sample_count` mono int16 PCM samples at the configured sample rate.
 * Returns true and writes 64 decoded payload bytes into `out_frame` as soon as
 * a valid Reed-Solomon-protected ggwave frame is recovered.
 */
bool iterate_kit_acoustic_rx_feed_pcm16(
    struct iterate_kit_acoustic_rx *rx,
    const int16_t *samples,
    size_t sample_count,
    uint8_t out_frame[ITERATE_KIT_ACOUSTIC_RX_FRAME_BYTES]);

#ifdef __cplusplus
}
#endif

#endif
