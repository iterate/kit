#include "iterate/kit/provisioning_frame.h"

#include <stdio.h>
#include <string.h>

static uint16_t crc16_ccitt(const uint8_t *bytes, size_t len) {
  uint16_t crc = UINT16_C(0xffff);
  for (size_t i = 0U; i < len; ++i) {
    crc ^= (uint16_t)((uint16_t)bytes[i] << 8U);
    for (int b = 0; b < 8; ++b) {
      crc = (crc & UINT16_C(0x8000)) != 0U
                ? (uint16_t)((uint16_t)(crc << 1U) ^ UINT16_C(0x1021))
                : (uint16_t)(crc << 1U);
    }
  }
  return crc;
}

static bool read_len_string(
    const uint8_t *buf, size_t total, size_t *offset, char *dst, size_t capacity, bool allow_empty) {
  if (*offset >= total) return false;
  const size_t len = (size_t)buf[(*offset)++];
  if ((!allow_empty && len == 0U) || len > total - *offset || len >= capacity) {
    return false;
  }
  if (len > 0U && memchr(buf + *offset, '\0', len) != NULL) {
    return false;
  }
  if (len > 0U) {
    memcpy(dst, buf + *offset, len);
  }
  dst[len] = '\0';
  *offset += len;
  return true;
}

static bool unpack_compact_mind_config(
    const uint8_t *buf, size_t total, struct iterate_kit_configuration *out) {
  char mind_host[96];
  size_t offset = 0U;
  int written;

  memset(out, 0, sizeof(*out));
  if (!read_len_string(buf, total, &offset, out->wifi_ssid, sizeof(out->wifi_ssid), false) ||
      !read_len_string(buf, total, &offset, out->wifi_password, sizeof(out->wifi_password), true) ||
      !read_len_string(buf, total, &offset, mind_host, sizeof(mind_host), false) ||
      !read_len_string(buf, total, &offset, out->oauth_refresh_token,
                       sizeof(out->oauth_refresh_token), false) ||
      !read_len_string(buf, total, &offset, out->oauth_client_id,
                       sizeof(out->oauth_client_id), false)) {
    memset(out, 0, sizeof(*out));
    return false;
  }

  if (strncmp(mind_host, "http://", 7U) == 0 || strncmp(mind_host, "https://", 8U) == 0) {
    written = snprintf(out->os_base_url, sizeof(out->os_base_url), "%s", mind_host);
  } else if (strncmp(mind_host, "iterate.", 8U) == 0) {
    written = snprintf(out->os_base_url, sizeof(out->os_base_url), "https://%s", mind_host);
  } else {
    written = snprintf(out->os_base_url, sizeof(out->os_base_url), "https://iterate.%s", mind_host);
  }
  if (written <= 0 || (size_t)written >= sizeof(out->os_base_url)) {
    memset(out, 0, sizeof(*out));
    return false;
  }

  memcpy(out->wifi_networks[0].ssid, out->wifi_ssid, sizeof(out->wifi_networks[0].ssid));
  memcpy(out->wifi_networks[0].password, out->wifi_password, sizeof(out->wifi_networks[0].password));
  out->wifi_network_count = 1U;
  out->platform = ITERATE_KIT_CONFIGURATION_PLATFORM_MIND;
  out->status_voice = ITERATE_KIT_STATUS_VOICE_SPOKEN;
  return true;
}

void iterate_kit_provisioning_assembler_reset(
    struct iterate_kit_provisioning_assembler *assembler) {
  if (assembler != NULL) {
    memset(assembler, 0, sizeof(*assembler));
  }
}

bool iterate_kit_provisioning_frame_build(
    uint8_t session,
    uint8_t seq,
    uint8_t total,
    const uint8_t *data,
    size_t data_len,
    uint8_t out_frame[ITERATE_KIT_PROVISIONING_FRAME_BYTES]) {
  uint8_t crc_buf[4U + ITERATE_KIT_PROVISIONING_FRAME_MAX_DATA];
  uint16_t crc;
  if (out_frame == NULL || data == NULL || total == 0U ||
      total > ITERATE_KIT_PROVISIONING_FRAME_MAX_CHUNKS || seq >= total ||
      data_len == 0U || data_len > ITERATE_KIT_PROVISIONING_FRAME_MAX_DATA) {
    return false;
  }
  memset(out_frame, 0, ITERATE_KIT_PROVISIONING_FRAME_BYTES);
  crc_buf[0] = (uint8_t)ITERATE_KIT_PROVISIONING_FRAME_MAGIC;
  crc_buf[1] = session;
  crc_buf[2] = (uint8_t)(((seq & 0x0fU) << 4U) | (total & 0x0fU));
  crc_buf[3] = (uint8_t)data_len;
  memcpy(crc_buf + 4U, data, data_len);
  crc = crc16_ccitt(crc_buf, 4U + data_len);

  out_frame[0] = crc_buf[0];
  out_frame[1] = crc_buf[1];
  out_frame[2] = crc_buf[2];
  out_frame[3] = crc_buf[3];
  out_frame[4] = (uint8_t)(crc & 0xffU);
  out_frame[5] = (uint8_t)((crc >> 8U) & 0xffU);
  memcpy(out_frame + ITERATE_KIT_PROVISIONING_FRAME_HEADER_BYTES, data, data_len);
  return true;
}

