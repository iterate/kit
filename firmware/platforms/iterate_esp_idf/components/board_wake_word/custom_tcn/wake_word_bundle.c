#include "wake_word_bundle.h"

#include <string.h>

static uint32_t read_u32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static float read_f32_le(const uint8_t *p) {
  const uint32_t bits = read_u32_le(p);
  float v = 0.0f;
  memcpy(&v, &bits, sizeof(v));
  return v;
}

static size_t align4(size_t offset) {
  return (offset + 3U) & ~(size_t)3U;
}

static bool valid_c_string(const uint8_t *buf, size_t cap, bool allow_empty) {
  bool found_nul = false;
  size_t len = 0U;
  for (size_t i = 0; i < cap; ++i) {
    if (buf[i] == 0U) {
      found_nul = true;
      break;
    }
    if (buf[i] < 0x20U || buf[i] > 0x7eU) return false;
    ++len;
  }
  return found_nul && (allow_empty || len > 0U);
}

uint32_t iterate_kit_ww_bundle_crc32(const uint8_t *data, size_t length) {
  uint32_t crc = 0xffffffffU;
  for (size_t i = 0; i < length; ++i) {
    crc ^= (uint32_t)data[i];
    for (int bit = 0; bit < 8; ++bit) {
      const uint32_t mask = -(crc & 1U);
      crc = (crc >> 1) ^ (0xedb88320U & mask);
    }
  }
  return ~crc;
}

