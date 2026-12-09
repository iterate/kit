#include "iterate/kit/platforms/wake_word.h"
#include "wake_word_bundle.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct iterate_kit_wake_word_model_image {
  unsigned char bytes[256];
  size_t size;
};

struct iterate_kit_wake_word_model_file {
  FILE *file;
  size_t size;
};

static bool iterate_kit_wake_word_model_read(
    void *context, size_t offset, void *destination, size_t length) {
  const struct iterate_kit_wake_word_model_image *image = context;
  if (offset > image->size || length > image->size - offset) return false;
  memcpy(destination, image->bytes + offset, length);
  return true;
}

static bool iterate_kit_wake_word_model_read_failure(
    void *context, size_t offset, void *destination, size_t length) {
  (void)context;
  (void)offset;
  (void)destination;
  (void)length;
  return false;
}

static bool iterate_kit_wake_word_model_file_read(
    void *context, size_t offset, void *destination, size_t length) {
  struct iterate_kit_wake_word_model_file *file = context;
  return offset <= file->size && length <= file->size - offset &&
      fseek(file->file, (long)offset, SEEK_SET) == 0 &&
      fread(destination, 1U, length, file->file) == length;
}

static void iterate_kit_wake_word_model_u32(
    struct iterate_kit_wake_word_model_image *image, size_t offset, uint32_t value) {
  image->bytes[offset] = (unsigned char)value;
  image->bytes[offset + 1U] = (unsigned char)(value >> 8);
  image->bytes[offset + 2U] = (unsigned char)(value >> 16);
  image->bytes[offset + 3U] = (unsigned char)(value >> 24);
}

static void iterate_kit_wake_word_model_string(
    struct iterate_kit_wake_word_model_image *image, size_t offset, const char *value) {
  memcpy(image->bytes + offset, value, strlen(value));
}

static struct iterate_kit_wake_word_model_image iterate_kit_wake_word_valid_model(void) {
  struct iterate_kit_wake_word_model_image image = {.size = 163U};
  iterate_kit_wake_word_model_u32(&image, 0U, 1U);
  iterate_kit_wake_word_model_string(&image, 4U, "wn9_jarvis_tts");
  iterate_kit_wake_word_model_u32(&image, 36U, 3U);
  const char *names[] = {"wn9_data", "wn9_index", "_MODEL_INFO_"};
  for (size_t i = 0; i < 3U; ++i) {
    const size_t record = 40U + i * 40U;
    iterate_kit_wake_word_model_string(&image, record, names[i]);
    iterate_kit_wake_word_model_u32(&image, record + 32U, 160U + i);
    iterate_kit_wake_word_model_u32(&image, record + 36U, 1U);
  }
  return image;
}

/** Recording consumer proves actual sample order, including frame crossings. */
struct iterate_kit_wake_word_test {
  size_t chunk;
  size_t consumed;
  size_t stop_after;
};

static bool iterate_kit_wake_word_test_consume(void *context, int16_t *samples) {
  struct iterate_kit_wake_word_test *test = context;
  for (size_t i = 0; i < test->chunk; ++i) assert(samples[i] == (int16_t)(test->consumed + i));
  test->consumed += test->chunk;
  return test->stop_after == 0U || test->consumed < test->stop_after;
}

static void iterate_kit_wake_word_test_chunks(void) {
  const struct {
    size_t chunk, slices[4], consumed, remaining, stop_after;
  } rows[] = {
    {512, {320, 320, 320, 320}, 1024, 256, 0},
    {160, {320, 320, 0, 0}, 640, 0, 0},
    {320, {319, 1, 0, 0}, 320, 0, 0},
    {512, {1, 511, 513, 7}, 1024, 8, 0},
    {480, {320, 320, 320, 0}, 960, 0, 0},
    {512, {320, 0, 0, 0}, 0, 320, 0},
    {1, {3, 0, 0, 0}, 3, 0, 0},
    {320, {960, 0, 0, 0}, 320, 0, 320},
    {512, {0, 0, 0, 0}, 0, 0, 0},
  };
  int16_t source[2048], scratch[512];
  for (size_t i = 0; i < 2048; ++i) source[i] = (int16_t)i;
  for (size_t r = 0; r < sizeof(rows) / sizeof(rows[0]); ++r) {
    struct iterate_kit_wake_word_buffer buffer = {scratch, rows[r].chunk, 0};
    struct iterate_kit_wake_word_test test = {rows[r].chunk, 0, rows[r].stop_after};
    size_t offset = 0;
    for (size_t s = 0; s < 4; ++s) {
      assert(iterate_kit_wake_word_buffer_feed(&buffer, source + offset,
          rows[r].slices[s], iterate_kit_wake_word_test_consume, &test));
      offset += rows[r].slices[s];
    }
    assert(test.consumed == rows[r].consumed);
    assert(buffer.used == rows[r].remaining);
    for (size_t i = 0; i < buffer.used; ++i) assert(scratch[i] == source[test.consumed + i]);
  }
  /* A pause discards an incomplete old word, never joins it to new capture. */
  struct iterate_kit_wake_word_buffer buffer = {scratch, 512, 0};
  struct iterate_kit_wake_word_test test = {512, 0, 0};
  assert(iterate_kit_wake_word_buffer_feed(&buffer, source, 319,
      iterate_kit_wake_word_test_consume, &test));
  buffer.used = 0;
  assert(iterate_kit_wake_word_buffer_feed(&buffer, source, 512,
      iterate_kit_wake_word_test_consume, &test));
  assert(test.consumed == 512 && buffer.used == 0);
}

