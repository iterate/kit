#include "iterate/kit/ogg_vorbis_stream.h"

#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

/* Declarations for the isolated stb_vorbis_wrap.c compilation unit. */
#define STB_VORBIS_HEADER_ONLY
#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PULLDATA_API
#define STB_VORBIS_NO_INTEGER_CONVERSION
#define STB_VORBIS_MAX_CHANNELS 2
#include "../third_party/stb_vorbis.c"

enum {
  OGG_DEFAULT_VORBIS_ARENA_BYTES = 229376U, /* 224 KiB: headroom for 320 kbps complex stereo */
  OGG_INPUT_BUFFER_CAPACITY = 16384U,
  OGG_RESAMPLE_INPUT_CHUNK = 512U,
  OGG_OUTPUT_PCM_FRAMES = 1024U,
};

struct ogg_aes_ctr {
  uint8_t key[16];
  uint8_t nonce_counter[16];
  uint8_t stream_block[16];
  size_t nc_off;
};

struct ogg_resampler {
  uint32_t step_q16;
  uint32_t frac_q16;
  int16_t prev_l;
  int16_t prev_r;
  bool primed;
};

struct iterate_kit_ogg_stream {
  iterate_kit_ogg_alloc_fn alloc_fn;
  iterate_kit_ogg_free_fn free_fn;
  void *alloc_context;
  size_t total_allocated_bytes;

  bool spotify_aes_encrypted;
  struct ogg_aes_ctr aes;
  bool page0_checked;

  uint32_t output_sample_rate_hz;
  uint8_t output_channels;
  struct ogg_resampler resampler;

  stb_vorbis *vorbis;
  stb_vorbis_alloc vorbis_alloc;
  uint32_t source_sample_rate_hz;
  uint8_t source_channels;

  uint8_t *inbuf;
  size_t inbuf_len;
  int16_t *out_pcm;

  uint64_t bytes_fed;
  uint64_t pcm_frames_emitted;
};

/* Spotify's static AES-128-CTR base IV (matches go-librespot audio/decryptor.go). */
static const uint8_t SPOTIFY_BASE_IV[16] = {
  0x72U, 0xe0U, 0x67U, 0xfbU, 0xddU, 0xcbU, 0xcfU, 0x77U,
  0xebU, 0xe8U, 0xbcU, 0x64U, 0x3fU, 0x63U, 0x0dU, 0x93U,
};

/* Compact pure-C AES-128 block cipher (~800 B flash, zero mbedTLS 3/4 coupling). */
static const uint8_t aes_sbox[256] = {
  0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
  0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
  0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
  0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
  0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
  0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
  0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
  0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
  0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
  0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
  0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
  0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
  0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
  0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
  0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
  0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};

static inline uint8_t aes_xtime(uint8_t x) {
  return (uint8_t)((x << 1) ^ (((x >> 7) & 1U) * 0x1bU));
}

static void aes128_encrypt_block(
    const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
  static const uint8_t rcon[10] = {
    0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36,
  };
  uint8_t rk[176];
  uint8_t s[16];
  memcpy(rk, key, 16);
  for (int i = 4; i < 44; ++i) {
    uint8_t t[4];
    memcpy(t, rk + (i - 1) * 4, 4);
    if (i % 4 == 0) {
      uint8_t tmp = t[0];
      t[0] = (uint8_t)(aes_sbox[t[1]] ^ rcon[i / 4 - 1]);
      t[1] = aes_sbox[t[2]];
      t[2] = aes_sbox[t[3]];
      t[3] = aes_sbox[tmp];
    }
    for (int j = 0; j < 4; ++j) {
      rk[i * 4 + j] = (uint8_t)(rk[(i - 4) * 4 + j] ^ t[j]);
    }
  }
  for (int i = 0; i < 16; ++i) s[i] = (uint8_t)(in[i] ^ rk[i]);
  for (int r = 1; r <= 10; ++r) {
    uint8_t t;
    for (int i = 0; i < 16; ++i) s[i] = aes_sbox[s[i]];
    t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
    t = s[2]; s[2] = s[10]; s[10] = t;
    t = s[6]; s[6] = s[14]; s[14] = t;
    t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
    if (r < 10) {
      for (int c = 0; c < 4; ++c) {
        uint8_t *p = s + c * 4;
        uint8_t a = p[0], b = p[1], d = p[2], e = p[3];
        uint8_t xr = (uint8_t)(a ^ b ^ d ^ e);
        p[0] ^= (uint8_t)(xr ^ aes_xtime((uint8_t)(a ^ b)));
        p[1] ^= (uint8_t)(xr ^ aes_xtime((uint8_t)(b ^ d)));
        p[2] ^= (uint8_t)(xr ^ aes_xtime((uint8_t)(d ^ e)));
        p[3] ^= (uint8_t)(xr ^ aes_xtime((uint8_t)(e ^ a)));
      }
    }
    for (int i = 0; i < 16; ++i) s[i] ^= rk[r * 16 + i];
  }
  memcpy(out, s, 16);
}

