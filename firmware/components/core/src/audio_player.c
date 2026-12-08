#include "iterate/kit/audio_player.h"

#include <ctype.h>
#include <string.h>

enum {
  /* 20 ms at 16 kHz mono = 320 samples = 640 PCM16 bytes = 160 ADPCM bytes. */
  AUDIO_FRAME_SAMPLES = 320,
  AUDIO_FRAME_PCM_BYTES = AUDIO_FRAME_SAMPLES * 2,
  AUDIO_FRAME_ADPCM_BYTES = AUDIO_FRAME_SAMPLES / 2,
  WAV_PCM_FORMAT = 1,
  WAV_TARGET_CHANNELS = 1,
  WAV_TARGET_SAMPLE_RATE = 16000,
  WAV_TARGET_BITS_PER_SAMPLE = 16,
};

static uint16_t read_u16_le(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_u32_le(const uint8_t *p) {
  return (uint32_t)p[0] |
         ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static char ascii_lower(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool ascii_ieq(const char *a, size_t a_len, const char *b, size_t b_len) {
  if (a_len != b_len) return false;
  for (size_t i = 0U; i < a_len; ++i) {
    if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
  }
  return true;
}

static bool host_matches_domain(const char *host, size_t host_len, const char *domain) {
  const size_t dom_len = strlen(domain);
  if (host_len == dom_len) {
    return ascii_ieq(host, host_len, domain, dom_len);
  }
  if (host_len > dom_len + 1U && host[host_len - dom_len - 1U] == '.') {
    return ascii_ieq(host + (host_len - dom_len), dom_len, domain, dom_len);
  }
  return false;
}

bool iterate_kit_audio_url_allowed(const char *url, const char *mind_host) {
  if (url == NULL || strncmp(url, "https://", 8U) != 0) {
    return false;
  }
  const char *authority = url + 8U;
  if (*authority == '\0' || *authority == '/' || *authority == '?') {
    return false;
  }

  /* Reject any control characters or whitespace anywhere in the URL. */
  for (const char *p = url; *p != '\0'; ++p) {
    const unsigned char c = (unsigned char)*p;
    if (c <= 0x20U || c >= 0x7FU) return false;
  }

  /* Extract authority up to '/', '?', or '#'. Reject userinfo ('@'). */
  const char *auth_end = authority;
  while (*auth_end != '\0' && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') {
    if (*auth_end == '@') return false;
    ++auth_end;
  }

  /* Strip optional :port from host. */
  const char *host_end = auth_end;
  for (const char *p = authority; p < auth_end; ++p) {
    if (*p == ':') {
      host_end = p;
      break;
    }
  }
  const size_t host_len = (size_t)(host_end - authority);
  if (host_len == 0U) return false;

  /* Allow iterate.com and *.iterate.com. */
  if (host_matches_domain(authority, host_len, "iterate.com")) {
    return true;
  }

  /* Allow the board's configured mind host (exact match, stripping optional :port). */
  if (mind_host != NULL && mind_host[0] != '\0') {
    const char *mind_end = mind_host;
    while (*mind_end != '\0' && *mind_end != ':' && *mind_end != '/') {
      ++mind_end;
    }
    const size_t mind_len = (size_t)(mind_end - mind_host);
    if (mind_len > 0U && ascii_ieq(authority, host_len, mind_host, mind_len)) {
      return true;
    }
  }

  return false;
}

void iterate_kit_audio_player_init(struct iterate_kit_audio_player *player) {
  if (player == NULL) return;
  memset(player, 0, sizeof(*player));
}

static void emit_pcm_aligned(
    struct iterate_kit_audio_player *player,
    const struct iterate_kit_audio_player_sink *sink,
    const uint8_t *data,
    size_t length) {
  if (length == 0U) return;
  size_t offset = 0U;

  if (player->pcm_has_odd_byte) {
    uint8_t pair[2] = {player->pcm_odd_byte, data[0]};
    player->pcm_has_odd_byte = false;
    sink->emit_pcm(sink->context, pair, 2U);
    player->pcm_bytes_emitted += 2U;
    offset = 1U;
  }

  const size_t remaining = length - offset;
  const size_t even = remaining & ~((size_t)1U);
  if (even > 0U) {
    sink->emit_pcm(sink->context, data + offset, even);
    player->pcm_bytes_emitted += (uint32_t)even;
  }
  if ((remaining & 1U) != 0U) {
    player->pcm_odd_byte = data[offset + even];
    player->pcm_has_odd_byte = true;
  }
}

static bool feed_wav(
    struct iterate_kit_audio_player *player,
    const struct iterate_kit_audio_player_sink *sink,
    const uint8_t *data,
    size_t length) {
  struct iterate_kit_wav_parser *w = &player->wav;
  size_t pos = 0U;

  while (pos < length) {
    switch (w->stage) {
      case ITERATE_KIT_WAV_STAGE_RIFF: {
        const size_t need = 12U - w->header_filled;
        const size_t take = (length - pos) < need ? (length - pos) : need;
        memcpy(w->header + w->header_filled, data + pos, take);
        w->header_filled += take;
        pos += take;
        if (w->header_filled == 12U) {
          if (memcmp(w->header, "RIFF", 4U) != 0 ||
              memcmp(w->header + 8U, "WAVE", 4U) != 0) {
            w->stage = ITERATE_KIT_WAV_STAGE_ERROR;
            return false;
          }
          w->header_filled = 0U;
          w->stage = ITERATE_KIT_WAV_STAGE_CHUNK_HEADER;
        }
        break;
      }
      case ITERATE_KIT_WAV_STAGE_CHUNK_HEADER: {
        const size_t need = 8U - w->header_filled;
        const size_t take = (length - pos) < need ? (length - pos) : need;
        memcpy(w->header + w->header_filled, data + pos, take);
        w->header_filled += take;
        pos += take;
        if (w->header_filled == 8U) {
          const uint32_t chunk_size = read_u32_le(w->header + 4U);
          w->header_filled = 0U;
          if (memcmp(w->header, "fmt ", 4U) == 0) {
            if (chunk_size < 16U) {
              w->stage = ITERATE_KIT_WAV_STAGE_ERROR;
              return false;
            }
            w->chunk_remaining = chunk_size;
            w->stage = ITERATE_KIT_WAV_STAGE_FMT_BODY;
          } else if (memcmp(w->header, "data", 4U) == 0) {
            if (!w->seen_fmt || !w->fmt_valid) {
              w->stage = ITERATE_KIT_WAV_STAGE_ERROR;
              return false;
            }
            w->chunk_remaining = chunk_size;
            w->stage = ITERATE_KIT_WAV_STAGE_DATA;
          } else {
            /* Skip unknown chunk (LIST, JUNK, fact, etc.) plus RIFF odd pad byte. */
            w->chunk_remaining = chunk_size + (chunk_size & 1U);
            w->stage = w->chunk_remaining > 0U
                           ? ITERATE_KIT_WAV_STAGE_SKIP_CHUNK
                           : ITERATE_KIT_WAV_STAGE_CHUNK_HEADER;
          }
        }
        break;
      }
      case ITERATE_KIT_WAV_STAGE_FMT_BODY: {
        const size_t need = 16U - w->header_filled;
        const size_t take = (length - pos) < need ? (length - pos) : need;
        memcpy(w->header + w->header_filled, data + pos, take);
        w->header_filled += take;
        w->chunk_remaining -= (uint32_t)take;
        pos += take;
        if (w->header_filled == 16U) {
          const uint16_t audio_fmt = read_u16_le(w->header + 0U);
          const uint16_t channels = read_u16_le(w->header + 2U);
          const uint32_t sample_rate = read_u32_le(w->header + 4U);
          const uint16_t bits = read_u16_le(w->header + 14U);
          w->seen_fmt = true;
          w->fmt_valid = (audio_fmt == WAV_PCM_FORMAT &&
                          channels == WAV_TARGET_CHANNELS &&
                          sample_rate == WAV_TARGET_SAMPLE_RATE &&
                          bits == WAV_TARGET_BITS_PER_SAMPLE);
          if (!w->fmt_valid) {
            w->stage = ITERATE_KIT_WAV_STAGE_ERROR;
            return false;
          }
          w->header_filled = 0U;
          /* Account for any extra fmt bytes + RIFF odd pad byte. */
          w->chunk_remaining += (w->chunk_remaining & 1U);
          w->stage = w->chunk_remaining > 0U
                         ? ITERATE_KIT_WAV_STAGE_SKIP_CHUNK
                         : ITERATE_KIT_WAV_STAGE_CHUNK_HEADER;
        }
        break;
      }
      case ITERATE_KIT_WAV_STAGE_SKIP_CHUNK: {
        const size_t avail = length - pos;
        const size_t skip = avail < w->chunk_remaining ? avail : (size_t)w->chunk_remaining;
        pos += skip;
        w->chunk_remaining -= (uint32_t)skip;
        if (w->chunk_remaining == 0U) {
          w->stage = ITERATE_KIT_WAV_STAGE_CHUNK_HEADER;
        }
        break;
      }
      case ITERATE_KIT_WAV_STAGE_DATA: {
        const size_t avail = length - pos;
        /* Streamed WAVs (e.g., chunked TTS) may set data size to 0xFFFFFFFF or 0. */
        size_t take = avail;
        if (w->chunk_remaining > 0U && w->chunk_remaining != 0xFFFFFFFFU &&
            take > w->chunk_remaining) {
          take = (size_t)w->chunk_remaining;
        }
        emit_pcm_aligned(player, sink, data + pos, take);
        pos += take;
        if (w->chunk_remaining > 0U && w->chunk_remaining != 0xFFFFFFFFU) {
          w->chunk_remaining -= (uint32_t)take;
          if (w->chunk_remaining == 0U) {
            /* Ignore any trailing metadata chunks after data. */
            pos = length;
          }
        }
        break;
      }
      case ITERATE_KIT_WAV_STAGE_ERROR:
      default:
        return false;
    }
  }
  return true;
}

static bool feed_adpcm(
    struct iterate_kit_audio_player *player,
    const struct iterate_kit_audio_player_sink *sink,
    const uint8_t *data,
    size_t length) {
  int16_t pcm[AUDIO_FRAME_SAMPLES];
  size_t pos = 0U;
  while (pos < length) {
    const size_t chunk_bytes = (length - pos) < AUDIO_FRAME_ADPCM_BYTES
                                   ? (length - pos)
                                   : AUDIO_FRAME_ADPCM_BYTES;
    const size_t samples = chunk_bytes * 2U;
    const size_t decoded = iterate_kit_ima_adpcm_decode(
        &player->adpcm, data + pos, chunk_bytes, pcm, samples);
    if (decoded == 0U) return false;
    const size_t pcm_bytes = decoded * sizeof(int16_t);
    sink->emit_pcm(sink->context, (const uint8_t *)pcm, pcm_bytes);
    player->pcm_bytes_emitted += (uint32_t)pcm_bytes;
    pos += chunk_bytes;
  }
  return true;
}

enum iterate_kit_audio_arbitration iterate_kit_audio_player_begin(
    struct iterate_kit_audio_player *player,
    const struct iterate_kit_audio_player_sink *sink,
    enum iterate_kit_audio_priority priority,
    enum iterate_kit_audio_format format,
    uint32_t *generation_out) {
  if (player == NULL || sink == NULL || sink->emit_pcm == NULL) {
    return ITERATE_KIT_AUDIO_ARBITRATION_INVALID;
  }

  bool preempted = false;
  if (player->active) {
    if (priority < player->priority) {
      return ITERATE_KIT_AUDIO_ARBITRATION_REJECTED;
    }
    if (player->priority == ITERATE_KIT_AUDIO_PRIORITY_MUSIC &&
        priority > ITERATE_KIT_AUDIO_PRIORITY_MUSIC) {
      player->music_suspended = true;
    }
    if (sink->flush != NULL) {
      sink->flush(sink->context);
    }
    preempted = true;
  }

  player->active = true;
  if (priority == ITERATE_KIT_AUDIO_PRIORITY_MUSIC) {
    player->music_suspended = false;
  }
  player->priority = priority;
  player->format = format;
  player->generation += 1U;
  if (player->generation == 0U) player->generation = 1U;
  player->pcm_bytes_emitted = 0U;
  player->pcm_odd_byte = 0U;
  player->pcm_has_odd_byte = false;
  iterate_kit_ima_adpcm_init(&player->adpcm);
  memset(&player->wav, 0, sizeof(player->wav));

  if (generation_out != NULL) {
    *generation_out = player->generation;
  }
  return preempted ? ITERATE_KIT_AUDIO_ARBITRATION_PREEMPTED
                   : ITERATE_KIT_AUDIO_ARBITRATION_ADMITTED;
}

bool iterate_kit_audio_player_feed(
    struct iterate_kit_audio_player *player,
    const struct iterate_kit_audio_player_sink *sink,
    uint32_t generation,
    const uint8_t *data,
    size_t length) {
  if (player == NULL || sink == NULL || sink->emit_pcm == NULL || data == NULL) {
    return false;
  }
  if (!player->active || player->generation != generation) {
    return false;
  }
  if (length == 0U) return true;

  switch (player->format) {
    case ITERATE_KIT_AUDIO_FORMAT_PCM16:
      emit_pcm_aligned(player, sink, data, length);
      return true;
    case ITERATE_KIT_AUDIO_FORMAT_WAV_PCM16:
      return feed_wav(player, sink, data, length);
    case ITERATE_KIT_AUDIO_FORMAT_IMA_ADPCM:
      return feed_adpcm(player, sink, data, length);
    default:
      return false;
  }
}

bool iterate_kit_audio_player_finish(
    struct iterate_kit_audio_player *player,
    uint32_t generation) {
  if (player == NULL || !player->active || player->generation != generation) {
    return false;
  }
  player->active = false;
  player->pcm_has_odd_byte = false;
  if (player->music_suspended) {
    player->music_suspended = false;
    return true;
  }
  return false;
}

bool iterate_kit_audio_player_stop(
    struct iterate_kit_audio_player *player,
    const struct iterate_kit_audio_player_sink *sink,
    enum iterate_kit_audio_priority max_priority) {
  if (player == NULL || !player->active) {
    return false;
  }
  if (player->priority > max_priority) {
    return false;
  }
  if (sink != NULL && sink->flush != NULL) {
    sink->flush(sink->context);
  }
  player->active = false;
  player->generation += 1U;
  if (player->generation == 0U) player->generation = 1U;
  player->pcm_has_odd_byte = false;
  if (player->music_suspended && max_priority > ITERATE_KIT_AUDIO_PRIORITY_MUSIC) {
    player->music_suspended = false;
    return true;
  }
  if (max_priority == ITERATE_KIT_AUDIO_PRIORITY_MUSIC) {
    player->music_suspended = false;
  }
  return false;
}

enum iterate_kit_audio_arbitration iterate_kit_audio_player_play_flash_adpcm(
    struct iterate_kit_audio_player *player,
    const struct iterate_kit_audio_player_sink *sink,
    enum iterate_kit_audio_priority priority,
    const uint8_t *adpcm_data,
    size_t adpcm_bytes) {
  if (adpcm_data == NULL || adpcm_bytes == 0U) {
    return ITERATE_KIT_AUDIO_ARBITRATION_INVALID;
  }
  uint32_t gen = 0U;
  const enum iterate_kit_audio_arbitration arb = iterate_kit_audio_player_begin(
      player, sink, priority, ITERATE_KIT_AUDIO_FORMAT_IMA_ADPCM, &gen);
  if (arb != ITERATE_KIT_AUDIO_ARBITRATION_ADMITTED &&
      arb != ITERATE_KIT_AUDIO_ARBITRATION_PREEMPTED) {
    return arb;
  }
  (void)iterate_kit_audio_player_feed(player, sink, gen, adpcm_data, adpcm_bytes);
  (void)iterate_kit_audio_player_finish(player, gen);
  return arb;
}