static void iterate_kit_wake_word_test_invalid(void) {
  int16_t scratch[8] = {0};
  const struct { size_t capacity, used; bool valid; } rows[] = {
    {0, 0, false}, {8, 8, false}, {8, 9, false},
    {SIZE_MAX, 0, false}, {8, 0, true}, {8, 7, true},
  };
  for (size_t r = 0; r < sizeof(rows) / sizeof(rows[0]); ++r) {
    struct iterate_kit_wake_word_buffer buffer = {scratch, rows[r].capacity, rows[r].used};
    assert(iterate_kit_wake_word_buffer_feed(&buffer, NULL, 0,
        iterate_kit_wake_word_test_consume, NULL) == rows[r].valid);
    assert(buffer.used == rows[r].used);
    assert(!iterate_kit_wake_word_buffer_feed(&buffer, NULL, 1,
        iterate_kit_wake_word_test_consume, NULL));
    assert(!iterate_kit_wake_word_buffer_feed(&buffer, scratch, 1, NULL, NULL));
  }
  struct iterate_kit_wake_word_buffer buffer = {NULL, 8, 0};
  assert(!iterate_kit_wake_word_buffer_feed(&buffer, scratch, 1,
      iterate_kit_wake_word_test_consume, NULL));
  assert(!iterate_kit_wake_word_buffer_feed(NULL, scratch, 1,
      iterate_kit_wake_word_test_consume, NULL));
}

