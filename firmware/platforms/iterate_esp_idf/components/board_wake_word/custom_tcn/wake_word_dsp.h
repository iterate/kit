#ifndef ITERATE_KIT_WAKE_WORD_DSP_H
#define ITERATE_KIT_WAKE_WORD_DSP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  ITERATE_KIT_WW_SAMPLE_RATE = 16000,
  ITERATE_KIT_WW_WIN_LEN = 512,
  ITERATE_KIT_WW_HOP_LEN = 320,
  ITERATE_KIT_WW_N_BINS = 257,
  ITERATE_KIT_WW_N_MELS = 40,
};

struct iterate_kit_ww_dsp {
  float prev_sample;
  float overlap[ITERATE_KIT_WW_WIN_LEN - ITERATE_KIT_WW_HOP_LEN]; /* 192 samples */
  float ema[ITERATE_KIT_WW_N_MELS];
};

void iterate_kit_ww_dsp_init(struct iterate_kit_ww_dsp *dsp);

/** Process one 320-sample (20 ms) 16 kHz mono PCM16 frame into 40 normalized log-mel features. */
void iterate_kit_ww_dsp_step(
    struct iterate_kit_ww_dsp *dsp,
    const int16_t samples[ITERATE_KIT_WW_HOP_LEN],
    float out_features[ITERATE_KIT_WW_N_MELS]);

#ifdef __cplusplus
}
#endif
#endif