static bool parse_internal(
    const uint8_t *data,
    size_t available_bytes,
    struct iterate_kit_ww_bundle_info *out_info,
    struct iterate_kit_ww_bundle_entry *out_entries,
    size_t max_entries,
    size_t *out_count) {
  if (data == NULL || available_bytes < ITERATE_KIT_WW_BUNDLE_HEADER_SIZE) return false;
  static const uint8_t magic[8] = {'I', 'K', 'W', 'W', '1', 0, 0, 0};
  if (memcmp(data, magic, sizeof(magic)) != 0) return false;

  const uint32_t version = read_u32_le(data + 8U);
  const uint32_t model_count = read_u32_le(data + 12U);
  const uint32_t total_bytes = read_u32_le(data + 16U);
  const uint32_t expected_crc = read_u32_le(data + 20U);

  if (version != 1U || model_count == 0U ||
      model_count > ITERATE_KIT_WW_BUNDLE_MAX_MODELS ||
      total_bytes < ITERATE_KIT_WW_BUNDLE_HEADER_SIZE ||
      total_bytes > available_bytes) {
    return false;
  }
  if (out_entries != NULL && model_count > max_entries) return false;

  const uint32_t actual_crc = iterate_kit_ww_bundle_crc32(
      data + ITERATE_KIT_WW_BUNDLE_HEADER_SIZE,
      (size_t)total_bytes - ITERATE_KIT_WW_BUNDLE_HEADER_SIZE);
  if (actual_crc != expected_crc) return false;

  size_t off = ITERATE_KIT_WW_BUNDLE_HEADER_SIZE;
  for (uint32_t m = 0U; m < model_count; ++m) {
    off = align4(off);
    if (off > total_bytes || total_bytes - off < ITERATE_KIT_WW_BUNDLE_MODEL_HEADER_SIZE) {
      return false;
    }
    const uint8_t *hdr = data + off;
    off += ITERATE_KIT_WW_BUNDLE_MODEL_HEADER_SIZE;

    if (!valid_c_string(hdr, ITERATE_KIT_WW_BUNDLE_NAME_SIZE, false) ||
        !valid_c_string(hdr + 24U, ITERATE_KIT_WW_BUNDLE_ROUTE_SIZE, true)) {
      return false;
    }
    const float threshold = read_f32_le(hdr + 88U);
    const uint8_t win = hdr[92U];
    const uint8_t in_ch = hdr[93U];
    const uint8_t ch = hdr[94U];
    const uint8_t ksize = hdr[95U];
    const uint8_t nblocks = hdr[96U];

    if (threshold <= 0.0f || threshold >= 1.0f ||
        win == 0U || win > ITERATE_KIT_TCN_MAX_WINDOW ||
        in_ch != ITERATE_KIT_TCN_IN_CHANNELS ||
        ch != ITERATE_KIT_TCN_CHANNELS ||
        ksize != ITERATE_KIT_TCN_KERNEL ||
        nblocks != ITERATE_KIT_TCN_BLOCKS) {
      return false;
    }

    /* Validate ring buffer total fits our static TCN state. */
    size_t total_ring = 0U;
    for (uint8_t b = 0U; b < nblocks; ++b) {
      const uint8_t d = hdr[97U + b];
      if (d == 0U || d > 16U) return false;
      total_ring += (size_t)(ksize - 1U) * (size_t)d + 1U;
    }
    if (total_ring > ITERATE_KIT_TCN_TOTAL_RING_FRAMES) return false;

    const size_t stem_q_bytes = (size_t)ch * (size_t)in_ch;
    const size_t fvec_bytes = (size_t)ch * sizeof(float);
    const size_t dw_q_bytes = (size_t)ch * (size_t)ksize;
    const size_t pw_q_bytes = (size_t)ch * (size_t)ch;

    struct iterate_kit_ww_bundle_entry *entry = out_entries != NULL ? &out_entries[m] : NULL;
    if (entry != NULL) {
      memset(entry, 0, sizeof(*entry));
      memcpy(entry->name, hdr, ITERATE_KIT_WW_BUNDLE_NAME_SIZE);
      memcpy(entry->route_context, hdr + 24U, ITERATE_KIT_WW_BUNDLE_ROUTE_SIZE);
      entry->model.name = entry->name;
      entry->model.default_threshold = threshold;
      entry->model.default_window_frames = win;
    }

    /* stem_q, stem_s, stem_b */
    if (total_bytes - off < stem_q_bytes) return false;
    if (entry != NULL) entry->model.stem_q = (const int8_t *)(data + off);
    off = align4(off + stem_q_bytes);
    if (off > total_bytes || total_bytes - off < fvec_bytes * 2U) return false;
    if (entry != NULL) entry->model.stem_s = (const float *)(data + off);
    off += fvec_bytes;
    if (entry != NULL) entry->model.stem_b = (const float *)(data + off);
    off += fvec_bytes;

    /* blocks */
    for (uint8_t b = 0U; b < nblocks; ++b) {
      if (total_bytes - off < dw_q_bytes) return false;
      if (entry != NULL) {
        entry->model.blocks[b].dilation = hdr[97U + b];
        entry->model.blocks[b].dw_q = (const int8_t *)(data + off);
      }
      off = align4(off + dw_q_bytes);
      if (off > total_bytes || total_bytes - off < fvec_bytes * 2U) return false;
      if (entry != NULL) entry->model.blocks[b].dw_s = (const float *)(data + off);
      off += fvec_bytes;
      if (entry != NULL) entry->model.blocks[b].dw_b = (const float *)(data + off);
      off += fvec_bytes;

      if (total_bytes - off < pw_q_bytes) return false;
      if (entry != NULL) entry->model.blocks[b].pw_q = (const int8_t *)(data + off);
      off = align4(off + pw_q_bytes);
      if (off > total_bytes || total_bytes - off < fvec_bytes * 2U) return false;
      if (entry != NULL) entry->model.blocks[b].pw_s = (const float *)(data + off);
      off += fvec_bytes;
      if (entry != NULL) entry->model.blocks[b].pw_b = (const float *)(data + off);
      off += fvec_bytes;
    }

    /* head_q, head_s, head_b */
    if (total_bytes - off < (size_t)ch) return false;
    if (entry != NULL) entry->model.head_q = (const int8_t *)(data + off);
    off = align4(off + (size_t)ch);
    if (off > total_bytes || total_bytes - off < sizeof(float) * 2U) return false;
    if (entry != NULL) {
      entry->model.head_s = read_f32_le(data + off);
      entry->model.head_b = read_f32_le(data + off + 4U);
    }
    off += 8U;
  }

  if (align4(off) != total_bytes && off != total_bytes) return false;
  if (out_info != NULL) {
    *out_info = (struct iterate_kit_ww_bundle_info){
      .version = version,
      .model_count = model_count,
      .total_bytes = total_bytes,
      .payload_crc32 = expected_crc,
    };
  }
  if (out_count != NULL) *out_count = (size_t)model_count;
  return true;
}

bool iterate_kit_ww_bundle_validate(
    const uint8_t *data,
    size_t available_bytes,
    struct iterate_kit_ww_bundle_info *out_info) {
  return parse_internal(data, available_bytes, out_info, NULL, 0U, NULL);
}

bool iterate_kit_ww_bundle_parse(
    const uint8_t *data,
    size_t available_bytes,
    struct iterate_kit_ww_bundle_entry *out_entries,
    size_t max_entries,
    size_t *out_count) {
  return parse_internal(data, available_bytes, NULL, out_entries, max_entries, out_count);
}