static void iterate_kit_wake_word_test_model_partition(void) {
  struct iterate_kit_wake_word_model_image image = iterate_kit_wake_word_valid_model();
  assert(iterate_kit_wake_word_model_partition_valid(
      image.size, iterate_kit_wake_word_model_read, &image, "wn9_jarvis_tts"));

  image.size = 3U; /* Count itself is truncated. */
  assert(!iterate_kit_wake_word_model_partition_valid(
      image.size, iterate_kit_wake_word_model_read, &image, "wn9_jarvis_tts"));
  image = iterate_kit_wake_word_valid_model();
  iterate_kit_wake_word_model_u32(&image, 0U, UINT32_MAX); /* Unbounded parser allocation. */
  assert(!iterate_kit_wake_word_model_partition_valid(
      image.size, iterate_kit_wake_word_model_read, &image, "wn9_jarvis_tts"));
  image = iterate_kit_wake_word_valid_model();
  image.size = 39U; /* Partial model header. */
  assert(!iterate_kit_wake_word_model_partition_valid(
      image.size, iterate_kit_wake_word_model_read, &image, "wn9_jarvis_tts"));
  image = iterate_kit_wake_word_valid_model();
  image.size = 79U; /* Partial file header. */
  assert(!iterate_kit_wake_word_model_partition_valid(
      image.size, iterate_kit_wake_word_model_read, &image, "wn9_jarvis_tts"));
  image = iterate_kit_wake_word_valid_model();
  image.bytes[40U] = 'x'; image.bytes[41U] = 'x'; image.bytes[42U] = 'x';
  image.bytes[43U] = 'x'; image.bytes[44U] = 'x'; image.bytes[45U] = 'x';
  image.bytes[46U] = 'x'; image.bytes[47U] = 'x'; /* Target data is missing. */
  assert(!iterate_kit_wake_word_model_partition_valid(
      image.size, iterate_kit_wake_word_model_read, &image, "wn9_jarvis_tts"));
  image = iterate_kit_wake_word_valid_model();
  iterate_kit_wake_word_model_u32(&image, 72U, 159U); /* Points into header. */
  assert(!iterate_kit_wake_word_model_partition_valid(
      image.size, iterate_kit_wake_word_model_read, &image, "wn9_jarvis_tts"));
  image = iterate_kit_wake_word_valid_model();
  iterate_kit_wake_word_model_u32(&image, 112U, UINT32_MAX); /* File starts after flash. */
  assert(!iterate_kit_wake_word_model_partition_valid(
      image.size, iterate_kit_wake_word_model_read, &image, "wn9_jarvis_tts"));
  image = iterate_kit_wake_word_valid_model();
  iterate_kit_wake_word_model_u32(&image, 116U, UINT32_MAX); /* File length overflows flash. */
  assert(!iterate_kit_wake_word_model_partition_valid(
      image.size, iterate_kit_wake_word_model_read, &image, "wn9_jarvis_tts"));
  image = iterate_kit_wake_word_valid_model();
  memset(image.bytes + 40U, 'x', 32U); /* esp-sr strcmp needs a terminator. */
  assert(!iterate_kit_wake_word_model_partition_valid(
      image.size, iterate_kit_wake_word_model_read, &image, "wn9_jarvis_tts"));
  image = iterate_kit_wake_word_valid_model();
  iterate_kit_wake_word_model_string(&image, 80U, "wn9_data"); /* Duplicate required file. */
  assert(!iterate_kit_wake_word_model_partition_valid(
      image.size, iterate_kit_wake_word_model_read, &image, "wn9_jarvis_tts"));
  image = iterate_kit_wake_word_valid_model();
  iterate_kit_wake_word_model_u32(&image, 156U, 4097U); /* Loader copies metadata. */
  assert(!iterate_kit_wake_word_model_partition_valid(
      UINT32_MAX, iterate_kit_wake_word_model_read, &image, "wn9_jarvis_tts"));
  image = iterate_kit_wake_word_valid_model();
  image.size = 196U;
  iterate_kit_wake_word_model_u32(&image, 0U, 2U);
  iterate_kit_wake_word_model_string(&image, 160U, "wn9_jarvis_tts");
  iterate_kit_wake_word_model_u32(&image, 192U, 1U); /* Duplicate model name. */
  assert(!iterate_kit_wake_word_model_partition_valid(
      image.size, iterate_kit_wake_word_model_read, &image, "wn9_jarvis_tts"));
  assert(!iterate_kit_wake_word_model_partition_valid(
      image.size, iterate_kit_wake_word_model_read_failure, &image, "wn9_jarvis_tts"));
  unsigned char blank[4] = {0};
  struct iterate_kit_wake_word_model_image empty = {.size = sizeof(blank)};
  memcpy(empty.bytes, blank, sizeof(blank));
  assert(!iterate_kit_wake_word_model_partition_valid(
      empty.size, iterate_kit_wake_word_model_read, &empty, "wn9_jarvis_tts"));
}

static void iterate_kit_wake_word_test_generated_model_partition(void) {
  const char test_suffix[] = "/tests/wake_word_test.c";
  const char *const generated_suffixes[] = {
    "/targets/satellite1/build/srmodels/srmodels.bin",
    "/targets/havpe/build/srmodels/srmodels.bin",
  };
  const char *test_path = strstr(__FILE__, test_suffix);
  if (test_path == NULL) return; /* Relative compiler paths cannot locate a build artifact. */
  const size_t prefix = (size_t)(test_path - __FILE__);
  for (size_t i = 0; i < sizeof(generated_suffixes) / sizeof(generated_suffixes[0]); ++i) {
    char path[1024];
    const size_t suffix_length = strlen(generated_suffixes[i]) + 1U;
    assert(prefix + suffix_length <= sizeof(path));
    memcpy(path, __FILE__, prefix);
    memcpy(path + prefix, generated_suffixes[i], suffix_length);
    FILE *file = fopen(path, "rb");
    if (file == NULL) continue; /* Host CI does not materialize target build outputs. */
    assert(fseek(file, 0L, SEEK_END) == 0);
    const long length = ftell(file);
    assert(length > 0L);
    rewind(file);
    struct iterate_kit_wake_word_model_file image = {file, (size_t)length};
    assert(iterate_kit_wake_word_model_partition_valid(
        image.size, iterate_kit_wake_word_model_file_read, &image, "wn9_jarvis_tts"));
    assert(fclose(file) == 0);
  }
}

