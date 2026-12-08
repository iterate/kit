#ifndef ITERATE_KIT_BASE64_H
#define ITERATE_KIT_BASE64_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

size_t iterate_kit_base64_encode(
    const uint8_t *input,
    size_t input_length,
    char *output,
    size_t output_capacity);

bool iterate_kit_base64_decode(
    const char *input,
    size_t input_length,
    uint8_t *output,
    size_t output_capacity,
    size_t *output_length);

#ifdef __cplusplus
}
#endif

#endif
