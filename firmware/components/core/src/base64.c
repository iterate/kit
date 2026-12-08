#include "iterate/kit/base64.h"

static const char b64_alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t iterate_kit_base64_encode(
    const uint8_t *input,
    size_t input_length,
    char *output,
    size_t output_capacity) {
  if ((input == NULL && input_length != 0U) || output == NULL) {
    return 0U;
  }
  const size_t required = ((input_length + 2U) / 3U) * 4U;
  if (output_capacity < required) {
    return 0U;
  }
  size_t out = 0U;
  for (size_t i = 0U; i < input_length; i += 3U) {
    const uint32_t a = input[i];
    const uint32_t b = (i + 1U < input_length) ? input[i + 1U] : 0U;
    const uint32_t c = (i + 2U < input_length) ? input[i + 2U] : 0U;
    const uint32_t triple = (a << 16U) | (b << 8U) | c;
    output[out++] = b64_alphabet[(triple >> 18U) & 0x3FU];
    output[out++] = b64_alphabet[(triple >> 12U) & 0x3FU];
    output[out++] = (i + 1U < input_length) ? b64_alphabet[(triple >> 6U) & 0x3FU] : '=';
    output[out++] = (i + 2U < input_length) ? b64_alphabet[triple & 0x3FU] : '=';
  }
  return out;
}

static int decode_sextet(char ch) {
  if (ch >= 'A' && ch <= 'Z') return ch - 'A';
  if (ch >= 'a' && ch <= 'z') return (ch - 'a') + 26;
  if (ch >= '0' && ch <= '9') return (ch - '0') + 52;
  if (ch == '+') return 62;
  if (ch == '/') return 63;
  return -1;
}

bool iterate_kit_base64_decode(
    const char *input,
    size_t input_length,
    uint8_t *output,
    size_t output_capacity,
    size_t *output_length) {
  if (input == NULL || output == NULL || output_length == NULL) {
    return false;
  }
  if ((input_length % 4U) != 0U) {
    return false;
  }
  size_t out = 0U;
  for (size_t i = 0U; i < input_length; i += 4U) {
    const int s0 = decode_sextet(input[i]);
    const int s1 = decode_sextet(input[i + 1U]);
    if (s0 < 0 || s1 < 0) return false;
    const bool pad2 = (input[i + 2U] == '=');
    const bool pad3 = (input[i + 3U] == '=');
    if (pad2 && !pad3) return false;
    if ((pad2 || pad3) && (i + 4U != input_length)) return false;
    const int s2 = pad2 ? 0 : decode_sextet(input[i + 2U]);
    const int s3 = pad3 ? 0 : decode_sextet(input[i + 3U]);
    if (s2 < 0 || s3 < 0) return false;
    const uint32_t triple =
        ((uint32_t)s0 << 18U) | ((uint32_t)s1 << 12U) | ((uint32_t)s2 << 6U) | (uint32_t)s3;
    const size_t bytes = pad2 ? 1U : (pad3 ? 2U : 3U);
    if (out + bytes > output_capacity) return false;
    output[out++] = (uint8_t)((triple >> 16U) & 0xFFU);
    if (bytes >= 2U) output[out++] = (uint8_t)((triple >> 8U) & 0xFFU);
    if (bytes >= 3U) output[out++] = (uint8_t)(triple & 0xFFU);
  }
  *output_length = out;
  return true;
}
