#include "iterate/kit/capabilities/speaker.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum {
  TOKEN_CAPACITY = 64,
  CALL_CAPACITY = 8,
  OUTPUT_CAPACITY = 128,
  CAPTURE_CAPACITY = 8,
  MESSAGE_CAPACITY = 1024,
};

struct fixture {
  struct capnweb_session session;
  struct capnweb_pending_call pending_calls[CALL_CAPACITY];
  struct capnweb_export exports[CALL_CAPACITY];
  struct capnweb_import imports[CALL_CAPACITY];
  struct capnweb_json_token tokens[TOKEN_CAPACITY];
  char output_buffer[OUTPUT_CAPACITY];
  char captured[CAPTURE_CAPACITY][MESSAGE_CAPACITY];
  size_t captured_lengths[CAPTURE_CAPACITY];
  size_t captured_count;
  bool message_open;
  struct iterate_kit_speaker speaker;
  struct iterate_kit_module module;
  struct iterate_kit_peer peer;

  uint8_t current_volume;
  enum iterate_kit_status next_status;
  int play_url_calls;
  char last_url[ITERATE_KIT_SPEAKER_URL_CAPACITY];
  enum iterate_kit_audio_format last_format;
  enum iterate_kit_audio_priority last_priority;
  bool last_has_aes_key;
  uint8_t last_aes_key[16];
  int play_pcm_calls;
  uint8_t last_pcm[64];
  size_t last_pcm_len;
  int stop_calls;
};

#include "capnweb_capture.h"

static enum iterate_kit_status fake_set_volume(
    void *ctx, uint8_t percent, uint8_t *applied) {
  struct fixture *f = ctx;
  *applied = percent > 80U ? 80U : percent;
  f->current_volume = *applied;
  return ITERATE_KIT_OK;
}

static uint8_t fake_volume(void *ctx) {
  struct fixture *f = ctx;
  return f->current_volume;
}

static enum iterate_kit_status fake_play_url(
    void *ctx, const struct iterate_kit_speaker_play_url_request *req) {
  struct fixture *f = ctx;
  ++f->play_url_calls;
  strcpy(f->last_url, req->url);
  f->last_format = req->format;
  f->last_priority = req->priority;
  f->last_has_aes_key = req->has_aes_key;
  memcpy(f->last_aes_key, req->aes_key, sizeof(f->last_aes_key));
  return f->next_status;
}

static enum iterate_kit_status fake_play_pcm(
    void *ctx, const struct iterate_kit_speaker_play_pcm_request *req) {
  struct fixture *f = ctx;
  ++f->play_pcm_calls;
  assert(req->length <= sizeof(f->last_pcm));
  memcpy(f->last_pcm, req->bytes, req->length);
  f->last_pcm_len = req->length;
  f->last_format = req->format;
  f->last_priority = req->priority;
  return f->next_status;
}

static enum iterate_kit_status fake_stop(void *ctx) {
  struct fixture *f = ctx;
  ++f->stop_calls;
  return f->next_status;
}

static void fixture_init(struct fixture *f, bool with_playback) {
  memset(f, 0, sizeof(*f));
  f->current_volume = 50U;
  f->next_status = ITERATE_KIT_OK;
  const struct iterate_kit_speaker_driver driver = {
      .context = f,
      .set_volume = fake_set_volume,
      .volume = fake_volume,
      .ceiling = 80U,
      .mind_host = "iterate.templestein.family",
      .play_url = with_playback ? fake_play_url : NULL,
      .play_pcm = with_playback ? fake_play_pcm : NULL,
      .stop = with_playback ? fake_stop : NULL,
  };
  assert(iterate_kit_speaker_init(&f->speaker, &driver) == ITERATE_KIT_OK);
  f->module = iterate_kit_speaker_module(&f->speaker);
  const struct iterate_kit_peer_options peer_options = {
      "{}", 2U, &f->module, 1U,
  };
  assert(iterate_kit_peer_init(&f->peer, &peer_options) == CAPNWEB_OK);
  const struct capnweb_session_options options = {
      iterate_kit_peer_capability(&f->peer),
      capture_fragment,
      f,
      f->pending_calls,
      CALL_CAPACITY,
      f->exports,
      CALL_CAPACITY,
      f->imports,
      CALL_CAPACITY,
      f->tokens,
      TOKEN_CAPACITY,
      f->output_buffer,
      OUTPUT_CAPACITY,
  };
  assert(capnweb_session_init(&f->session, &options) == CAPNWEB_OK);
}

static const char *invoke(
    struct fixture *f, int id, const char *method, const char *args) {
  char push[MESSAGE_CAPACITY];
  char pull[32];
  const size_t before = f->captured_count;
  (void)snprintf(
      push, sizeof(push),
      "[\"push\",[\"pipeline\",0,[\"speaker\",\"%s\"],%s]]", method, args);
  (void)snprintf(pull, sizeof(pull), "[\"pull\",%d]", id);
  assert(capnweb_session_receive(&f->session, push, strlen(push)) == CAPNWEB_OK);
  assert(capnweb_session_receive(&f->session, pull, strlen(pull)) == CAPNWEB_OK);
  assert(f->captured_count == before + 1U);
  return f->captured[before];
}

