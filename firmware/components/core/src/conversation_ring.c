#include "iterate/kit/conversation_ring.h"

#include <math.h>
#include <stddef.h>

/* An eight-octave display range, with a fixed codec-noise floor just above
 * quiet room ambient (~60-90) so speech pulses vividly while silence stays calm. */
static float audio_level(uint32_t peak) {
  if (peak <= 96U) return 0.0f;
  if (peak >= 24576U) return 1.0f;
  return log2f((float)peak / 96.0f) / 8.0f;
}

static float follow(float value, float target, float elapsed_ms) {
  const float time_ms = target > value ? 35.0f : 260.0f;
  return value + (target - value) * (elapsed_ms / (time_ms + elapsed_ms));
}

static uint8_t clamp_u8(float value) {
  if (value <= 0.0f) return 0U;
  if (value >= 255.0f) return 255U;
  return (uint8_t)(value + 0.5f);
}

void iterate_kit_conversation_ring_animate(
    struct iterate_kit_conversation_ring *animation,
    const struct iterate_kit_conversation_visual_state *state,
    uint32_t now_ms,
    struct iterate_kit_rgb8 pixels[ITERATE_KIT_CONVERSATION_LIGHT_COUNT]) {
  if (animation == NULL || pixels == NULL) return;
  const uint32_t elapsed = animation->initialized
      ? now_ms - animation->updated_at_ms : 50U;
  animation->initialized = true;
  animation->updated_at_ms = now_ms;
  /* A paused app must not replay old animation history on its return. */
  const float dt = (float)(elapsed > 1000U ? 1000U : elapsed);

  if (state == NULL || state->media_failed || state->microphone_muted ||
      state->restart_armed) {
    animation->microphone = 0.0f;
    animation->speaker = 0.0f;
    animation->presence = 0.0f;
    struct iterate_kit_rgb8 colour = {0U, 0U, 0U};
    if (state != NULL) {
      if (state->media_failed) {
        /* 5) Terminal error: unmistakable 1 Hz crimson pulse (distinct from
         * steady dim red hardware mic mute). */
        const float err_phase = (float)(now_ms % 1000U) * (6.2831853f / 1000.0f);
        const float pulse = 0.5f - 0.5f * cosf(err_phase);
        colour = (struct iterate_kit_rgb8){
          clamp_u8(10.0f + 28.0f * pulse),
          clamp_u8(1.0f * pulse),
          0U,
        };
      } else if (state->microphone_muted) {
        colour = (struct iterate_kit_rgb8){5U, 0U, 0U};
      } else {
        colour = (struct iterate_kit_rgb8){14U, 0U, 10U};
      }
    }
    for (uint8_t i = 0U; i < ITERATE_KIT_CONVERSATION_LIGHT_COUNT; ++i) pixels[i] = colour;
    return;
  }

  /* Celebratory green flash: valid acoustic provisioning payload decoded & saved! */
  if (state->provisioning_success) {
    animation->microphone = 0.0f;
    animation->speaker = 0.0f;
    animation->presence = 0.0f;
    const float phase = (float)(now_ms % 280U) * (6.2831853f / 280.0f);
    const float flash = 0.25f + 0.75f * (0.5f - 0.5f * cosf(phase));
    const struct iterate_kit_rgb8 colour = {
      0U,
      clamp_u8(12.0f + 56.0f * flash),
      clamp_u8(4.0f + 14.0f * flash),
    };
    for (uint8_t i = 0U; i < ITERATE_KIT_CONVERSATION_LIGHT_COUNT; ++i) {
      pixels[i] = colour;
    }
    return;
  }

  /* Actively hearing acoustic provisioning tones: exciting fast counter-rotating
   * electric magenta / cyan / gold shimmer wave so the user immediately sees
   * the board locked onto the setup sound. */
  if (state->provisioning_receiving) {
    animation->microphone = 0.0f;
    animation->speaker = 0.0f;
    animation->presence = 0.0f;
    const float cw = (float)(now_ms % 550U) * (6.2831853f / 550.0f);
    const float ccw = -(float)(now_ms % 750U) * (6.2831853f / 750.0f);
    const float shimmer = 0.7f + 0.3f * sinf((float)(now_ms % 260U) * (6.2831853f / 260.0f));
    for (uint8_t i = 0U; i < ITERATE_KIT_CONVERSATION_LIGHT_COUNT; ++i) {
      const float angle = (float)i * (6.2831853f / 12.0f);
      const float w1 = 0.5f + 0.5f * cosf(2.0f * (angle - cw));
      const float w2 = 0.5f + 0.5f * cosf(3.0f * (angle - ccw));
      const float peak1 = w1 * w1;
      const float peak2 = w2 * w2;
      pixels[i] = (struct iterate_kit_rgb8){
        clamp_u8((4.0f + 54.0f * peak1 + 14.0f * peak2) * shimmer),
        clamp_u8((4.0f + 48.0f * peak2 + 12.0f * peak1) * shimmer),
        clamp_u8((12.0f + 56.0f * (peak1 * 0.6f + peak2 * 0.6f)) * shimmer),
      };
    }
    return;
  }

  /* Acoustic provisioning listening: unmistakable deep royal-blue whole-ring
   * breathing pulse (~0.7 Hz, pure blue with zero red — distinct from comets,
   * emerald ringing arcs, and crimson fault pulse). */
  if (state->provisioning_listening) {
    animation->microphone = 0.0f;
    animation->speaker = 0.0f;
    animation->presence = 0.0f;
    const float phase = (float)(now_ms % 1400U) * (6.2831853f / 1400.0f);
    const float pulse = 0.5f - 0.5f * cosf(phase);
    const struct iterate_kit_rgb8 colour = {
      0U,
      clamp_u8(2.0f + 6.0f * pulse),
      clamp_u8(10.0f + 38.0f * pulse),
    };
    for (uint8_t i = 0U; i < ITERATE_KIT_CONVERSATION_LIGHT_COUNT; ++i) {
      pixels[i] = colour;
    }
    return;
  }

  /* Incoming call ringing: unmistakable dual bright cyan-emerald rotating arcs pulsing at 2 Hz. */
  if (state->ringing) {
    animation->microphone = 0.0f;
    animation->speaker = 0.0f;
    animation->presence = 0.0f;
    const float head = (float)(now_ms % 900U) * (6.2831853f / 900.0f);
    const float pulse = 0.45f + 0.55f * (0.5f - 0.5f * cosf((float)(now_ms % 500U) * (6.2831853f / 500.0f)));
    for (uint8_t i = 0U; i < ITERATE_KIT_CONVERSATION_LIGHT_COUNT; ++i) {
      const float angle = (float)i * (6.2831853f / 12.0f);
      const float arc = 0.5f + 0.5f * cosf(2.0f * (angle - head));
      const float glow = arc * arc * pulse;
      pixels[i] = (struct iterate_kit_rgb8){
        clamp_u8(2.0f + 4.0f * glow),
        clamp_u8(6.0f + 46.0f * glow),
        clamp_u8(8.0f + 34.0f * glow),
      };
    }
    return;
  }

  const bool listening = state->microphone_listening;
  const bool active = listening || state->conversation_active;
  const bool ready = state->network == ITERATE_KIT_NETWORK_CONNECTED &&
      state->media_ready && state->reach >= ITERATE_KIT_REACH_API;

  /* 1) Booting / connecting to Wi-Fi: warm amber rotating comet.
   * 2) Connected to Wi-Fi, connecting to iterate: cool cyan/blue rotating comet. */
  if (!ready && !active) {
    animation->microphone = 0.0f;
    animation->speaker = 0.0f;
    animation->presence = 0.0f;
    const uint32_t period_ms = state->wifi_connected ? 1400U : 1600U;
    const float head = (float)(now_ms % period_ms) * (6.2831853f / (float)period_ms);
    for (uint8_t i = 0U; i < ITERATE_KIT_CONVERSATION_LIGHT_COUNT; ++i) {
      const float angle = (float)i * (6.2831853f / 12.0f);
      const float lobe = 0.5f + 0.5f * cosf(angle - head);
      const float comet = lobe * lobe * lobe;
      if (state->wifi_connected) {
        /* Cool cyan/blue comet: Wi-Fi is up, connecting to iterate. */
        pixels[i] = (struct iterate_kit_rgb8){
          clamp_u8(1.0f + 2.0f * comet),
          clamp_u8(3.0f + 16.0f * comet),
          clamp_u8(6.0f + 26.0f * comet),
        };
      } else {
        /* Warm amber comet: booting / searching for Wi-Fi. */
        pixels[i] = (struct iterate_kit_rgb8){
          clamp_u8(3.0f + 24.0f * comet),
          clamp_u8(1.0f + 10.0f * comet),
          0U,
        };
      }
    }
    return;
  }

  /* Closing capture removes its indication immediately, including its decay.
   * Speaker history is likewise scoped to the current activation. */
  animation->microphone = listening
      ? follow(animation->microphone, audio_level(state->microphone_peak), dt) : 0.0f;
  animation->speaker = state->conversation_active
      ? follow(animation->speaker, audio_level(state->speaker_peak), dt) : 0.0f;
  animation->presence = listening
      ? follow(animation->presence, 1.0f, dt) : 0.0f;

  /* 3) Connected to iterate (idle): calm, still faint white ring (3,3,3).
   * 4) On a call & listening: full-ring emerald/sea-green amplitude-reactive
   *    pulse driven by AEC-cancelled mic pickup, plus blue-violet speaker glow. */
  const float phase = (float)(now_ms % 5000U) * (6.2831853f / 5000.0f);
  const float breath = 0.5f - 0.5f * cosf(phase);
  const float presence = listening && animation->presence < 0.4f
      ? 0.4f : animation->presence;
  const float base = 3.0f + presence * (3.0f + 2.0f * breath);
  const float mic = animation->microphone;
  const float speaker = animation->speaker;

  for (uint8_t i = 0U; i < ITERATE_KIT_CONVERSATION_LIGHT_COUNT; ++i) {
    const float angle = (float)i * (6.2831853f / 12.0f);
    /* Broad opposed pools plus full-ring mic pulse so speaking lights the
     * whole ring vividly in emerald/sea-green while keeping direction legible. */
    const float lobe = 0.5f + 0.5f * cosf(angle);
    const float mic_glow = mic * (0.55f + 0.45f * lobe * lobe);
    const float speaker_glow = speaker * (0.25f + 0.75f * (1.0f - lobe) * (1.0f - lobe));
    float red = base + 2.0f * mic_glow + 14.0f * speaker_glow;
    float green = base + 2.0f * presence + 26.0f * mic_glow + 8.0f * speaker_glow;
    float blue = base + 1.0f * presence + 12.0f * mic_glow + 32.0f * speaker_glow;
    if (!ready) {
      /* Gentle amber/cyan beneath active capture while call is still connecting. */
      const float pulse = 2.0f + 2.0f * breath;
      if (state->wifi_connected) {
        green += pulse * 0.5f;
        blue += pulse;
      } else {
        red += pulse;
        green += pulse * 0.35f;
      }
    }
    if (red > 48.0f) red = 48.0f;
    if (green > 48.0f) green = 48.0f;
    if (blue > 48.0f) blue = 48.0f;
    pixels[i] = (struct iterate_kit_rgb8){
      clamp_u8(red), clamp_u8(green), clamp_u8(blue),
    };
  }
}
