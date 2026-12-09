#include "iterate/kit/acoustic_rx.h"

#include <math.h>
#include <string.h>

enum {
  ACOUSTIC_PAYLOAD_BYTES = ITERATE_KIT_ACOUSTIC_RX_FRAME_BYTES,
  ACOUSTIC_ECC_BYTES = 24, /* 2 * (64 / 5) — matches ggwave getECCBytesForLength(64) */
  ACOUSTIC_TOTAL_BYTES = ACOUSTIC_PAYLOAD_BYTES + ACOUSTIC_ECC_BYTES, /* 88 */
  ACOUSTIC_TOTAL_TXS = (ACOUSTIC_TOTAL_BYTES + 2) / 3, /* 30 */
  ACOUSTIC_FREQ_START = 40, /* 40 * (24000 / 512) = 1875 Hz */
  ACOUSTIC_FFT_N = ITERATE_KIT_ACOUSTIC_RX_FFT_N, /* 512 */
  ACOUSTIC_FFT_HALF = ACOUSTIC_FFT_N / 2, /* 256 */
  ACOUSTIC_RING_FRAMES = ITERATE_KIT_ACOUSTIC_RX_RING_FRAMES, /* 272 */
};

/* ---------- In-place 512-pt real FFT via 256-pt radix-2 complex FFT ---------- */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static uint8_t bitrev8(uint8_t x) {
  x = (uint8_t)(((x & 0xf0U) >> 4U) | ((x & 0x0fU) << 4U));
  x = (uint8_t)(((x & 0xccU) >> 2U) | ((x & 0x33U) << 2U));
  return (uint8_t)(((x & 0xaaU) >> 1U) | ((x & 0x55U) << 1U));
}

/*
 * Computes bins 1..255 of a 512-point real FFT in-place:
 * On input, `buf[0..511]` holds 512 real samples (treated as 256 interleaved
 * complex pairs z[k] = x[2k] + j*x[2k+1]).
 * On output, `buf[2*k] = Re(X[k])`, `buf[2*k+1] = Im(X[k])` for k = 1..255.
 */
static void real_fft_512(float buf[ACOUSTIC_FFT_N]) {
  /* 1. Bit-reversal permutation on 256 complex elements */
  for (uint16_t i = 0U; i < ACOUSTIC_FFT_HALF; ++i) {
    const uint16_t j = (uint16_t)bitrev8((uint8_t)i);
    if (j > i) {
      const float tr = buf[2U * i];
      const float ti = buf[2U * i + 1U];
      buf[2U * i] = buf[2U * j];
      buf[2U * i + 1U] = buf[2U * j + 1U];
      buf[2U * j] = tr;
      buf[2U * j + 1U] = ti;
    }
  }

  /* 2. 256-pt Cooley-Tukey radix-2 DIT FFT */
  for (uint16_t len = 2U; len <= ACOUSTIC_FFT_HALF; len <<= 1U) {
    const uint16_t half = len >> 1U;
    const float theta = -2.0f * (float)M_PI / (float)len;
    const float wstep_r = cosf(theta);
    const float wstep_i = sinf(theta);
    for (uint16_t start = 0U; start < ACOUSTIC_FFT_HALF; start += len) {
      float wr = 1.0f;
      float wi = 0.0f;
      for (uint16_t k = 0U; k < half; ++k) {
        const uint16_t u = 2U * (start + k);
        const uint16_t v = 2U * (start + k + half);
        const float ur = buf[u];
        const float ui = buf[u + 1U];
        const float vr = buf[v] * wr - buf[v + 1U] * wi;
        const float vi = buf[v] * wi + buf[v + 1U] * wr;
        buf[u] = ur + vr;
        buf[u + 1U] = ui + vi;
        buf[v] = ur - vr;
        buf[v + 1U] = ui - vi;
        const float next_wr = wr * wstep_r - wi * wstep_i;
        wi = wr * wstep_i + wi * wstep_r;
        wr = next_wr;
      }
    }
  }

  /* 3. Unpack 256-pt complex FFT into 512-pt real FFT bins k = 1..255 */
  const float step = -2.0f * (float)M_PI / (float)ACOUSTIC_FFT_N;
  const float cr = cosf(step);
  const float ci = sinf(step);
  float wr = cr;
  float wi = ci;
  for (uint16_t k = 1U; k < ACOUSTIC_FFT_HALF / 2U; ++k) {
    const uint16_t nk = ACOUSTIC_FFT_HALF - k;
    const float zkr = buf[2U * k];
    const float zki = buf[2U * k + 1U];
    const float znr = buf[2U * nk];
    const float zni = buf[2U * nk + 1U];

    const float er = 0.5f * (zkr + znr);
    const float ei = 0.5f * (zki - zni);
    const float or_ = 0.5f * (zki + zni);
    const float oi = -0.5f * (zkr - znr);

    const float tr = wr * or_ - wi * oi;
    const float ti = wr * oi + wi * or_;

    buf[2U * k] = er + tr;
    buf[2U * k + 1U] = ei + ti;
    buf[2U * nk] = er - tr;
    buf[2U * nk + 1U] = -ei + ti;

    const float next_wr = wr * cr - wi * ci;
    wi = wr * ci + wi * cr;
    wr = next_wr;
  }
}