static void play_url_validates_and_forwards(void) {
  struct fixture f;
  fixture_init(&f, true);

  assert(strcmp(
             invoke(&f, 1, "playUrl",
                    "[{\"url\":\"https://iterate.templestein.family/tts/hi.wav\"}]"),
             "[\"resolve\",1,true]") == 0);
  assert(f.play_url_calls == 1);
  assert(f.last_format == ITERATE_KIT_AUDIO_FORMAT_WAV_PCM16);
  assert(f.last_priority == ITERATE_KIT_AUDIO_PRIORITY_ANNOUNCEMENT);

  assert(strcmp(
             invoke(&f, 2, "playUrl",
                    "[{\"url\":\"https://k.iterate.com/a.adpcm\",\"format\":\"adpcm\",\"priority\":\"music\"}]"),
             "[\"resolve\",2,true]") == 0);
  assert(f.play_url_calls == 2);
  assert(f.last_format == ITERATE_KIT_AUDIO_FORMAT_IMA_ADPCM);
  assert(f.last_priority == ITERATE_KIT_AUDIO_PRIORITY_MUSIC);

  /* Disallowed host rejected before reaching driver. */
  assert(strncmp(
             invoke(&f, 3, "playUrl",
                    "[{\"url\":\"https://evil.example/tts.wav\"}]"),
             "[\"reject\",3,[\"error\",\"RangeError\"", 31U) == 0);
  assert(f.play_url_calls == 2);

  /* Ogg Vorbis + optional 32-hex-char Spotify AES-128-CTR key. */
  assert(strcmp(
             invoke(&f, 4, "playUrl",
                    "[{\"url\":\"https://iterate.templestein.family/music/1.ogg\",\"format\":\"ogg\",\"priority\":\"music\",\"aesKeyHex\":\"00112233445566778899aabbccddeeff\"}]"),
             "[\"resolve\",4,true]") == 0);
  assert(f.play_url_calls == 3);
  assert(f.last_format == ITERATE_KIT_AUDIO_FORMAT_OGG_VORBIS);
  assert(f.last_priority == ITERATE_KIT_AUDIO_PRIORITY_MUSIC);
  assert(f.last_has_aes_key);
  assert(f.last_aes_key[0] == 0x00U && f.last_aes_key[15] == 0xffU);

  /* Invalid aesKeyHex rejected. */
  assert(strncmp(
             invoke(&f, 5, "playUrl",
                    "[{\"url\":\"https://iterate.templestein.family/music/1.ogg\",\"format\":\"ogg\",\"aesKeyHex\":\"short\"}]"),
             "[\"reject\",5,[\"error\",\"TypeError\"", 30U) == 0);
  assert(f.play_url_calls == 3);
}

static void play_pcm_decodes_base64_and_enforces_alignment(void) {
  struct fixture f;
  fixture_init(&f, true);

  /* "AQIDBA==" decodes to {1, 2, 3, 4} (4 bytes, valid PCM16). */
  assert(strcmp(
             invoke(&f, 1, "playPcm", "[{\"data\":\"AQIDBA==\"}]"),
             "[\"resolve\",1,true]") == 0);
  assert(f.play_pcm_calls == 1);
  assert(f.last_pcm_len == 4U);
  assert(f.last_pcm[0] == 1U && f.last_pcm[3] == 4U);
  assert(f.last_format == ITERATE_KIT_AUDIO_FORMAT_PCM16);

  /* "AQID" decodes to 3 bytes: odd length refused for pcm16, accepted for adpcm. */
  assert(strncmp(
             invoke(&f, 2, "playPcm", "[{\"data\":\"AQID\"}]"),
             "[\"reject\",2,[\"error\",\"RangeError\"", 31U) == 0);
  assert(strcmp(
             invoke(&f, 3, "playPcm", "[{\"data\":\"AQID\",\"format\":\"adpcm\"}]"),
             "[\"resolve\",3,true]") == 0);
  assert(f.play_pcm_calls == 2);
  assert(f.last_format == ITERATE_KIT_AUDIO_FORMAT_IMA_ADPCM);
}

static void stop_and_optional_hooks_work(void) {
  struct fixture f;
  fixture_init(&f, true);
  assert(strcmp(invoke(&f, 1, "stop", "[]"), "[\"resolve\",1,true]") == 0);
  assert(f.stop_calls == 1);

  /* Existing boards without playback hooks still serve volume and answer UNAVAILABLE. */
  fixture_init(&f, false);
  assert(strcmp(
             invoke(&f, 1, "volume", "[]"),
             "[\"resolve\",1,{\"percent\":50,\"ceiling\":80}]") == 0);
  assert(strncmp(
             invoke(&f, 2, "stop", "[]"),
             "[\"reject\",2,[\"error\",\"Error\",\"hardware capability unavailable", 60U) == 0);
}

int main(void) {
  play_url_validates_and_forwards();
  play_pcm_decodes_base64_and_enforces_alignment();
  stop_and_optional_hooks_work();
  return 0;
}