static void ogg_aes_ctr_init(struct ogg_aes_ctr *ctx, const uint8_t key[16]) {
  memset(ctx, 0, sizeof(*ctx));
  memcpy(ctx->key, key, 16);
  memcpy(ctx->nonce_counter, SPOTIFY_BASE_IV, 16);
}

static void ogg_aes_ctr_xor(struct ogg_aes_ctr *ctx, uint8_t *buf, size_t len) {
  for (size_t i = 0U; i < len; ++i) {
    if (ctx->nc_off == 0U) {
      aes128_encrypt_block(ctx->key, ctx->nonce_counter, ctx->stream_block);
      for (int j = 15; j >= 0; --j) {
        if (++ctx->nonce_counter[j] != 0U) break;
      }
    }
    buf[i] ^= ctx->stream_block[ctx->nc_off];
    ctx->nc_off = (ctx->nc_off + 1U) & 0x0FU;
  }
}

size_t iterate_kit_ogg_spotify_page0_len(const uint8_t *data, size_t length) {
  if (data == NULL || length < 28U) return 0U;
  if (data[0] != 'O' || data[1] != 'g' || data[2] != 'g' || data[3] != 'S') {
    return 0U;
  }
  const size_t nseg = data[26];
  const size_t hdr_end = 27U + nseg;
  if (length <= hdr_end) return 0U;
  if (data[hdr_end] != 0x81U) return 0U;
  size_t body = 0U;
  for (size_t i = 0U; i < nseg; ++i) body += data[27U + i];
  return hdr_end + body;
}

static inline int16_t f32_to_i16(float v) {
  if (v >= 1.0f) return 32767;
  if (v <= -1.0f) return -32768;
  return (int16_t)(v * 32767.0f);
}

static void resampler_init(
    struct ogg_resampler *r, uint32_t in_hz, uint32_t out_hz) {
  memset(r, 0, sizeof(*r));
  r->step_q16 = (uint32_t)(((uint64_t)in_hz << 16) / out_hz);
}

static size_t resample_float_to_i16(
    struct ogg_resampler *r,
    float *const *in_channels,
    int in_ch_count,
    size_t in_frames,
    int16_t *out_pcm,
    size_t max_out_frames,
    uint8_t out_channels) {
  if (in_frames == 0U || max_out_frames == 0U || in_ch_count < 1) return 0U;
  const float *ch_l = in_channels[0];
  const float *ch_r = (in_ch_count >= 2) ? in_channels[1] : in_channels[0];
  size_t written = 0U;

  for (size_t i = 0U; i < in_frames; ++i) {
    const int16_t cur_l = f32_to_i16(ch_l[i]);
    const int16_t cur_r = f32_to_i16(ch_r[i]);
    if (!r->primed) {
      r->prev_l = cur_l;
      r->prev_r = cur_r;
      r->primed = true;
      continue;
    }
    while (r->frac_q16 < 65536U && written < max_out_frames) {
      const int32_t w = (int32_t)r->frac_q16;
      const int32_t inv = 65536 - w;
      const int16_t l = (int16_t)(((int32_t)r->prev_l * inv + (int32_t)cur_l * w) >> 16);
      const int16_t ri = (int16_t)(((int32_t)r->prev_r * inv + (int32_t)cur_r * w) >> 16);
      if (out_channels == 2U) {
        out_pcm[written * 2U] = l;
        out_pcm[written * 2U + 1U] = ri;
      } else {
        out_pcm[written] = (int16_t)(((int32_t)l + (int32_t)ri) / 2);
      }
      written++;
      r->frac_q16 += r->step_q16;
    }
    r->frac_q16 -= 65536U;
    r->prev_l = cur_l;
    r->prev_r = cur_r;
  }
  return written;
}

