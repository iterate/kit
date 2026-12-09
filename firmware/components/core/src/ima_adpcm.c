#include "iterate/kit/ima_adpcm.h"

/* Standard IMA ADPCM step-index adjustment table (indexed by 4-bit nibble). */
static const int8_t index_table[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
};

/* Standard 89-entry IMA ADPCM quantizer step-size table. */
static const uint16_t step_table[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,
    19,    21,    23,    25,    28,    31,    34,    37,    41,    45,
    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,
    337,   371,   408,   449,   494,   544,   598,   658,   724,   796,
    876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,
    5894,  6484,  7132,  7845,  8630,  9493,  10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

static int16_t clamp_i16(int32_t value) {
  if (value > 32767) return 32767;
  if (value < -32768) return -32768;
  return (int16_t)value;
}

static uint8_t clamp_index(int32_t index) {
  if (index < 0) return 0U;
  if (index > 88) return 88U;
  return (uint8_t)index;
}

static int16_t decode_nibble(
    struct iterate_kit_ima_adpcm_state *state, uint8_t nibble) {
  const uint8_t code = nibble & 0x0FU;
  const int32_t step = (int32_t)step_table[state->step_index];
  int32_t diff = step >> 3;
  if ((code & 1U) != 0U) diff += step >> 2;
  if ((code & 2U) != 0U) diff += step >> 1;
  if ((code & 4U) != 0U) diff += step;

  int32_t predictor = (int32_t)state->predictor;
  if ((code & 8U) != 0U) {
    predictor -= diff;
  } else {
    predictor += diff;
  }
  state->predictor = clamp_i16(predictor);
  state->step_index = clamp_index((int32_t)state->step_index + index_table[code]);
  return state->predictor;
}

static uint8_t encode_sample(
    struct iterate_kit_ima_adpcm_state *state, int16_t sample) {
  const int32_t step = (int32_t)step_table[state->step_index];
  int32_t diff = (int32_t)sample - (int32_t)state->predictor;
  uint8_t code = 0U;
  if (diff < 0) {
    code = 8U;
    diff = -diff;
  }

  int32_t threshold = step;
  if (diff >= threshold) {
    code |= 4U;
    diff -= threshold;
  }
  threshold >>= 1;
  if (diff >= threshold) {
    code |= 2U;
    diff -= threshold;
  }
  threshold >>= 1;
  if (diff >= threshold) {
    code |= 1U;
  }

  /* Update encoder state using the exact decoder step so drift is impossible. */
  (void)decode_nibble(state, code);
  return code;
}

void iterate_kit_ima_adpcm_init(struct iterate_kit_ima_adpcm_state *state) {
  if (state == NULL) return;
  state->predictor = 0;
  state->step_index = 0U;
}

size_t iterate_kit_ima_adpcm_decode(
    struct iterate_kit_ima_adpcm_state *state,
    const uint8_t *input,
    size_t input_bytes,
    int16_t *output,
    size_t sample_count) {
  if (state == NULL || input == NULL || output == NULL || sample_count == 0U) {
    return 0U;
  }
  const size_t required_bytes = (sample_count + 1U) / 2U;
  if (input_bytes < required_bytes) {
    return 0U;
  }
  if (state->step_index > 88U) {
    state->step_index = 88U;
  }

  size_t produced = 0U;
  for (size_t i = 0U; i < required_bytes && produced < sample_count; ++i) {
    const uint8_t packed = input[i];
    output[produced++] = decode_nibble(state, packed & 0x0FU);
    if (produced < sample_count) {
      output[produced++] = decode_nibble(state, (uint8_t)(packed >> 4));
    }
  }
  return produced;
}

size_t iterate_kit_ima_adpcm_encode(
    struct iterate_kit_ima_adpcm_state *state,
    const int16_t *input,
    size_t sample_count,
    uint8_t *output,
    size_t output_capacity) {
  if (state == NULL || input == NULL || output == NULL || sample_count == 0U) {
    return 0U;
  }
  const size_t required_bytes = (sample_count + 1U) / 2U;
  if (output_capacity < required_bytes) {
    return 0U;
  }
  if (state->step_index > 88U) {
    state->step_index = 88U;
  }

  size_t out_idx = 0U;
  for (size_t i = 0U; i < sample_count; i += 2U) {
    const uint8_t low = encode_sample(state, input[i]);
    const uint8_t high = (i + 1U < sample_count)
                             ? encode_sample(state, input[i + 1U])
                             : 0U;
    output[out_idx++] = (uint8_t)(low | (uint8_t)(high << 4));
  }
  return out_idx;
}