/* ---------- Pure-C99 GF(256) Reed-Solomon(88, 64) Decoder (0 heap) ---------- */
/* Matches ggwave's RS: primitive poly 0x11d, FCR = 0 (roots alpha^0..alpha^23). */

static uint8_t gf_mul(uint8_t a, uint8_t b) {
  uint8_t p = 0U;
  for (int i = 0; i < 8; ++i) {
    if ((b & 1U) != 0U) p ^= a;
    const uint8_t hi = (uint8_t)(a & 0x80U);
    a = (uint8_t)(a << 1U);
    if (hi != 0U) a ^= 0x1dU;
    b >>= 1U;
  }
  return p;
}

static uint8_t gf_pow(uint8_t a, int exp) {
  uint8_t res = 1U;
  int e = exp % 255;
  if (e < 0) e += 255;
  while (e > 0) {
    if ((e & 1) != 0) res = gf_mul(res, a);
    a = gf_mul(a, a);
    e >>= 1;
  }
  return res;
}

static uint8_t gf_inv(uint8_t a) {
  return gf_pow(a, 254);
}

static uint8_t gf_poly_eval_msb(const uint8_t *poly, int len, uint8_t x) {
  uint8_t y = poly[0];
  for (int i = 1; i < len; ++i) {
    y = (uint8_t)(gf_mul(y, x) ^ poly[i]);
  }
  return y;
}

