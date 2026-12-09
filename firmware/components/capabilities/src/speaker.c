#include "iterate/kit/capabilities/speaker.h"

#include "iterate/kit/base64.h"
#include "iterate/kit/capabilities/arguments.h"

#include <stdio.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define SPEAKER_SCRATCH_ATTR EXT_RAM_BSS_ATTR
#else
#define SPEAKER_SCRATCH_ATTR
#endif

static const char *const set_volume_path[] = {"speaker", "setVolume"};
static const char *const volume_path[] = {"speaker", "volume"};
static const char *const play_url_path[] = {"speaker", "playUrl"};
static const char *const play_pcm_path[] = {"speaker", "playPcm"};
static const char *const stop_path[] = {"speaker", "stop"};

static bool parse_hex_nibble(char c, uint8_t *out) {
  if (c >= '0' && c <= '9') {
    *out = (uint8_t)(c - '0');
    return true;
  }
  if (c >= 'a' && c <= 'f') {
    *out = (uint8_t)(10 + (c - 'a'));
    return true;
  }
  if (c >= 'A' && c <= 'F') {
    *out = (uint8_t)(10 + (c - 'A'));
    return true;
  }
  return false;
}

static bool parse_optional_aes_key_hex(
    const struct capnweb_value *object, bool *has_key, uint8_t key_out[16]) {
  char hex[40];
  size_t len = 0U;
  struct capnweb_value field = {0};
  *has_key = false;
  memset(key_out, 0, 16U);
  if (!capnweb_value_object_get(object, "aesKeyHex", &field)) {
    return true;
  }
  if (!iterate_kit_read_string_field(object, "aesKeyHex", hex, sizeof(hex), &len) ||
      len != 32U) {
    return false;
  }
  for (size_t i = 0U; i < 16U; ++i) {
    uint8_t hi = 0U, lo = 0U;
    if (!parse_hex_nibble(hex[i * 2U], &hi) ||
        !parse_hex_nibble(hex[i * 2U + 1U], &lo)) {
      return false;
    }
    key_out[i] = (uint8_t)((hi << 4) | lo);
  }
  *has_key = true;
  return true;
}

static bool parse_optional_format(
    const struct capnweb_value *object,
    enum iterate_kit_audio_format default_format,
    bool allow_url_formats,
    enum iterate_kit_audio_format *out) {
  char name[16];
  size_t len = 0U;
  struct capnweb_value field = {0};
  if (!capnweb_value_object_get(object, "format", &field)) {
    *out = default_format;
    return true;
  }
  if (!iterate_kit_read_string_field(object, "format", name, sizeof(name), &len)) {
    return false;
  }
  if (strcmp(name, "pcm16") == 0) {
    *out = ITERATE_KIT_AUDIO_FORMAT_PCM16;
    return true;
  }
  if (strcmp(name, "adpcm") == 0) {
    *out = ITERATE_KIT_AUDIO_FORMAT_IMA_ADPCM;
    return true;
  }
  if (allow_url_formats && strcmp(name, "wav") == 0) {
    *out = ITERATE_KIT_AUDIO_FORMAT_WAV_PCM16;
    return true;
  }
  if (allow_url_formats && strcmp(name, "ogg") == 0) {
    *out = ITERATE_KIT_AUDIO_FORMAT_OGG_VORBIS;
    return true;
  }
  return false;
}

static bool parse_optional_priority(
    const struct capnweb_value *object,
    enum iterate_kit_audio_priority default_priority,
    enum iterate_kit_audio_priority *out) {
  char name[24];
  size_t len = 0U;
  struct capnweb_value field = {0};
  if (!capnweb_value_object_get(object, "priority", &field)) {
    *out = default_priority;
    return true;
  }
  if (!iterate_kit_read_string_field(object, "priority", name, sizeof(name), &len)) {
    return false;
  }
  if (strcmp(name, "music") == 0) {
    *out = ITERATE_KIT_AUDIO_PRIORITY_MUSIC;
    return true;
  }
  if (strcmp(name, "announcement") == 0) {
    *out = ITERATE_KIT_AUDIO_PRIORITY_ANNOUNCEMENT;
    return true;
  }
  if (strcmp(name, "prompt") == 0) {
    *out = ITERATE_KIT_AUDIO_PRIORITY_PROMPT;
    return true;
  }
  return false;
}