static void *default_psram_alloc(size_t bytes, void *context) {
  (void)context;
#ifdef ESP_PLATFORM
  void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (p != NULL) return p;
#endif
  return malloc(bytes);
}

static void default_psram_free(void *ptr, void *context) {
  (void)context;
#ifdef ESP_PLATFORM
  heap_caps_free(ptr);
#else
  free(ptr);
#endif
}

struct iterate_kit_ogg_stream *iterate_kit_ogg_stream_open(
    const struct iterate_kit_ogg_stream_config *config) {
  if (config == NULL) return NULL;
  const uint8_t out_ch = config->output_channels == 0U ? 1U : config->output_channels;
  if (out_ch != 1U && out_ch != 2U) return NULL;

  const iterate_kit_ogg_alloc_fn alloc_fn =
      config->alloc_psram != NULL ? config->alloc_psram : default_psram_alloc;
  const iterate_kit_ogg_free_fn free_fn =
      config->free_psram != NULL ? config->free_psram : default_psram_free;
  const size_t arena_bytes = config->vorbis_arena_bytes != 0U
      ? config->vorbis_arena_bytes
      : OGG_DEFAULT_VORBIS_ARENA_BYTES;

  const size_t struct_sz = (sizeof(struct iterate_kit_ogg_stream) + 15U) & ~15U;
  const size_t out_bytes = OGG_OUTPUT_PCM_FRAMES * (size_t)out_ch * sizeof(int16_t);
  const size_t total = struct_sz + OGG_INPUT_BUFFER_CAPACITY + out_bytes + arena_bytes;

  uint8_t *block = (uint8_t *)alloc_fn(total, config->alloc_context);
  if (block == NULL) return NULL;
  memset(block, 0, struct_sz);

  struct iterate_kit_ogg_stream *s = (struct iterate_kit_ogg_stream *)block;
  s->alloc_fn = alloc_fn;
  s->free_fn = free_fn;
  s->alloc_context = config->alloc_context;
  s->total_allocated_bytes = total;
  s->spotify_aes_encrypted = config->spotify_aes_encrypted;
  s->output_sample_rate_hz =
      config->output_sample_rate_hz != 0U ? config->output_sample_rate_hz : 16000U;
  s->output_channels = out_ch;
  if (config->spotify_aes_encrypted) {
    ogg_aes_ctr_init(&s->aes, config->aes_key);
  }

  s->inbuf = block + struct_sz;
  s->out_pcm = (int16_t *)(s->inbuf + OGG_INPUT_BUFFER_CAPACITY);
  s->vorbis_alloc.alloc_buffer = (char *)((uint8_t *)s->out_pcm + out_bytes);
  s->vorbis_alloc.alloc_buffer_length_in_bytes = (int)arena_bytes;
  return s;
}

void iterate_kit_ogg_stream_close(struct iterate_kit_ogg_stream *stream) {
  if (stream == NULL) return;
  if (stream->vorbis != NULL) {
    stb_vorbis_close(stream->vorbis);
    stream->vorbis = NULL;
  }
  const iterate_kit_ogg_free_fn free_fn = stream->free_fn;
  void *alloc_context = stream->alloc_context;
  free_fn(stream, alloc_context);
}

static void consume_inbuf(struct iterate_kit_ogg_stream *s, size_t n) {
  if (n == 0U) return;
  if (n >= s->inbuf_len) {
    s->inbuf_len = 0U;
    return;
  }
  memmove(s->inbuf, s->inbuf + n, s->inbuf_len - n);
  s->inbuf_len -= n;
}