static bool rs88_64_decode(const uint8_t received[ACOUSTIC_TOTAL_BYTES],
                           uint8_t out[ACOUSTIC_PAYLOAD_BYTES]) {
  uint8_t msg[ACOUSTIC_TOTAL_BYTES];
  uint8_t synd[ACOUSTIC_ECC_BYTES];
  uint8_t all_zero = 0U;

  memcpy(msg, received, ACOUSTIC_TOTAL_BYTES);

  /* 1. Compute syndromes S[i] = msg(alpha^i) for i = 0..23 */
  for (int i = 0; i < ACOUSTIC_ECC_BYTES; ++i) {
    synd[i] = gf_poly_eval_msb(msg, ACOUSTIC_TOTAL_BYTES, gf_pow(2U, i));
    all_zero |= synd[i];
  }
  if (all_zero == 0U) {
    memcpy(out, msg, ACOUSTIC_PAYLOAD_BYTES);
    return true;
  }

  /* 2. Berlekamp-Massey for error locator polynomial C(x) = 1 + c1*x + ... + cL*x^L */
  uint8_t C[ACOUSTIC_ECC_BYTES + 1];
  uint8_t B[ACOUSTIC_ECC_BYTES + 1];
  uint8_t T[ACOUSTIC_ECC_BYTES + 1];
  memset(C, 0, sizeof(C));
  memset(B, 0, sizeof(B));
  C[0] = 1U;
  B[0] = 1U;
  int L = 0;
  int m = 1;
  uint8_t b = 1U;

  for (int n = 0; n < ACOUSTIC_ECC_BYTES; ++n) {
    uint8_t d = synd[n];
    for (int i = 1; i <= L; ++i) {
      d ^= gf_mul(C[i], synd[n - i]);
    }
    if (d == 0U) {
      m++;
    } else {
      memcpy(T, C, sizeof(C));
      const uint8_t coef = gf_mul(d, gf_inv(b));
      for (int i = 0; i + m <= ACOUSTIC_ECC_BYTES; ++i) {
        if (B[i] != 0U) {
          C[i + m] ^= gf_mul(coef, B[i]);
        }
      }
      if (2 * L <= n) {
        L = n + 1 - L;
        memcpy(B, T, sizeof(B));
        b = d;
        m = 1;
      } else {
        m++;
      }
    }
  }

  if (L == 0 || L > ACOUSTIC_ECC_BYTES / 2) {
    return false;
  }

  /* 3. Chien search: find error positions p in 0..87 where X_j = alpha^(87-p), C(X_j^-1) == 0 */
  int err_pos[ACOUSTIC_ECC_BYTES / 2];
  int err_cnt = 0;
  for (int p = 0; p < ACOUSTIC_TOTAL_BYTES; ++p) {
    const int deg = ACOUSTIC_TOTAL_BYTES - 1 - p;
    const uint8_t x_inv = gf_pow(2U, 255 - deg);
    uint8_t eval = C[0];
    uint8_t xp = x_inv;
    for (int i = 1; i <= L; ++i) {
      eval ^= gf_mul(C[i], xp);
      xp = gf_mul(xp, x_inv);
    }
    if (eval == 0U) {
      if (err_cnt >= ACOUSTIC_ECC_BYTES / 2) return false;
      err_pos[err_cnt++] = p;
    }
  }
  if (err_cnt != L) {
    return false;
  }

  /* 4. Error evaluator polynomial Omega(x) = (S(x) * C(x)) mod x^(2t) */
  uint8_t omega[ACOUSTIC_ECC_BYTES];
  memset(omega, 0, sizeof(omega));
  for (int i = 0; i < ACOUSTIC_ECC_BYTES; ++i) {
    uint8_t acc = 0U;
    for (int j = 0; j <= L && j <= i; ++j) {
      acc ^= gf_mul(C[j], synd[i - j]);
    }
    omega[i] = acc;
  }

  /* 5. Forney's algorithm (FCR = 0): e_k = X_k * Omega(X_k^-1) / C'(X_k^-1) */
  for (int k = 0; k < err_cnt; ++k) {
    const int deg = ACOUSTIC_TOTAL_BYTES - 1 - err_pos[k];
    const uint8_t x_k = gf_pow(2U, deg);
    const uint8_t x_inv = gf_pow(2U, 255 - deg);

    uint8_t num = 0U;
    uint8_t xp = 1U;
    for (int i = 0; i < ACOUSTIC_ECC_BYTES; ++i) {
      num ^= gf_mul(omega[i], xp);
      xp = gf_mul(xp, x_inv);
    }

    uint8_t den = 0U;
    xp = 1U;
    for (int i = 1; i <= L; i += 2) {
      den ^= gf_mul(C[i], xp);
      xp = gf_mul(xp, gf_mul(x_inv, x_inv));
    }
    if (den == 0U) return false;

    const uint8_t err_mag = gf_mul(x_k, gf_mul(num, gf_inv(den)));
    msg[err_pos[k]] ^= err_mag;
  }

  /* 6. Verify all syndromes are now zero */
  for (int i = 0; i < ACOUSTIC_ECC_BYTES; ++i) {
    if (gf_poly_eval_msb(msg, ACOUSTIC_TOTAL_BYTES, gf_pow(2U, i)) != 0U) {
      return false;
    }
  }
  memcpy(out, msg, ACOUSTIC_PAYLOAD_BYTES);
  return true;
}

/* ---------- Tone extraction & fixed-64B protocol decoder ---------- */

