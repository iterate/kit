#include "iterate/kit/audio_player.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

struct recorder {
  int flushes;
  uint8_t pcm[4096];
  size_t pcm_len;
};

static void rec_flush(void *ctx) {
  struct recorder *r = ctx;
  ++r->flushes;
}

static void rec_emit(void *ctx, const uint8_t *pcm, size_t bytes) {
  struct recorder *r = ctx;
  assert((bytes & 1U) == 0U);
  assert(r->pcm_len + bytes <= sizeof(r->pcm));
  memcpy(r->pcm + r->pcm_len, pcm, bytes);
  r->pcm_len += bytes;
}

static void url_allowlist_checks_scheme_and_host(void) {
  assert(iterate_kit_audio_url_allowed("https://iterate.com/a.wav", NULL));
  assert(iterate_kit_audio_url_allowed("https://k.iterate.com/assets/chime.wav", NULL));
  assert(iterate_kit_audio_url_allowed("https://CDN.ITERATE.COM:443/x.adpcm", NULL));
  assert(iterate_kit_audio_url_allowed(
      "https://iterate.templestein.family/tts/123.wav",
      "iterate.templestein.family"));
  assert(iterate_kit_audio_url_allowed(
      "https://iterate.templestein.family:8443/tts/123.wav",
      "iterate.templestein.family:443"));

  /* Reject non-HTTPS, spoofed hosts, userinfo, and whitespace. */
  assert(!iterate_kit_audio_url_allowed("http://k.iterate.com/a.wav", NULL));
  assert(!iterate_kit_audio_url_allowed("https://evil-iterate.com/a.wav", NULL));
  assert(!iterate_kit_audio_url_allowed("https://iterate.com.evil.org/a.wav", NULL));
  assert(!iterate_kit_audio_url_allowed("https://iterate.com@evil.org/a.wav", NULL));
  assert(!iterate_kit_audio_url_allowed("https://k.iterate.com/a b.wav", NULL));
  assert(!iterate_kit_audio_url_allowed("https://other.family/tts/1.wav", "iterate.templestein.family"));
  assert(!iterate_kit_audio_url_allowed(NULL, NULL));
}

static void wav_streaming_parses_headers_and_skips_extra_chunks(void) {
  /* Build a 16 kHz mono PCM16 WAV with a JUNK chunk before data. */
  static const uint8_t wav[] = {
      'R', 'I', 'F', 'F', 0xFF, 0xFF, 0xFF, 0xFF, 'W', 'A', 'V', 'E',
      'J', 'U', 'N', 'K', 4, 0, 0, 0, 1, 2, 3, 4,
      'f', 'm', 't', ' ', 16, 0, 0, 0,
      1, 0,             /* PCM */
      1, 0,             /* mono */
      0x80, 0x3E, 0, 0, /* 16000 Hz */
      0x00, 0x7D, 0, 0, /* byte rate 32000 */
      2, 0,             /* block align */
      16, 0,            /* 16-bit */
      'd', 'a', 't', 'a', 0xFF, 0xFF, 0xFF, 0xFF, /* streamed unknown length */
      0x11, 0x22, 0x33, 0x44, 0x55, 0x66,
  };

  struct iterate_kit_audio_player player;
  struct recorder rec = {0};
  const struct iterate_kit_audio_player_sink sink = {&rec, rec_flush, rec_emit};
  uint32_t gen = 0U;

  iterate_kit_audio_player_init(&player);
  assert(iterate_kit_audio_player_begin(
             &player, &sink, ITERATE_KIT_AUDIO_PRIORITY_ANNOUNCEMENT,
             ITERATE_KIT_AUDIO_FORMAT_WAV_PCM16, &gen) ==
         ITERATE_KIT_AUDIO_ARBITRATION_ADMITTED);

  /* Feed 1 byte at a time to exercise every parser boundary. */
  for (size_t i = 0U; i < sizeof(wav); ++i) {
    assert(iterate_kit_audio_player_feed(&player, &sink, gen, &wav[i], 1U));
  }
  assert(rec.pcm_len == 6U);
  assert(rec.pcm[0] == 0x11 && rec.pcm[5] == 0x66);
  assert(!iterate_kit_audio_player_finish(&player, gen));
}