bool iterate_kit_ogg_stream_feed(
    struct iterate_kit_ogg_stream *stream,
    const uint8_t *data,
    size_t length,
    iterate_kit_ogg_pcm_cb pcm_cb,
    void *cb_context) {
  if (stream == NULL || (data == NULL && length > 0U)) return false;

  size_t offset = 0U;
  while (offset < length) {
    size_t space = OGG_INPUT_BUFFER_CAPACITY - stream->inbuf_len;
    if (space == 0U) {
      consume_inbuf(stream, 1U);
      space = 1U;
    }
    const size_t take = (length - offset < space) ? (length - offset) : space;
    memcpy(stream->inbuf + stream->inbuf_len, data + offset, take);
    if (stream->spotify_aes_encrypted) {
      ogg_aes_ctr_xor(&stream->aes, stream->inbuf + stream->inbuf_len, take);
    }
    stream->inbuf_len += take;
    stream->bytes_fed += take;
    offset += take;

    if (!stream->page0_checked) {
      if (stream->inbuf_len < 512U) continue;
      const size_t skip =
          iterate_kit_ogg_spotify_page0_len(stream->inbuf, stream->inbuf_len);
      if (skip > 0U && skip <= stream->inbuf_len) {
        consume_inbuf(stream, skip);
      }
      stream->page0_checked = true;
    }

    if (stream->vorbis == NULL) {
      int used = 0;
      int err = 0;
      stb_vorbis *v = stb_vorbis_open_pushdata(
          stream->inbuf, (int)stream->inbuf_len, &used, &err, &stream->vorbis_alloc);
      if (v != NULL) {
        stream->vorbis = v;
        consume_inbuf(stream, (size_t)used);
        const stb_vorbis_info info = stb_vorbis_get_info(v);
        stream->source_sample_rate_hz = info.sample_rate;
        stream->source_channels = (uint8_t)info.channels;
        resampler_init(
            &stream->resampler, info.sample_rate, stream->output_sample_rate_hz);
      } else if (err == VORBIS_need_more_data) {
        continue;
      } else {
        return false;
      }
    }

    while (stream->inbuf_len > 0U) {
      int channels = 0;
      float **outputs = NULL;
      int samples = 0;
      const int used = stb_vorbis_decode_frame_pushdata(
          stream->vorbis,
          stream->inbuf,
          (int)stream->inbuf_len,
          &channels,
          &outputs,
          &samples);
      if (used == 0) break;
      consume_inbuf(stream, (size_t)used);
      if (samples > 0 && outputs != NULL && pcm_cb != NULL) {
        size_t in_off = 0U;
        while (in_off < (size_t)samples) {
          const size_t chunk = ((size_t)samples - in_off < OGG_RESAMPLE_INPUT_CHUNK)
                                   ? ((size_t)samples - in_off)
                                   : OGG_RESAMPLE_INPUT_CHUNK;
          float *ptrs[2];
          ptrs[0] = outputs[0] + in_off;
          ptrs[1] = (channels >= 2) ? (outputs[1] + in_off) : (outputs[0] + in_off);
          const size_t out_frames = resample_float_to_i16(
              &stream->resampler,
              ptrs,
              channels,
              chunk,
              stream->out_pcm,
              OGG_OUTPUT_PCM_FRAMES,
              stream->output_channels);
          if (out_frames > 0U) {
            stream->pcm_frames_emitted += out_frames;
            pcm_cb(stream->out_pcm, out_frames, stream->output_channels, cb_context);
          }
          in_off += chunk;
        }
      }
    }
  }
  return true;
}

void iterate_kit_ogg_stream_stats(
    const struct iterate_kit_ogg_stream *stream,
    struct iterate_kit_ogg_stream_stats *out) {
  if (stream == NULL || out == NULL) return;
  memset(out, 0, sizeof(*out));
  out->total_allocated_bytes = stream->total_allocated_bytes;
  out->vorbis_arena_bytes = (size_t)stream->vorbis_alloc.alloc_buffer_length_in_bytes;
  out->source_sample_rate_hz = stream->source_sample_rate_hz;
  out->source_channels = stream->source_channels;
  out->bytes_fed = stream->bytes_fed;
  out->pcm_frames_emitted = stream->pcm_frames_emitted;
  out->header_parsed = stream->vorbis != NULL;
}
