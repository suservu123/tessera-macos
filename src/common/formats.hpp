#pragma once
#include <cstdint>

#define D3DMTL_PIXEL_FORMATS(X) \
  X(A8Unorm, 1) \
  X(R8Unorm, 10) \
  X(R8Snorm, 12) \
  X(R8Uint, 13) \
  X(R8Sint, 14) \
  X(R16Unorm, 20) \
  X(R16Snorm, 22) \
  X(R16Uint, 23) \
  X(R16Sint, 24) \
  X(R16Float, 25) \
  X(RG8Unorm, 30) \
  X(RG8Snorm, 32) \
  X(RG8Uint, 33) \
  X(RG8Sint, 34) \
  X(B5G6R5Unorm, 40) \
  X(A1BGR5Unorm, 41) \
  X(ABGR4Unorm, 42) \
  X(BGR5A1Unorm, 43) \
  X(R32Uint, 53) \
  X(R32Sint, 54) \
  X(R32Float, 55) \
  X(RG16Unorm, 60) \
  X(RG16Snorm, 62) \
  X(RG16Uint, 63) \
  X(RG16Sint, 64) \
  X(RG16Float, 65) \
  X(RGBA8Unorm, 70) \
  X(RGBA8Unorm_sRGB, 71) \
  X(RGBA8Snorm, 72) \
  X(RGBA8Uint, 73) \
  X(RGBA8Sint, 74) \
  X(BGRA8Unorm, 80) \
  X(BGRA8Unorm_sRGB, 81) \
  X(RGB10A2Unorm, 90) \
  X(RGB10A2Uint, 91) \
  X(BGR10A2Unorm, 94) \
  X(RG11B10Float, 92) \
  X(RGB9E5Float, 93) \
  X(RG32Uint, 103) \
  X(RG32Sint, 104) \
  X(RG32Float, 105) \
  X(RGBA16Unorm, 110) \
  X(RGBA16Snorm, 112) \
  X(RGBA16Uint, 113) \
  X(RGBA16Sint, 114) \
  X(RGBA16Float, 115) \
  X(RGBA32Uint, 123) \
  X(RGBA32Sint, 124) \
  X(RGBA32Float, 125) \
  X(BC1_RGBA, 130) \
  X(BC1_RGBA_sRGB, 131) \
  X(BC2_RGBA, 132) \
  X(BC2_RGBA_sRGB, 133) \
  X(BC3_RGBA, 134) \
  X(BC3_RGBA_sRGB, 135) \
  X(BC4_RUnorm, 140) \
  X(BC4_RSnorm, 141) \
  X(BC5_RGUnorm, 142) \
  X(BC5_RGSnorm, 143) \
  X(BC6H_RGBFloat, 150) \
  X(BC6H_RGBUfloat, 151) \
  X(BC7_RGBAUnorm, 152) \
  X(BC7_RGBAUnorm_sRGB, 153) \
  X(Depth16Unorm, 250) \
  X(Depth32Float, 252) \
  X(Stencil8, 253) \
  X(Depth32Float_Stencil8, 260) \
  X(X32_Stencil8, 261)

namespace d3d12mtl::mtlfmt {
constexpr uint32_t Invalid = 0;
#define D3DMTL_FMT_CONST(name, value) constexpr uint32_t name = value;
D3DMTL_PIXEL_FORMATS(D3DMTL_FMT_CONST)
#undef D3DMTL_FMT_CONST
}

namespace d3d12mtl::mtlvtx {
constexpr uint32_t Invalid = 0, UChar4 = 3, UChar2Normalized = 7, UChar4Normalized = 9, UShort2Normalized = 19,
                   UShort4Normalized = 21, Short2Normalized = 22, Short4Normalized = 24, Half2 = 25, Half4 = 27,
                   Float = 28, Float2 = 29, Float3 = 30, Float4 = 31, Int = 32, Int2 = 33, Int3 = 34, Int4 = 35,
                   UInt = 36, UInt2 = 37, UInt3 = 38, UInt4 = 39, UInt1010102Normalized = 41,
                   UChar4Normalized_BGRA = 42, Half = 53, FloatRG11B10 = 54, UChar2 = 1, Char2 = 4, Char4 = 6,
                   Char2Normalized = 10, Char4Normalized = 12, UShort2 = 13, UShort4 = 15, Short2 = 16, Short4 = 18,
                   UChar = 45, Char = 46, UCharNormalized = 47, CharNormalized = 48, UShort = 49, Short = 50,
                   UShortNormalized = 51, ShortNormalized = 52;
}

namespace d3d12mtl::mtltex {
constexpr uint32_t Type1D = 0, Type1DArray = 1, Type2D = 2, Type2DArray = 3, Type2DMultisample = 4, TypeCube = 5,
                   TypeCubeArray = 6, Type3D = 7, Type2DMultisampleArray = 8;
}
