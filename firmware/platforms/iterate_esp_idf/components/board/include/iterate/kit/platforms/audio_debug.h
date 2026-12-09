#ifndef ITERATE_KIT_PLATFORMS_AUDIO_DEBUG_H
#define ITERATE_KIT_PLATFORMS_AUDIO_DEBUG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * On-device PSRAM duplex audio tap + lightweight Core-0 HTTP debug server
 * (port 8081) for measuring mic gain, XMOS AEC ERLE, clipping, and verbatim
 * STT accuracy straight off the board without starving Core-1 I2S DMA.
 *
 * Endpoints:
 *   GET /status              -> JSON levels, peaks, clip count, slot/gain, heap
 *   GET /capture/duplex.wav  -> last ~8 s 16 kHz stereo WAV (L=mic, R=speaker)
 *   GET /capture/mic.wav     -> last ~8 s 16 kHz mono WAV (uplink mic)
 *   GET /capture/diag.wav    -> last ~8 s 16 kHz mono WAV (diagnostic slot, e.g. XMOS AGC)
 *   GET /audio/duplex.wav    -> live chunked 16 kHz stereo WAV stream
 *   GET /config?slot=N&gain=M -> live capture slot/gain tuning (returns JSON)
 */

void iterate_kit_audio_debug_tap_mic(
    const int16_t *mic, const int16_t *diag, size_t count);

void iterate_kit_audio_debug_tap_spk(const int16_t *spk, size_t count);

/** Start the HTTP debug server on port 8081 (idempotent; safe to call repeatedly). */
void iterate_kit_audio_debug_http_start(void);

#ifdef __cplusplus
}
#endif

#endif /* ITERATE_KIT_PLATFORMS_AUDIO_DEBUG_H */
