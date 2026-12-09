#ifndef ITERATE_KIT_IMA_ADPCM_H
#define ITERATE_KIT_IMA_ADPCM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * IMA (DVI) 4-bit ADPCM codec for 16 kHz mono speech.
 *
 * Compresses 16-bit PCM (32,000 B/s) by an exact 4:1 ratio to 8,000 B/s
 * (64 kbps) with 4 bytes of state, zero heap allocation, and no external
 * dependencies — keeping all offline spoken status prompts (~13–15 s) under
 * 120 KiB so they fit comfortably inside the M5StickS3's 2 MiB OTA slot.
 *
 * Byte packing: low nibble first (sample 0 = byte & 0x0F, sample 1 = byte >> 4),
 * matching standard WAV IMA ADPCM and the offline prompt generator script.
 */

struct iterate_kit_ima_adpcm_state {
  int16_t predictor;
  uint8_t step_index;
};

/** Reset encoder or decoder state to silence (predictor = 0, step_index = 0). */
void iterate_kit_ima_adpcm_init(struct iterate_kit_ima_adpcm_state *state);

/**
 * Decode `sample_count` 4-bit nibbles from `input` into `output`.
 * `input` must contain at least `(sample_count + 1) / 2` bytes.
 * Returns the number of PCM16 samples written (`sample_count`, or 0 on invalid args).
 */
size_t iterate_kit_ima_adpcm_decode(
    struct iterate_kit_ima_adpcm_state *state,
    const uint8_t *input,
    size_t input_bytes,
    int16_t *output,
    size_t sample_count);

/**
 * Encode `sample_count` PCM16 samples from `input` into 4-bit nibbles in `output`.
 * `output_capacity` must be at least `(sample_count + 1) / 2` bytes.
 * Returns the number of bytes written, or 0 on invalid args / insufficient capacity.
 */
size_t iterate_kit_ima_adpcm_encode(
    struct iterate_kit_ima_adpcm_state *state,
    const int16_t *input,
    size_t sample_count,
    uint8_t *output,
    size_t output_capacity);

#ifdef __cplusplus
}
#endif

#endif /* ITERATE_KIT_IMA_ADPCM_H */