enum iterate_kit_provisioning_frame_status iterate_kit_provisioning_assembler_feed(
    struct iterate_kit_provisioning_assembler *assembler,
    const uint8_t frame[ITERATE_KIT_PROVISIONING_FRAME_BYTES],
    struct iterate_kit_configuration *configuration) {
  uint8_t sess;
  uint8_t seq;
  uint8_t tot;
  uint8_t data_len;
  uint16_t want_crc;
  uint16_t got_crc;
  uint8_t crc_buf[4U + ITERATE_KIT_PROVISIONING_FRAME_MAX_DATA];
  uint8_t full_mask;
  uint8_t reassembled[ITERATE_KIT_PROVISIONING_FRAME_MAX_PAYLOAD];
  size_t off = 0U;

  if (assembler == NULL || frame == NULL || configuration == NULL) {
    return ITERATE_KIT_PROVISIONING_FRAME_IGNORED;
  }
  if (frame[0] != (uint8_t)ITERATE_KIT_PROVISIONING_FRAME_MAGIC) {
    return ITERATE_KIT_PROVISIONING_FRAME_IGNORED;
  }
  sess = frame[1];
  seq = (uint8_t)((frame[2] >> 4U) & 0x0fU);
  tot = (uint8_t)(frame[2] & 0x0fU);
  data_len = frame[3];
  if (tot == 0U || tot > ITERATE_KIT_PROVISIONING_FRAME_MAX_CHUNKS ||
      seq >= tot || data_len == 0U || data_len > ITERATE_KIT_PROVISIONING_FRAME_MAX_DATA) {
    return ITERATE_KIT_PROVISIONING_FRAME_IGNORED;
  }

  want_crc = (uint16_t)((uint16_t)frame[4] | ((uint16_t)frame[5] << 8U));
  crc_buf[0] = frame[0];
  crc_buf[1] = frame[1];
  crc_buf[2] = frame[2];
  crc_buf[3] = frame[3];
  memcpy(crc_buf + 4U, frame + ITERATE_KIT_PROVISIONING_FRAME_HEADER_BYTES, data_len);
  got_crc = crc16_ccitt(crc_buf, 4U + (size_t)data_len);
  if (got_crc != want_crc) {
    return ITERATE_KIT_PROVISIONING_FRAME_IGNORED;
  }

  if (sess != assembler->session || tot != assembler->total) {
    assembler->session = sess;
    assembler->total = tot;
    assembler->mask = 0U;
  }
  if ((assembler->mask & (uint8_t)(1U << seq)) != 0U) {
    return ITERATE_KIT_PROVISIONING_FRAME_IGNORED;
  }

  memcpy(assembler->chunks[seq],
         frame + ITERATE_KIT_PROVISIONING_FRAME_HEADER_BYTES,
         data_len);
  assembler->lens[seq] = data_len;
  assembler->mask |= (uint8_t)(1U << seq);
  assembler->last_seq = seq;

  full_mask = (uint8_t)((1U << tot) - 1U);
  if (assembler->mask != full_mask) {
    return ITERATE_KIT_PROVISIONING_FRAME_CHUNK_ACCEPTED;
  }

  for (uint8_t i = 0U; i < tot; ++i) {
    memcpy(reassembled + off, assembler->chunks[i], assembler->lens[i]);
    off += assembler->lens[i];
  }
  if (!unpack_compact_mind_config(reassembled, off, configuration)) {
    return ITERATE_KIT_PROVISIONING_FRAME_IGNORED;
  }
  return ITERATE_KIT_PROVISIONING_FRAME_COMPLETE;
}
