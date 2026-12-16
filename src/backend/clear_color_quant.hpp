#pragma once
#import <Metal/Metal.h>
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace d3d12mtl::backend {

inline double quantize_float_rtz(float input, uint32_t bits, bool is_signed) {
  if (std::isnan(input)) return static_cast<double>(input);
  if (!is_signed && input < 0.0f) return 0.0;
  const double mag = std::fabs(static_cast<double>(input));
  if (std::isinf(mag)) return static_cast<double>(input);
  if (mag == 0.0) return is_signed ? static_cast<double>(input) : 0.0;
  constexpr uint32_t exp_bits = 5;
  constexpr int bias = 15;
  const uint32_t frac_bits = bits - exp_bits - (is_signed ? 1u : 0u);
  const uint32_t exp_mask = (1u << exp_bits) - 1u;
  int exponent = 0;
  const double frac = std::frexp(mag, &exponent);
  const int biased = exponent - 1 + bias;
  double out = 0.0;
  if (biased >= static_cast<int>(exp_mask)) {
    out = std::ldexp(2.0 - std::ldexp(1.0, -static_cast<int>(frac_bits)), bias);
  } else if (biased <= 0) {
    const double q = std::floor(std::ldexp(mag, bias - 1 + static_cast<int>(frac_bits)));
    out = std::ldexp(q, -(bias - 1 + static_cast<int>(frac_bits)));
  } else {
    const double q = std::floor(std::ldexp(2.0 * frac - 1.0, static_cast<int>(frac_bits)));
    out = std::ldexp(1.0 + std::ldexp(q, -static_cast<int>(frac_bits)), exponent - 1);
  }
  return (is_signed && std::signbit(input)) ? -out : out;
}

inline double quantize_int_clear(float input, double lo, double hi) {
  if (std::isnan(input)) return 0.0;
  return std::trunc(std::clamp(static_cast<double>(input), lo, hi));
}

inline MTLClearColor make_d3d_clear_color(MTLPixelFormat f, const float c[4]) {
  switch (f) {
  case MTLPixelFormatR16Float:
  case MTLPixelFormatRG16Float:
  case MTLPixelFormatRGBA16Float:
    return MTLClearColorMake(quantize_float_rtz(c[0], 16, true), quantize_float_rtz(c[1], 16, true),
                             quantize_float_rtz(c[2], 16, true), quantize_float_rtz(c[3], 16, true));
  case MTLPixelFormatRG11B10Float:
    return MTLClearColorMake(quantize_float_rtz(c[0], 11, false), quantize_float_rtz(c[1], 11, false),
                             quantize_float_rtz(c[2], 10, false), 1.0);
  case MTLPixelFormatR8Sint:
  case MTLPixelFormatRG8Sint:
  case MTLPixelFormatRGBA8Sint:
    return MTLClearColorMake(quantize_int_clear(c[0], -128.0, 127.0), quantize_int_clear(c[1], -128.0, 127.0),
                             quantize_int_clear(c[2], -128.0, 127.0), quantize_int_clear(c[3], -128.0, 127.0));
  case MTLPixelFormatR8Uint:
  case MTLPixelFormatRG8Uint:
  case MTLPixelFormatRGBA8Uint:
    return MTLClearColorMake(quantize_int_clear(c[0], 0.0, 255.0), quantize_int_clear(c[1], 0.0, 255.0),
                             quantize_int_clear(c[2], 0.0, 255.0), quantize_int_clear(c[3], 0.0, 255.0));
  case MTLPixelFormatR16Sint:
  case MTLPixelFormatRG16Sint:
  case MTLPixelFormatRGBA16Sint:
    return MTLClearColorMake(quantize_int_clear(c[0], -32768.0, 32767.0), quantize_int_clear(c[1], -32768.0, 32767.0),
                             quantize_int_clear(c[2], -32768.0, 32767.0), quantize_int_clear(c[3], -32768.0, 32767.0));
  case MTLPixelFormatR16Uint:
  case MTLPixelFormatRG16Uint:
  case MTLPixelFormatRGBA16Uint:
    return MTLClearColorMake(quantize_int_clear(c[0], 0.0, 65535.0), quantize_int_clear(c[1], 0.0, 65535.0),
                             quantize_int_clear(c[2], 0.0, 65535.0), quantize_int_clear(c[3], 0.0, 65535.0));
  case MTLPixelFormatRGB10A2Uint:
    return MTLClearColorMake(quantize_int_clear(c[0], 0.0, 1023.0), quantize_int_clear(c[1], 0.0, 1023.0),
                             quantize_int_clear(c[2], 0.0, 1023.0), quantize_int_clear(c[3], 0.0, 3.0));
  case MTLPixelFormatR32Sint:
  case MTLPixelFormatRG32Sint:
  case MTLPixelFormatRGBA32Sint:
    return MTLClearColorMake(quantize_int_clear(c[0], -2147483648.0, 2147483647.0),
                             quantize_int_clear(c[1], -2147483648.0, 2147483647.0),
                             quantize_int_clear(c[2], -2147483648.0, 2147483647.0),
                             quantize_int_clear(c[3], -2147483648.0, 2147483647.0));
  case MTLPixelFormatR32Uint:
  case MTLPixelFormatRG32Uint:
  case MTLPixelFormatRGBA32Uint:
    return MTLClearColorMake(quantize_int_clear(c[0], 0.0, 4294967295.0),
                             quantize_int_clear(c[1], 0.0, 4294967295.0),
                             quantize_int_clear(c[2], 0.0, 4294967295.0),
                             quantize_int_clear(c[3], 0.0, 4294967295.0));
  default:
    return MTLClearColorMake(c[0], c[1], c[2], c[3]);
  }
}

}