static uint8_t argmax_band(const float *fft_buf, int base_bin, float *out_snr) {
  uint8_t best = 0U;
  const float r0 = fft_buf[2 * base_bin];
  const float i0 = fft_buf[2 * base_bin + 1];
  float best_mag = r0 * r0 + i0 * i0;
  float sum_mag = best_mag;
  for (int b = 1; b < 16; ++b) {
    const int idx = 2 * (base_bin + b);
    const float r = fft_buf[idx];
    const float im = fft_buf[idx + 1];
    const float mag = r * r + im * im;
    sum_mag += mag;
    if (best_mag <= mag) {
      best_mag = mag;
      best = (uint8_t)b;
    }
  }
  if (out_snr != NULL) {
    const float mean_mag = (sum_mag - best_mag) / 15.0f;
    *out_snr = mean_mag > 1e-12f ? (best_mag / mean_mag) : 0.0f;
  }
  return best;
}

static bool probe_latest_symbol(const struct iterate_kit_acoustic_rx *rx, int frames_per_tx) {
  int idx = (int)rx->head - frames_per_tx;
  if (idx < 0) idx += ACOUSTIC_RING_FRAMES;
  uint8_t votes[6][16];
  memset(votes, 0, sizeof(votes));
  for (int f = 0; f < frames_per_tx; ++f) {
    const uint8_t *s = rx->ring[idx];
    votes[0][s[0] & 0x0fU]++;
    votes[1][s[0] >> 4U]++;
    votes[2][s[1] & 0x0fU]++;
    votes[3][s[1] >> 4U]++;
    votes[4][s[2] & 0x0fU]++;
    votes[5][s[2] >> 4U]++;
    if (++idx == ACOUSTIC_RING_FRAMES) idx = 0;
  }
  const int half = frames_per_tx / 2;
  int consistent = 0;
  for (int t = 0; t < 6; ++t) {
    for (int b = 0; b < 16; ++b) {
      if ((int)votes[t][b] >= half) {
        consistent++;
        break;
      }
    }
  }
  return consistent >= 3;
}

static bool try_decode_protocol(
    struct iterate_kit_acoustic_rx *rx,
    int frames_per_tx,
    uint8_t out_frame[ITERATE_KIT_ACOUSTIC_RX_FRAME_BYTES]) {
  if (!probe_latest_symbol(rx, frames_per_tx)) {
    return false;
  }

  const int span = ACOUSTIC_TOTAL_TXS * frames_per_tx;
  int start = (int)rx->head - span;
  if (start < 0) start += ACOUSTIC_RING_FRAMES;

  const int half = frames_per_tx / 2;
  uint8_t encoded[ACOUSTIC_TOTAL_BYTES];
  int needed = 0;
  int detected = 0;

  for (int k = 0; k < ACOUSTIC_TOTAL_TXS; ++k) {
    uint8_t votes[6][16];
    memset(votes, 0, sizeof(votes));
    int idx = start + k * frames_per_tx;
    if (idx >= ACOUSTIC_RING_FRAMES) idx -= ACOUSTIC_RING_FRAMES;

    for (int f = 0; f < frames_per_tx; ++f) {
      const uint8_t *s = rx->ring[idx];
      votes[0][s[0] & 0x0fU]++;
      votes[1][s[0] >> 4U]++;
      votes[2][s[1] & 0x0fU]++;
      votes[3][s[1] >> 4U]++;
      votes[4][s[2] & 0x0fU]++;
      votes[5][s[2] >> 4U]++;
      if (++idx == ACOUSTIC_RING_FRAMES) idx = 0;
    }

    for (int j = 0; j < 3; ++j) {
      const int byte_idx = k * 3 + j;
      if (byte_idx >= ACOUSTIC_TOTAL_BYTES) break;
      needed += 2;
      uint8_t lo = 0U, hi = 0U;
      uint8_t lo_v = 0U, hi_v = 0U;
      for (int b = 0; b < 16; ++b) {
        if (votes[2 * j][b] > lo_v) {
          lo_v = votes[2 * j][b];
          lo = (uint8_t)b;
        }
        if (votes[2 * j + 1][b] > hi_v) {
          hi_v = votes[2 * j + 1][b];
          hi = (uint8_t)b;
        }
      }
      if ((int)lo_v >= half) detected++;
      if ((int)hi_v >= half) detected++;
      encoded[byte_idx] = (uint8_t)(lo | (uint8_t)(hi << 4U));
    }

    if ((needed - detected) > (ACOUSTIC_TOTAL_BYTES * 2 / 3)) {
      return false;
    }
  }

  const uint8_t pct = needed > 0 ? (uint8_t)((detected * 100) / needed) : 0U;
  if (pct > rx->last_best_detected_pct) {
    rx->last_best_detected_pct = pct;
  }
  if (detected * 100 < needed * 65) {
    return false;
  }
  rx->rs_attempts++;
  if (!rs88_64_decode(encoded, out_frame)) {
    rx->rs_failures++;
    return false;
  }
  /* Reject the trivial all-zero RS codeword (can falsely match zero-padded
   * tails of a slower protocol at half the symbol rate). */
  for (int i = 0; i < ITERATE_KIT_ACOUSTIC_RX_FRAME_BYTES; ++i) {
    if (out_frame[i] != 0U) {
      return true;
    }
  }
  return false;
}

