#ifndef ITERATE_KIT_WAKE_WORD_TCN_H
#define ITERATE_KIT_WAKE_WORD_TCN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  ITERATE_KIT_TCN_IN_CHANNELS = 40,
  ITERATE_KIT_TCN_CHANNELS = 64,
  ITERATE_KIT_TCN_KERNEL = 5,
  ITERATE_KIT_TCN_BLOCKS = 5,
  /* Ring lengths: (K-1)*d + 1 for d in {1, 2, 4, 8, 8} => 5, 9, 17, 33, 33 = 97 frames */
  ITERATE_KIT_TCN_TOTAL_RING_FRAMES = 97,
  ITERATE_KIT_TCN_MAX_WINDOW = 16,
};

struct iterate_kit_tcn_block_weights {
  uint8_t dilation;
  const int8_t *dw_q;   /* [CHANNELS * KERNEL] */
  const float *dw_s;    /* [CHANNELS] */
  const float *dw_b;    /* [CHANNELS] */
  const int8_t *pw_q;   /* [CHANNELS * CHANNELS] */
  const float *pw_s;    /* [CHANNELS] */
  const float *pw_b;    /* [CHANNELS] */
};

struct iterate_kit_tcn_model {
  const char *name;
  float default_threshold;
  uint8_t default_window_frames;
  const int8_t *stem_q; /* [CHANNELS * IN_CHANNELS] */
  const float *stem_s;  /* [CHANNELS] */
  const float *stem_b;  /* [CHANNELS] */
  struct iterate_kit_tcn_block_weights blocks[ITERATE_KIT_TCN_BLOCKS];
  const int8_t *head_q; /* [CHANNELS] */
  float head_s;
  float head_b;
};

struct iterate_kit_tcn_state {
  int8_t rings[ITERATE_KIT_TCN_TOTAL_RING_FRAMES * ITERATE_KIT_TCN_CHANNELS];
  uint8_t ring_pos[ITERATE_KIT_TCN_BLOCKS];
  float prob_window[ITERATE_KIT_TCN_MAX_WINDOW];
  uint8_t prob_pos;
  uint8_t prob_count;
  uint8_t cooldown_frames;
};

void iterate_kit_tcn_reset(struct iterate_kit_tcn_state *state);

/** Run one 20 ms feature frame through the INT8 streaming TCN. Returns frame probability [0, 1]. */
float iterate_kit_tcn_step(
    const struct iterate_kit_tcn_model *model,
    struct iterate_kit_tcn_state *state,
    const float features[ITERATE_KIT_TCN_IN_CHANNELS]);

/** Sliding-window smoothed probability + trigger detector with refractory cooldown. */
bool iterate_kit_tcn_detect(
    const struct iterate_kit_tcn_model *model,
    struct iterate_kit_tcn_state *state,
    const float features[ITERATE_KIT_TCN_IN_CHANNELS],
    float threshold,
    uint8_t window_frames,
    float *out_frame_prob,
    float *out_smooth_prob);

#ifdef __cplusplus
}
#endif
#endif
