#pragma once
#include <cstdint>
#include <vector>

namespace d3d12mtl {

enum class BundleOpKind : uint8_t {
  SetPso,
  SetGraphicsRootSig,
  SetComputeRootSig,
  SetGraphicsRootConst,
  SetComputeRootConst,
  SetGraphicsRootView,
  SetComputeRootView,
  SetGraphicsRootTable,
  SetComputeRootTable,
  SetDescriptorHeaps,
  SetTopology,
  SetIndexBuffer,
  SetVertexBuffers,
  SetBlendFactor,
  SetStencilRef,
  DrawInstanced,
  DrawIndexedInstanced,
  Dispatch,
  DispatchMesh,
  ExecuteIndirect,
  BeginQuery,
  EndQuery,
  ResolveQueryData,
  SetPipelineState1,
  DispatchRays,
  SetDepthBounds,
  SetDepthBias,
  SetViewInstanceMask,
};

struct BundleOp {
  BundleOpKind kind = BundleOpKind::SetPso;
  void *ptr0 = nullptr;
  void *ptr1 = nullptr;
  void *ptr2 = nullptr;
  uint64_t u64_0 = 0;
  uint64_t u64_1 = 0;
  uint32_t u32_0 = 0;
  uint32_t u32_1 = 0;
  uint32_t u32_2 = 0;
  uint32_t u32_3 = 0;
  int32_t i32_0 = 0;
  float f32[4] = {};
  std::vector<uint8_t> bytes;
};

}
