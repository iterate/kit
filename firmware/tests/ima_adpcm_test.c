#include "iterate/kit/ima_adpcm.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

static void round_trip_sine_preserves_signal_quality(void) {
  enum { SAMPLES = 1600 }; /* 100 ms at 16 kHz */
  int16_t src[SAMPLES];
  uint8_t encoded[SAMPLES / 2];
  int16_t decoded[SAMPLES];

  for (size_t i = 0U; i < SAMPLES; ++i) {
    const double t = (double)i / 16000.0;
    const double env = i < 160U ? ((double)i / 160.0) : 1.0;
    src[i] = (int16_t)llround(sin(2.0 * 3.14159265358979323846 * 440.0 * t) * 18000.0 * env);
  }

  struct iterate_kit_ima_adpcm_state enc;
  struct iterate_kit_ima_adpcm_state dec;
  iterate_kit_ima_adpcm_init(&enc);
  iterate_kit_ima_adpcm_init(&dec);

  const size_t enc_bytes = iterate_kit_ima_adpcm_encode(
      &enc, src, SAMPLES, encoded, sizeof(encoded));
  assert(enc_bytes == sizeof(encoded));

  const size_t dec_samples = iterate_kit_ima_adpcm_decode(
      &dec, encoded, enc_bytes, decoded, SAMPLES);
  assert(dec_samples == SAMPLES);

  double sig_power = 0.0;
  double err_power = 0.0;
  for (size_t i = 0U; i < SAMPLES; ++i) {
    const double s = (double)src[i];
    const double e = (double)src[i] - (double)decoded[i];
    sig_power += s * s;
    err_power += e * e;
  }
  const double snr_db = 10.0 * log10(sig_power / (err_power + 1e-9));
  assert(snr_db > 25.0);
}

static void streaming_decode_matches_single_shot(void) {
  enum { SAMPLES = 640 };
  int16_t src[SAMPLES];
  uint8_t encoded[SAMPLES / 2];
  int16_t whole[SAMPLES];
  int16_t streamed[SAMPLES];

  for (size_t i = 0U; i < SAMPLES; ++i) {
    src[i] = (int16_t)((int32_t)((i * 73U) % 24000U) - 12000);
  }

  struct iterate_kit_ima_adpcm_state st;
  iterate_kit_ima_adpcm_init(&st);
  assert(iterate_kit_ima_adpcm_encode(&st, src, SAMPLES, encoded, sizeof(encoded)) ==
         sizeof(encoded));

  iterate_kit_ima_adpcm_init(&st);
  assert(iterate_kit_ima_adpcm_decode(&st, encoded, sizeof(encoded), whole, SAMPLES) ==
         SAMPLES);

  iterate_kit_ima_adpcm_init(&st);
  for (size_t offset = 0U; offset < SAMPLES; offset += 160U) {
    assert(iterate_kit_ima_adpcm_decode(
               &st, encoded + (offset / 2U), 80U, streamed + offset, 160U) == 160U);
  }
  assert(memcmp(whole, streamed, sizeof(whole)) == 0);
}

static void invalid_arguments_are_rejected(void) {
  struct iterate_kit_ima_adpcm_state st;
  int16_t pcm[4] = {0, 100, -100, 0};
  uint8_t buf[2] = {0};
  iterate_kit_ima_adpcm_init(&st);

  assert(iterate_kit_ima_adpcm_encode(NULL, pcm, 4U, buf, 2U) == 0U);
  assert(iterate_kit_ima_adpcm_encode(&st, pcm, 4U, buf, 1U) == 0U);
  assert(iterate_kit_ima_adpcm_decode(NULL, buf, 2U, pcm, 4U) == 0U);
  assert(iterate_kit_ima_adpcm_decode(&st, buf, 1U, pcm, 4U) == 0U);
}

int main(void) {
  round_trip_sine_preserves_signal_quality();
  streaming_decode_matches_single_shot();
  invalid_arguments_are_rejected();
  return 0;
}