/*
 * One reply shape for both methods. A caller that just set the volume and a
 * caller that only asked should not have to parse two different answers to
 * learn the same two facts.
 */
static enum capnweb_status reply_with_level(
    struct capnweb_reply *reply, uint8_t percent, uint8_t ceiling) {
  /* Small, fixed-width, and only one dispatch runs at a time on this peer. */
  static char document[64];
  const int written = snprintf(
      document,
      sizeof(document),
      "{\"percent\":%u,\"ceiling\":%u}",
      (unsigned int)percent,
      (unsigned int)ceiling);
  if (written < 0 || (size_t)written >= sizeof(document)) {
    return capnweb_reply_set_error(
        reply, "RangeError", "speaker level did not fit its reply");
  }
  return capnweb_reply_set_borrowed_expression(
      reply, document, (size_t)written, NULL, NULL);
}

static enum capnweb_status set_volume(
    void *context,
    const struct capnweb_call *call,
    struct capnweb_reply *reply) {
  struct iterate_kit_speaker *speaker = context;
  struct capnweb_value object = {0};
  int64_t percent = 0;
  uint8_t applied = 0U;
  enum iterate_kit_status status;
  if (!iterate_kit_read_object_argument(call, &object) ||
      !iterate_kit_read_int_field(&object, "percent", &percent)) {
    return capnweb_reply_set_error(
        reply, "TypeError", "speaker.setVolume needs {percent}");
  }
  /*
   * OUT OF RANGE IS A MISTAKE, OVER THE CEILING IS NOT. 0-100 is the contract
   * and anything else is a caller bug worth naming; asking for more than this
   * board can safely give is a reasonable thing to do and is answered with
   * what it did give.
   */
  if (percent < 0 || percent > 100) {
    return capnweb_reply_set_error(
        reply, "RangeError", "speaker volume is a percentage, 0 to 100");
  }
  status = speaker->driver.set_volume(
      speaker->driver.context, (uint8_t)percent, &applied);
  if (status != ITERATE_KIT_OK) {
    return iterate_kit_reply_status(reply, status);
  }
  return reply_with_level(reply, applied, speaker->driver.ceiling);
}

static enum capnweb_status volume(
    void *context,
    const struct capnweb_call *call,
    struct capnweb_reply *reply) {
  struct iterate_kit_speaker *speaker = context;
  (void)call;
  return reply_with_level(
      reply,
      speaker->driver.volume(speaker->driver.context),
      speaker->driver.ceiling);
}

static enum capnweb_status play_url(
    void *context,
    const struct capnweb_call *call,
    struct capnweb_reply *reply) {
  struct iterate_kit_speaker *speaker = context;
  struct capnweb_value object = {0};
  char url[ITERATE_KIT_SPEAKER_URL_CAPACITY];
  size_t url_length = 0U;
  struct iterate_kit_speaker_play_url_request request = {0};
  enum iterate_kit_status status;

  if (!iterate_kit_read_object_argument(call, &object) ||
      !iterate_kit_read_string_field(&object, "url", url, sizeof(url), &url_length) ||
      !parse_optional_format(
          &object, ITERATE_KIT_AUDIO_FORMAT_WAV_PCM16, true, &request.format) ||
      !parse_optional_priority(
          &object, ITERATE_KIT_AUDIO_PRIORITY_ANNOUNCEMENT, &request.priority) ||
      !parse_optional_aes_key_hex(&object, &request.has_aes_key, request.aes_key)) {
    return capnweb_reply_set_error(
        reply,
        "TypeError",
        "speaker.playUrl needs {url, format?, priority?, aesKeyHex?}");
  }
  if (!iterate_kit_audio_url_allowed(url, speaker->driver.mind_host)) {
    return capnweb_reply_set_error(
        reply,
        "RangeError",
        "speaker.playUrl requires an https url on iterate.com or this mind");
  }
  if (speaker->driver.play_url == NULL) {
    return iterate_kit_reply_status(reply, ITERATE_KIT_UNAVAILABLE);
  }
  request.url = url;
  status = speaker->driver.play_url(speaker->driver.context, &request);
  if (status == ITERATE_KIT_OK) {
    return capnweb_reply_set_boolean(reply, true);
  }
  if (status == ITERATE_KIT_BACKPRESSURE) {
    return capnweb_reply_set_error(
        reply, "Error", "speaker is busy with higher-priority audio");
  }
  return iterate_kit_reply_status(reply, status);
}