static bool process_frame_24k(
    struct iterate_kit_acoustic_rx *rx,
    const int16_t frame24[ACOUSTIC_FFT_N],
    uint8_t out_frame[ITERATE_KIT_ACOUSTIC_RX_FRAME_BYTES]) {
  float fft_buf[ACOUSTIC_FFT_N];
  const float inv_n = 2.0f * (float)M_PI / (float)ACOUSTIC_FFT_N;
  const float inv_scale = 0.5f / 32768.0f;
  uint16_t peak_pcm = 0U;
  for (int i = 0; i < ACOUSTIC_FFT_N; ++i) {
    const int32_t s = (int32_t)frame24[i];
    const uint16_t a = (uint16_t)(s < 0 ? -s : s);
    if (a > peak_pcm) peak_pcm = a;
    const float w = (1.0f - cosf(inv_n * (float)i)) * inv_scale;
    fft_buf[i] = (float)frame24[i] * w;
  }
  rx->last_peak_pcm = peak_pcm;

  real_fft_512(fft_buf);

  uint8_t *slot = rx->ring[rx->head];
  uint8_t tonal = 0U;
  float snr_sum = 0.0f;
  for (int pair = 0; pair < 3; ++pair) {
    float snr_lo = 0.0f;
    float snr_hi = 0.0f;
    const uint8_t lo = argmax_band(fft_buf, ACOUSTIC_FREQ_START + (pair * 2 + 0) * 16, &snr_lo);
    const uint8_t hi = argmax_band(fft_buf, ACOUSTIC_FREQ_START + (pair * 2 + 1) * 16, &snr_hi);
    slot[pair] = (uint8_t)(lo | (uint8_t)(hi << 4U));
    rx->last_bins[pair * 2 + 0] = lo;
    rx->last_bins[pair * 2 + 1] = hi;
    snr_sum += snr_lo + snr_hi;
    if (snr_lo >= 12.0f) tonal++;
    if (snr_hi >= 12.0f) tonal++;
  }
  rx->tonal_bands = tonal;
  const float avg_snr = snr_sum / 6.0f;
  rx->last_band_snr_x10 = (uint16_t)(avg_snr > 6000.0f ? 60000.0f : avg_snr * 10.0f);

  const uint16_t cur_slot = rx->head;
  rx->head = (uint16_t)((rx->head + 1U == ACOUSTIC_RING_FRAMES) ? 0U : (rx->head + 1U));
  if (rx->frames_seen < ACOUSTIC_RING_FRAMES) {
    rx->frames_seen++;
  }

  uint8_t matches = 0U;
  if (rx->frames_seen >= 2U) {
    const uint16_t prev = (uint16_t)(cur_slot == 0U ? (ACOUSTIC_RING_FRAMES - 1U) : (cur_slot - 1U));
    for (int p = 0; p < 3; ++p) {
      const uint8_t diff = (uint8_t)(rx->ring[cur_slot][p] ^ rx->ring[prev][p]);
      if ((diff & 0x0fU) == 0U) matches++;
      if ((diff & 0xf0U) == 0U) matches++;
    }
  }
  rx->coherent_bands = matches;
  if (peak_pcm >= 150U && tonal >= 3U && matches >= 3U) {
    if (rx->signal_streak < 255U) rx->signal_streak++;
    if (rx->signal_streak >= 3U) {
      rx->hearing_signal = true;
      rx->signal_hold_frames = 22U; /* ~470 ms hold so LED stays smooth between symbols */
    }
  } else {
    rx->signal_streak = 0U;
    if (rx->signal_hold_frames > 0U) {
      rx->signal_hold_frames--;
      if (rx->signal_hold_frames == 0U) {
        rx->hearing_signal = false;
      }
    }
  }

  if ((rx->head & 1U) != 0U) {
    return false;
  }

  if (rx->frames_seen >= 2U && matches < 2U) {
    return false;
  }

  static const int protocols[3] = {6, 9, 3};
  for (int p = 0; p < 3; ++p) {
    const int fpt = protocols[p];
    if ((int)rx->frames_seen < ACOUSTIC_TOTAL_TXS * fpt) continue;
    if (try_decode_protocol(rx, fpt, out_frame)) {
      rx->frames_seen = 0U;
      return true;
    }
  }
  return false;
}