static void wav_rejects_wrong_sample_rate(void) {
  static const uint8_t bad_wav[] = {
      'R', 'I', 'F', 'F', 40, 0, 0, 0, 'W', 'A', 'V', 'E',
      'f', 'm', 't', ' ', 16, 0, 0, 0,
      1, 0, 1, 0,
      0x44, 0xAC, 0, 0, /* 44100 Hz (unsupported) */
      0x88, 0x58, 1, 0, 2, 0, 16, 0,
      'd', 'a', 't', 'a', 4, 0, 0, 0, 0, 0, 0, 0,
  };
  struct iterate_kit_audio_player player;
  struct recorder rec = {0};
  const struct iterate_kit_audio_player_sink sink = {&rec, rec_flush, rec_emit};
  uint32_t gen = 0U;

  iterate_kit_audio_player_init(&player);
  assert(iterate_kit_audio_player_begin(
             &player, &sink, ITERATE_KIT_AUDIO_PRIORITY_ANNOUNCEMENT,
             ITERATE_KIT_AUDIO_FORMAT_WAV_PCM16, &gen) ==
         ITERATE_KIT_AUDIO_ARBITRATION_ADMITTED);
  assert(!iterate_kit_audio_player_feed(&player, &sink, gen, bad_wav, sizeof(bad_wav)));
  assert(rec.pcm_len == 0U);
}

static void priority_arbitration_suspends_and_resumes_music(void) {
  struct iterate_kit_audio_player player;
  struct recorder rec = {0};
  const struct iterate_kit_audio_player_sink sink = {&rec, rec_flush, rec_emit};
  uint32_t music_gen = 0U;
  uint32_t ann_gen = 0U;
  uint32_t call_gen = 0U;
  const uint8_t sample[4] = {1, 2, 3, 4};

  iterate_kit_audio_player_init(&player);

  /* 1. Start background music. */
  assert(iterate_kit_audio_player_begin(
             &player, &sink, ITERATE_KIT_AUDIO_PRIORITY_MUSIC,
             ITERATE_KIT_AUDIO_FORMAT_PCM16, &music_gen) ==
         ITERATE_KIT_AUDIO_ARBITRATION_ADMITTED);
  assert(iterate_kit_audio_player_feed(&player, &sink, music_gen, sample, sizeof(sample)));

  /* 2. Mind TTS announcement preempts music and flushes ring. */
  assert(iterate_kit_audio_player_begin(
             &player, &sink, ITERATE_KIT_AUDIO_PRIORITY_ANNOUNCEMENT,
             ITERATE_KIT_AUDIO_FORMAT_PCM16, &ann_gen) ==
         ITERATE_KIT_AUDIO_ARBITRATION_PREEMPTED);
  assert(rec.flushes == 1);
  /* Stale music chunk is rejected. */
  assert(!iterate_kit_audio_player_feed(&player, &sink, music_gen, sample, sizeof(sample)));

  /* 3. Announcement finishes -> signals that music may resume. */
  assert(iterate_kit_audio_player_finish(&player, ann_gen) == true);

  /* 4. Live voice call blocks lower-priority announcement and music. */
  assert(iterate_kit_audio_player_begin(
             &player, &sink, ITERATE_KIT_AUDIO_PRIORITY_CALL,
             ITERATE_KIT_AUDIO_FORMAT_PCM16, &call_gen) ==
         ITERATE_KIT_AUDIO_ARBITRATION_ADMITTED);
  assert(iterate_kit_audio_player_begin(
             &player, &sink, ITERATE_KIT_AUDIO_PRIORITY_ANNOUNCEMENT,
             ITERATE_KIT_AUDIO_FORMAT_PCM16, NULL) ==
         ITERATE_KIT_AUDIO_ARBITRATION_REJECTED);

  /* speaker.stop() at PROMPT ceiling does not kill an active CALL. */
  assert(!iterate_kit_audio_player_stop(
      &player, &sink, ITERATE_KIT_AUDIO_PRIORITY_PROMPT));
  assert(player.active && player.priority == ITERATE_KIT_AUDIO_PRIORITY_CALL);
}

static void flash_adpcm_streams_decoded_pcm(void) {
  int16_t src[320];
  uint8_t adpcm[160];
  for (size_t i = 0U; i < 320U; ++i) src[i] = (int16_t)(i * 30U);
  struct iterate_kit_ima_adpcm_state enc;
  iterate_kit_ima_adpcm_init(&enc);
  assert(iterate_kit_ima_adpcm_encode(&enc, src, 320U, adpcm, sizeof(adpcm)) == 160U);

  struct iterate_kit_audio_player player;
  struct recorder rec = {0};
  const struct iterate_kit_audio_player_sink sink = {&rec, rec_flush, rec_emit};
  iterate_kit_audio_player_init(&player);

  assert(iterate_kit_audio_player_play_flash_adpcm(
             &player, &sink, ITERATE_KIT_AUDIO_PRIORITY_PROMPT,
             adpcm, sizeof(adpcm)) == ITERATE_KIT_AUDIO_ARBITRATION_ADMITTED);
  assert(rec.pcm_len == 640U);
  assert(!player.active);
}

int main(void) {
  url_allowlist_checks_scheme_and_host();
  wav_streaming_parses_headers_and_skips_extra_chunks();
  wav_rejects_wrong_sample_rate();
  priority_arbitration_suspends_and_resumes_music();
  flash_adpcm_streams_decoded_pcm();
  return 0;
}