static void iterate_kit_wake_word_test_ikww_bundle(void) {
  /* Standard IEEE CRC32 check vector: "123456789" -> 0xCBF43926 */
  const uint8_t check_vec[] = "123456789";
  assert(iterate_kit_ww_bundle_crc32(check_vec, 9U) == 0xCBF43926u);

  /* Reject empty / truncated / wrong magic buffers. */
  struct iterate_kit_ww_bundle_info info = {0};
  uint8_t tiny[32] = {0};
  assert(!iterate_kit_ww_bundle_validate(NULL, 0U, &info));
  assert(!iterate_kit_ww_bundle_validate(tiny, 16U, &info));
  assert(!iterate_kit_ww_bundle_validate(tiny, sizeof(tiny), &info));

  /* Validate the real generated iterate-pack.ikww if present in the repo. */
  const char test_suffix[] = "/firmware/tests/wake_word_test.c";
  const char bundle_suffix[] = "/wakeword-lab/runs/iterate-pack.ikww";
  const char *test_path = strstr(__FILE__, test_suffix);
  if (test_path == NULL) return;
  const size_t prefix = (size_t)(test_path - __FILE__);
  char path[1024];
  const size_t suffix_len = strlen(bundle_suffix) + 1U;
  assert(prefix + suffix_len <= sizeof(path));
  memcpy(path, __FILE__, prefix);
  memcpy(path + prefix, bundle_suffix, suffix_len);
  FILE *file = fopen(path, "rb");
  if (file == NULL) return; /* Host CI without trained bundles skips this check. */
  assert(fseek(file, 0L, SEEK_END) == 0);
  const long length = ftell(file);
  assert(length > ITERATE_KIT_WW_BUNDLE_HEADER_SIZE);
  rewind(file);
  uint8_t *buf = malloc((size_t)length);
  assert(buf != NULL);
  assert(fread(buf, 1U, (size_t)length, file) == (size_t)length);
  assert(fclose(file) == 0);

  /* Valid bundle parses all 4 wake words and their route contexts. */
  assert(iterate_kit_ww_bundle_validate(buf, (size_t)length, &info));
  assert(info.version == 1U);
  assert(info.model_count >= 4U);
  assert(info.total_bytes == (uint32_t)length);

  struct iterate_kit_ww_bundle_entry entries[ITERATE_KIT_WW_BUNDLE_MAX_MODELS];
  size_t count = 0U;
  assert(iterate_kit_ww_bundle_parse(
      buf, (size_t)length, entries, ITERATE_KIT_WW_BUNDLE_MAX_MODELS, &count));
  assert(count >= 4U);
  assert(strcmp(entries[0].name, "iterate") == 0);
  assert(strcmp(entries[0].route_context, "/agents/main") == 0);
  assert(entries[0].model.default_threshold > 0.0f && entries[0].model.default_threshold <= 1.0f);
  assert(entries[0].model.default_window_frames >= 1U);
  assert(entries[0].model.blocks[0].dilation == 1U);
  assert(entries[0].model.stem_q != NULL);
  assert(entries[0].model.head_q != NULL);
  assert(strcmp(entries[1].name, "ok_iterate") == 0);
  assert(strcmp(entries[1].route_context, "/agents/main") == 0);
  assert(strcmp(entries[2].name, "jeeves") == 0);
  assert(strcmp(entries[2].route_context, "/agents/butler") == 0);
  assert(strcmp(entries[3].name, "ok_jeeves") == 0);
  assert(strcmp(entries[3].route_context, "/agents/butler") == 0);

  /* Truncation fails validation. */
  assert(!iterate_kit_ww_bundle_validate(buf, (size_t)length - 1U, &info));

  /* Single-bit flip in payload fails CRC32 validation. */
  buf[length - 1] ^= 0x01U;
  assert(!iterate_kit_ww_bundle_validate(buf, (size_t)length, &info));
  buf[length - 1] ^= 0x01U;
  assert(iterate_kit_ww_bundle_validate(buf, (size_t)length, &info));

  /* Bad magic fails validation. */
  buf[0] = 'X';
  assert(!iterate_kit_ww_bundle_validate(buf, (size_t)length, &info));

  free(buf);
}

int main(void) {
  iterate_kit_wake_word_test_chunks();
  iterate_kit_wake_word_test_invalid();
  iterate_kit_wake_word_test_model_partition();
  iterate_kit_wake_word_test_generated_model_partition();
  iterate_kit_wake_word_test_ikww_bundle();
  return 0;
}
