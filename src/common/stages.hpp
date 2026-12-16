#pragma once
#include <cstdint>

namespace d3d12mtl::mtlstage {
constexpr uint64_t Vertex = 1ull << 0;
constexpr uint64_t Fragment = 1ull << 1;
constexpr uint64_t Tile = 1ull << 2;
constexpr uint64_t Object = 1ull << 3;
constexpr uint64_t Mesh = 1ull << 4;
constexpr uint64_t ResourceState = 1ull << 26;
constexpr uint64_t Dispatch = 1ull << 27;
constexpr uint64_t Blit = 1ull << 28;
constexpr uint64_t AccelerationStructure = 1ull << 29;
constexpr uint64_t MachineLearning = 1ull << 30;
constexpr uint64_t All = 0x7fffffffffffffffull;

constexpr uint32_t VisibilityNone = 0;
constexpr uint32_t VisibilityDevice = 1u << 0;
constexpr uint32_t VisibilityResourceAlias = 1u << 1;
}
