#include "wake_word_dsp.h"

#include <math.h>
#include <stdbool.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static bool tables_ready;
static float hann_window[ITERATE_KIT_WW_WIN_LEN];
static float fft_cos[ITERATE_KIT_WW_WIN_LEN / 2];
static float fft_sin[ITERATE_KIT_WW_WIN_LEN / 2];

/* Sparse triangular mel filterbank: each mel band touches a contiguous bin range. */
struct mel_band {
  uint16_t start_bin;
  uint16_t count;
  uint16_t weight_offset;
};

static struct mel_band mel_bands[ITERATE_KIT_WW_N_MELS];
static float mel_weights[1024];

static double hz_to_mel(double hz) {
  return 2595.0 * log10(1.0 + hz / 700.0);
}

static double mel_to_hz(double mel) {
  return 700.0 * (pow(10.0, mel / 2595.0) - 1.0);
}

static void init_tables(void) {
  if (tables_ready) return;
  for (int i = 0; i < ITERATE_KIT_WW_WIN_LEN; ++i) {
    hann_window[i] = (float)(0.5 * (1.0 - cos(2.0 * M_PI * (double)i / (double)ITERATE_KIT_WW_WIN_LEN)));
  }
  for (int i = 0; i < ITERATE_KIT_WW_WIN_LEN / 2; ++i) {
    const double angle = -2.0 * M_PI * (double)i / (double)ITERATE_KIT_WW_WIN_LEN;
    fft_cos[i] = (float)cos(angle);
    fft_sin[i] = (float)sin(angle);
  }
  const double mel_min = hz_to_mel(125.0);
  const double mel_max = hz_to_mel(7500.0);
  double hz_pts[ITERATE_KIT_WW_N_MELS + 2];
  for (int i = 0; i < ITERATE_KIT_WW_N_MELS + 2; ++i) {
    const double mel = mel_min + (mel_max - mel_min) * (double)i / (double)(ITERATE_KIT_WW_N_MELS + 1);
    hz_pts[i] = mel_to_hz(mel);
  }
  uint16_t cursor = 0;
  for (int m = 0; m < ITERATE_KIT_WW_N_MELS; ++m) {
    const double f_left = hz_pts[m];
    const double f_center = hz_pts[m + 1];
    const double f_right = hz_pts[m + 2];
    mel_bands[m].start_bin = 0;
    mel_bands[m].count = 0;
    mel_bands[m].weight_offset = cursor;
    bool started = false;
    for (int k = 0; k < ITERATE_KIT_WW_N_BINS; ++k) {
      const double f = (double)k * ((double)ITERATE_KIT_WW_SAMPLE_RATE / (double)ITERATE_KIT_WW_WIN_LEN);
      double w = 0.0;
      if (f > f_left && f <= f_center) {
        w = (f - f_left) / (f_center - f_left);
      } else if (f > f_center && f < f_right) {
        w = (f_right - f) / (f_right - f_center);
      }
      if (w > 0.0 && cursor < (uint16_t)(sizeof(mel_weights) / sizeof(mel_weights[0]))) {
        if (!started) {
          mel_bands[m].start_bin = (uint16_t)k;
          started = true;
        }
        mel_weights[cursor++] = (float)w;
        ++mel_bands[m].count;
      }
    }
  }
  tables_ready = true;
}

static void fft512(float re[ITERATE_KIT_WW_WIN_LEN], float im[ITERATE_KIT_WW_WIN_LEN]) {
  const int n = ITERATE_KIT_WW_WIN_LEN;
  /* Bit-reversal permutation */
  int j = 0;
  for (int i = 1; i < n; ++i) {
    int bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) {
      const float tr = re[i]; re[i] = re[j]; re[j] = tr;
      const float ti = im[i]; im[i] = im[j]; im[j] = ti;
    }
  }
  /* Radix-2 Cooley-Tukey butterflies */
  for (int len = 2; len <= n; len <<= 1) {
    const int half = len >> 1;
    const int step = n / len;
    for (int i = 0; i < n; i += len) {
      int tw = 0;
      for (int k = 0; k < half; ++k) {
        const float wr = fft_cos[tw];
        const float wi = fft_sin[tw];
        tw += step;
        const int u = i + k;
        const int v = u + half;
        const float vr = re[v] * wr - im[v] * wi;
        const float vi = re[v] * wi + im[v] * wr;
        re[v] = re[u] - vr;
        im[v] = im[u] - vi;
        re[u] += vr;
        im[u] += vi;
      }
    }
  }
}

void iterate_kit_ww_dsp_init(struct iterate_kit_ww_dsp *dsp) {
  init_tables();
  dsp->prev_sample = 0.0f;
  memset(dsp->overlap, 0, sizeof(dsp->overlap));
  for (int m = 0; m < ITERATE_KIT_WW_N_MELS; ++m) {
    dsp->ema[m] = -10.0f;
  }
}

void iterate_kit_ww_dsp_step(
    struct iterate_kit_ww_dsp *dsp,
    const int16_t samples[ITERATE_KIT_WW_HOP_LEN],
    float out_features[ITERATE_KIT_WW_N_MELS]) {
  const int overlap_len = ITERATE_KIT_WW_WIN_LEN - ITERATE_KIT_WW_HOP_LEN; /* 192 */
  float re[ITERATE_KIT_WW_WIN_LEN];
  float im[ITERATE_KIT_WW_WIN_LEN];
  float pre[ITERATE_KIT_WW_HOP_LEN];

  /* Pre-emphasis on new 320-sample hop */
  float prev = dsp->prev_sample;
  for (int i = 0; i < ITERATE_KIT_WW_HOP_LEN; ++i) {
    const float x = (float)samples[i] * (1.0f / 32768.0f);
    pre[i] = x - 0.97f * prev;
    prev = x;
  }
  dsp->prev_sample = prev;

  /* Assemble 512-sample windowed frame: [overlap(192) | pre(320)] */
  for (int i = 0; i < overlap_len; ++i) {
    re[i] = dsp->overlap[i] * hann_window[i];
    im[i] = 0.0f;
  }
  for (int i = 0; i < ITERATE_KIT_WW_HOP_LEN; ++i) {
    re[overlap_len + i] = pre[i] * hann_window[overlap_len + i];
    im[overlap_len + i] = 0.0f;
  }
  /* Keep last 192 samples of pre[] as next overlap */
  memcpy(dsp->overlap, pre + (ITERATE_KIT_WW_HOP_LEN - overlap_len),
      (size_t)overlap_len * sizeof(float));

  fft512(re, im);

  float power[ITERATE_KIT_WW_N_BINS];
  for (int k = 0; k < ITERATE_KIT_WW_N_BINS; ++k) {
    power[k] = re[k] * re[k] + im[k] * im[k];
  }

  /* Mel filterbank + log + causal EMA normalization */
  for (int m = 0; m < ITERATE_KIT_WW_N_MELS; ++m) {
    const struct mel_band *b = &mel_bands[m];
    float energy = 0.0f;
    for (uint16_t j = 0; j < b->count; ++j) {
      energy += power[b->start_bin + j] * mel_weights[b->weight_offset + j];
    }
    const float lm = logf(energy > 1e-6f ? energy : 1e-6f);
    dsp->ema[m] = 0.988f * dsp->ema[m] + 0.012f * lm;
    float f = (lm - dsp->ema[m]) * 0.25f;
    if (f < -3.0f) f = -3.0f;
    if (f > 3.0f) f = 3.0f;
    out_features[m] = f;
  }
}
