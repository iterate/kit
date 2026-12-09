#include "wake_word_tcn.h"

#include <math.h>
#include <string.h>

static int8_t quantize_i8(float val, float inv_scale, int lo, int hi) {
  const float scaled = val * inv_scale;
  int q = (int)(scaled >= 0.0f ? scaled + 0.5f : scaled - 0.5f);
  if (q < lo) q = lo;
  if (q > hi) q = hi;
  return (int8_t)q;
}

static float clamp_relu6(float x) {
  if (x <= 0.0f) return 0.0f;
  if (x >= 6.0f) return 6.0f;
  return x;
}

void iterate_kit_tcn_reset(struct iterate_kit_tcn_state *state) {
  memset(state, 0, sizeof(*state));
}

float iterate_kit_tcn_step(
    const struct iterate_kit_tcn_model *model,
    struct iterate_kit_tcn_state *state,
    const float features[ITERATE_KIT_TCN_IN_CHANNELS]) {
  const float in_scale = 3.0f / 127.0f;
  const float in_inv_scale = 127.0f / 3.0f;
  const float act_scale = 6.0f / 127.0f;
  const float act_inv_scale = 127.0f / 6.0f;

  int8_t x_q[ITERATE_KIT_TCN_IN_CHANNELS];
  for (int i = 0; i < ITERATE_KIT_TCN_IN_CHANNELS; ++i) {
    x_q[i] = quantize_i8(features[i], in_inv_scale, -127, 127);
  }

  /* Stem: pointwise 40 -> 48 + ReLU6 */
  int8_t h_q[ITERATE_KIT_TCN_CHANNELS];
  for (int oc = 0; oc < ITERATE_KIT_TCN_CHANNELS; ++oc) {
    const int8_t *w = model->stem_q + oc * ITERATE_KIT_TCN_IN_CHANNELS;
    int32_t acc = 0;
    for (int ic = 0; ic < ITERATE_KIT_TCN_IN_CHANNELS; ++ic) {
      acc += (int32_t)w[ic] * (int32_t)x_q[ic];
    }
    const float y = clamp_relu6((float)acc * (model->stem_s[oc] * in_scale) + model->stem_b[oc]);
    h_q[oc] = quantize_i8(y, act_inv_scale, 0, 127);
  }

  /* 5 Causal Dilated Depthwise-Separable Residual Blocks */
  size_t ring_offset = 0;
  for (int bi = 0; bi < ITERATE_KIT_TCN_BLOCKS; ++bi) {
    const struct iterate_kit_tcn_block_weights *blk = &model->blocks[bi];
    const int d = (int)blk->dilation;
    const int ring_len = (ITERATE_KIT_TCN_KERNEL - 1) * d + 1;
    int8_t *ring = state->rings + ring_offset * ITERATE_KIT_TCN_CHANNELS;
    ring_offset += (size_t)ring_len;

    const int pos = (int)state->ring_pos[bi];
    memcpy(ring + pos * ITERATE_KIT_TCN_CHANNELS, h_q, ITERATE_KIT_TCN_CHANNELS);

    int8_t dw_out_q[ITERATE_KIT_TCN_CHANNELS];
    for (int c = 0; c < ITERATE_KIT_TCN_CHANNELS; ++c) {
      const int8_t *w = blk->dw_q + c * ITERATE_KIT_TCN_KERNEL;
      int32_t acc = 0;
      for (int k = 0; k < ITERATE_KIT_TCN_KERNEL; ++k) {
        int idx = pos - (ITERATE_KIT_TCN_KERNEL - 1 - k) * d;
        while (idx < 0) idx += ring_len;
        acc += (int32_t)w[k] * (int32_t)ring[idx * ITERATE_KIT_TCN_CHANNELS + c];
      }
      const float y = clamp_relu6((float)acc * (blk->dw_s[c] * act_scale) + blk->dw_b[c]);
      dw_out_q[c] = quantize_i8(y, act_inv_scale, 0, 127);
    }
    state->ring_pos[bi] = (uint8_t)((pos + 1) % ring_len);

    int8_t next_h_q[ITERATE_KIT_TCN_CHANNELS];
    for (int oc = 0; oc < ITERATE_KIT_TCN_CHANNELS; ++oc) {
      const int8_t *w = blk->pw_q + oc * ITERATE_KIT_TCN_CHANNELS;
      int32_t acc = 0;
      for (int ic = 0; ic < ITERATE_KIT_TCN_CHANNELS; ++ic) {
        acc += (int32_t)w[ic] * (int32_t)dw_out_q[ic];
      }
      const float pw_out = (float)acc * (blk->pw_s[oc] * act_scale) + blk->pw_b[oc];
      const float res = (float)h_q[oc] * act_scale;
      next_h_q[oc] = quantize_i8(clamp_relu6(res + pw_out), act_inv_scale, 0, 127);
    }
    memcpy(h_q, next_h_q, ITERATE_KIT_TCN_CHANNELS);
  }

  /* Head: 48 -> 1 + sigmoid */
  int32_t head_acc = 0;
  for (int ic = 0; ic < ITERATE_KIT_TCN_CHANNELS; ++ic) {
    head_acc += (int32_t)model->head_q[ic] * (int32_t)h_q[ic];
  }
  float logit = (float)head_acc * (model->head_s * act_scale) + model->head_b;
  if (logit < -30.0f) logit = -30.0f;
  if (logit > 30.0f) logit = 30.0f;
  return 1.0f / (1.0f + expf(-logit));
}

bool iterate_kit_tcn_detect(
    const struct iterate_kit_tcn_model *model,
    struct iterate_kit_tcn_state *state,
    const float features[ITERATE_KIT_TCN_IN_CHANNELS],
    float threshold,
    uint8_t window_frames,
    float *out_frame_prob,
    float *out_smooth_prob) {
  if (window_frames == 0U) window_frames = model->default_window_frames;
  if (window_frames == 0U) window_frames = 1U;
  if (window_frames > ITERATE_KIT_TCN_MAX_WINDOW) window_frames = ITERATE_KIT_TCN_MAX_WINDOW;

  const float p = iterate_kit_tcn_step(model, state, features);
  state->prob_window[state->prob_pos] = p;
  state->prob_pos = (uint8_t)((state->prob_pos + 1U) % window_frames);
  if (state->prob_count < window_frames) ++state->prob_count;

  float sum = 0.0f;
  for (uint8_t i = 0; i < state->prob_count; ++i) sum += state->prob_window[i];
  const float smooth = sum / (float)state->prob_count;

  if (out_frame_prob != NULL) *out_frame_prob = p;
  if (out_smooth_prob != NULL) *out_smooth_prob = smooth;

  if (state->cooldown_frames > 0U) {
    --state->cooldown_frames;
    return false;
  }
  if (state->prob_count >= window_frames && smooth >= threshold) {
    state->cooldown_frames = 40U; /* 800 ms refractory period */
    return true;
  }
  return false;
}