static bool push_sample_24k(
    struct iterate_kit_acoustic_rx *rx,
    int16_t sample,
    uint8_t out_frame[ITERATE_KIT_ACOUSTIC_RX_FRAME_BYTES]) {
  rx->pcm24[rx->pcm24_fill++] = sample;
  if (rx->pcm24_fill < ACOUSTIC_FFT_N) {
    return false;
  }
  rx->pcm24_fill = 0U;
  return process_frame_24k(rx, rx->pcm24, out_frame);
}

bool iterate_kit_acoustic_rx_init(
    struct iterate_kit_acoustic_rx *rx, uint32_t sample_rate_hz) {
  if (rx == NULL || (sample_rate_hz != 16000U && sample_rate_hz != 24000U)) {
    return false;
  }
  memset(rx, 0, sizeof(*rx));
  rx->sample_rate_hz = sample_rate_hz;
  return true;
}

void iterate_kit_acoustic_rx_reset(struct iterate_kit_acoustic_rx *rx) {
  if (rx == NULL) return;
  const uint32_t rate = rx->sample_rate_hz;
  memset(rx, 0, sizeof(*rx));
  rx->sample_rate_hz = rate;
}

bool iterate_kit_acoustic_rx_feed_pcm16(
    struct iterate_kit_acoustic_rx *rx,
    const int16_t *samples,
    size_t sample_count,
    uint8_t out_frame[ITERATE_KIT_ACOUSTIC_RX_FRAME_BYTES]) {
  if (rx == NULL || samples == NULL || out_frame == NULL) {
    return false;
  }
  bool decoded = false;
  if (rx->sample_rate_hz == 24000U) {
    for (size_t i = 0U; i < sample_count; ++i) {
      if (push_sample_24k(rx, samples[i], out_frame)) {
        decoded = true;
      }
    }
    return decoded;
  }

  /* Exact 2:3 linear upsampler (16 kHz -> 24 kHz). */
  for (size_t i = 0U; i < sample_count; ++i) {
    const int16_t cur = samples[i];
    if (rx->upsample_phase == 0U) {
      const int16_t y2 = (int16_t)(((int32_t)rx->prev_sample * 2 + (int32_t)cur) / 3);
      rx->prev_sample = cur;
      rx->upsample_phase = 1U;
      if (push_sample_24k(rx, y2, out_frame)) decoded = true;
      if (push_sample_24k(rx, cur, out_frame)) decoded = true;
    } else {
      const int16_t y1 = (int16_t)(((int32_t)rx->prev_sample + (int32_t)cur * 2) / 3);
      rx->prev_sample = cur;
      rx->upsample_phase = 0U;
      if (push_sample_24k(rx, y1, out_frame)) decoded = true;
    }
  }
  return decoded;
}
