#pragma once
#include <stdint.h>
int decode_bc7(const uint8_t*, uint32_t, uint32_t, uint32_t*);
int decode_bc6h_float(const uint8_t *data, uint32_t width, uint32_t height, bool is_signed,
                      float *rgba_out);
// Packed in RGBA byte order, unlike decode_bc7.
int decode_bc6h(const uint8_t *data, uint32_t width, uint32_t height, bool is_signed,
                uint32_t *rgba_out);