static enum capnweb_status play_pcm(
    void *context,
    const struct capnweb_call *call,
    struct capnweb_reply *reply) {
  struct iterate_kit_speaker *speaker = context;
  struct capnweb_value object = {0};
  /* Single-threaded peer dispatch; keep large scratch buffers in PSRAM on ESP32. */
  SPEAKER_SCRATCH_ATTR static char encoded[ITERATE_KIT_SPEAKER_PCM_BASE64_CAPACITY];
  SPEAKER_SCRATCH_ATTR static uint8_t decoded[ITERATE_KIT_SPEAKER_PCM_DECODED_CAPACITY];
  size_t encoded_length = 0U;
  size_t decoded_length = 0U;
  struct iterate_kit_speaker_play_pcm_request request = {0};
  enum iterate_kit_status status;

  if (!iterate_kit_read_object_argument(call, &object) ||
      !iterate_kit_read_string_field(
          &object, "data", encoded, sizeof(encoded), &encoded_length) ||
      encoded_length == 0U ||
      !parse_optional_format(
          &object, ITERATE_KIT_AUDIO_FORMAT_PCM16, false, &request.format) ||
      !parse_optional_priority(
          &object, ITERATE_KIT_AUDIO_PRIORITY_ANNOUNCEMENT, &request.priority)) {
    return capnweb_reply_set_error(
        reply,
        "TypeError",
        "speaker.playPcm needs {data, format?, priority?}");
  }
  if (!iterate_kit_base64_decode(
          encoded, encoded_length, decoded, sizeof(decoded), &decoded_length) ||
      decoded_length == 0U) {
    return capnweb_reply_set_error(
        reply, "TypeError", "speaker.playPcm data must be valid non-empty base64");
  }
  if (request.format == ITERATE_KIT_AUDIO_FORMAT_PCM16 &&
      (decoded_length & 1U) != 0U) {
    return capnweb_reply_set_error(
        reply, "RangeError", "speaker.playPcm pcm16 byte length must be even");
  }
  if (speaker->driver.play_pcm == NULL) {
    return iterate_kit_reply_status(reply, ITERATE_KIT_UNAVAILABLE);
  }
  request.bytes = decoded;
  request.length = decoded_length;
  status = speaker->driver.play_pcm(speaker->driver.context, &request);
  if (status == ITERATE_KIT_OK) {
    return capnweb_reply_set_boolean(reply, true);
  }
  if (status == ITERATE_KIT_BACKPRESSURE) {
    return capnweb_reply_set_error(
        reply, "Error", "speaker is busy with higher-priority audio");
  }
  return iterate_kit_reply_status(reply, status);
}

static enum capnweb_status stop(
    void *context,
    const struct capnweb_call *call,
    struct capnweb_reply *reply) {
  struct iterate_kit_speaker *speaker = context;
  enum iterate_kit_status status;
  (void)call;
  if (speaker->driver.stop == NULL) {
    return iterate_kit_reply_status(reply, ITERATE_KIT_UNAVAILABLE);
  }
  status = speaker->driver.stop(speaker->driver.context);
  if (status == ITERATE_KIT_OK) {
    return capnweb_reply_set_boolean(reply, true);
  }
  return iterate_kit_reply_status(reply, status);
}

enum iterate_kit_status iterate_kit_speaker_init(
    struct iterate_kit_speaker *speaker,
    const struct iterate_kit_speaker_driver *driver) {
  if (speaker == NULL || driver == NULL || driver->set_volume == NULL ||
      driver->volume == NULL || driver->ceiling == 0U ||
      driver->ceiling > 100U) {
    return ITERATE_KIT_INVALID_ARGUMENT;
  }
  memset(speaker, 0, sizeof(*speaker));
  speaker->driver = *driver;
  return ITERATE_KIT_OK;
}

struct iterate_kit_module iterate_kit_speaker_module(
    struct iterate_kit_speaker *speaker) {
  static const struct iterate_kit_method methods[] = {
    {set_volume_path, 2U, set_volume},
    {volume_path, 2U, volume},
    {play_url_path, 2U, play_url},
    {play_pcm_path, 2U, play_pcm},
    {stop_path, 2U, stop},
  };
  const struct iterate_kit_module module = {
    .methods = methods,
    .method_count = sizeof(methods) / sizeof(methods[0]),
    .context = speaker,
    .close = NULL,
    .session_ended = NULL,
  };
  return module;
}
