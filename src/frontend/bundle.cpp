#include "frontend.hpp"
#include "bundle.hpp"

namespace d3d12mtl {

void CommandList::replay_bundle(CommandList *b) {
  if (!b || closed_ || type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE || b->type_ != D3D12_COMMAND_LIST_TYPE_BUNDLE || !b->closed_)
    return;
  const uint32_t saved_vim = view_instance_mask_;
  bool bundle_set_vim = false;
  SetViewInstanceMask(0);
  for (const BundleOp &op : b->bundle_ops_) {
    switch (op.kind) {
    case BundleOpKind::SetPso:
      SetPipelineState(static_cast<ID3D12PipelineState *>(op.ptr0));
      break;
    case BundleOpKind::SetGraphicsRootSig:
      SetGraphicsRootSignature(static_cast<ID3D12RootSignature *>(op.ptr0));
      break;
    case BundleOpKind::SetComputeRootSig:
      SetComputeRootSignature(static_cast<ID3D12RootSignature *>(op.ptr0));
      break;
    case BundleOpKind::SetGraphicsRootConst:
      if (!op.bytes.empty())
        SetGraphicsRoot32BitConstants(op.u32_0, (UINT)(op.bytes.size() / 4), op.bytes.data(), op.u32_1);
      break;
    case BundleOpKind::SetComputeRootConst:
      if (!op.bytes.empty())
        SetComputeRoot32BitConstants(op.u32_0, (UINT)(op.bytes.size() / 4), op.bytes.data(), op.u32_1);
      break;
    case BundleOpKind::SetGraphicsRootView:
      if (op.u32_1 == 0) SetGraphicsRootConstantBufferView(op.u32_0, op.u64_0);
      else if (op.u32_1 == 1) SetGraphicsRootShaderResourceView(op.u32_0, op.u64_0);
      else SetGraphicsRootUnorderedAccessView(op.u32_0, op.u64_0);
      break;
    case BundleOpKind::SetComputeRootView:
      if (op.u32_1 == 0) SetComputeRootConstantBufferView(op.u32_0, op.u64_0);
      else if (op.u32_1 == 1) SetComputeRootShaderResourceView(op.u32_0, op.u64_0);
      else SetComputeRootUnorderedAccessView(op.u32_0, op.u64_0);
      break;
    case BundleOpKind::SetGraphicsRootTable:
      SetGraphicsRootDescriptorTable(op.u32_0, D3D12_GPU_DESCRIPTOR_HANDLE{op.u64_0});
      break;
    case BundleOpKind::SetComputeRootTable:
      SetComputeRootDescriptorTable(op.u32_0, D3D12_GPU_DESCRIPTOR_HANDLE{op.u64_0});
      break;
    case BundleOpKind::SetDescriptorHeaps: {
      ID3D12DescriptorHeap *hs[2] = {static_cast<ID3D12DescriptorHeap *>(op.ptr0),
                                     static_cast<ID3D12DescriptorHeap *>(op.ptr1)};
      SetDescriptorHeaps(op.u32_0, hs);
      break;
    }
    case BundleOpKind::SetTopology:
      IASetPrimitiveTopology((D3D12_PRIMITIVE_TOPOLOGY)op.u32_0);
      break;
    case BundleOpKind::SetIndexBuffer:
      if (op.u32_0 == 0) {
        IASetIndexBuffer(nullptr);
      } else {
        D3D12_INDEX_BUFFER_VIEW ibv = {op.u64_0, op.u32_1, (DXGI_FORMAT)op.u32_2};
        IASetIndexBuffer(&ibv);
      }
      break;
    case BundleOpKind::SetVertexBuffers:
      if (!op.bytes.empty()) {
        IASetVertexBuffers(op.u32_0, op.u32_1, reinterpret_cast<const D3D12_VERTEX_BUFFER_VIEW *>(op.bytes.data()));
      }
      break;
    case BundleOpKind::SetBlendFactor:
      OMSetBlendFactor(op.u32_0 ? op.f32 : nullptr);
      break;
    case BundleOpKind::SetStencilRef:
      if (op.u32_1 & 0x100u) OMSetFrontAndBackStencilRef(op.u32_0, op.u32_1 & 0xffu);
      else OMSetStencilRef(op.u32_0);
      break;
    case BundleOpKind::DrawInstanced:
      DrawInstanced(op.u32_0, op.u32_1, op.u32_2, op.u32_3);
      break;
    case BundleOpKind::DrawIndexedInstanced:
      DrawIndexedInstanced(op.u32_0, op.u32_1, op.u32_2, op.i32_0, op.u32_3);
      break;
    case BundleOpKind::Dispatch:
      Dispatch(op.u32_0, op.u32_1, op.u32_2);
      break;
    case BundleOpKind::DispatchMesh:
      DispatchMesh(op.u32_0, op.u32_1, op.u32_2);
      break;
    case BundleOpKind::ExecuteIndirect:
      ExecuteIndirect(static_cast<ID3D12CommandSignature *>(op.ptr0), op.u32_0,
                      static_cast<ID3D12Resource *>(op.ptr1), op.u64_0,
                      static_cast<ID3D12Resource *>(op.ptr2), op.u64_1);
      break;
    case BundleOpKind::BeginQuery:
      BeginQuery(static_cast<ID3D12QueryHeap *>(op.ptr0), (D3D12_QUERY_TYPE)op.u32_0, op.u32_1);
      break;
    case BundleOpKind::EndQuery:
      EndQuery(static_cast<ID3D12QueryHeap *>(op.ptr0), (D3D12_QUERY_TYPE)op.u32_0, op.u32_1);
      break;
    case BundleOpKind::ResolveQueryData:
      ResolveQueryData(static_cast<ID3D12QueryHeap *>(op.ptr0), (D3D12_QUERY_TYPE)op.u32_0, op.u32_1, op.u32_2,
                       static_cast<ID3D12Resource *>(op.ptr1), op.u64_0);
      break;
    case BundleOpKind::SetPipelineState1:
      SetPipelineState1(static_cast<ID3D12StateObject *>(op.ptr0));
      break;
    case BundleOpKind::DispatchRays:
      if (op.bytes.size() == sizeof(D3D12_DISPATCH_RAYS_DESC))
        DispatchRays(reinterpret_cast<const D3D12_DISPATCH_RAYS_DESC *>(op.bytes.data()));
      break;
    case BundleOpKind::SetDepthBounds:
      OMSetDepthBounds(op.f32[0], op.f32[1]);
      break;
    case BundleOpKind::SetDepthBias:
      RSSetDepthBias(op.f32[0], op.f32[1], op.f32[2]);
      break;
    case BundleOpKind::SetViewInstanceMask:
      bundle_set_vim = true;
      SetViewInstanceMask(op.u32_0);
      break;
    }
  }
  if (!bundle_set_vim) SetViewInstanceMask(saved_vim);
}

void STDMETHODCALLTYPE CommandList::ExecuteBundle(ID3D12GraphicsCommandList *pCommandList) {
  replay_bundle(static_cast<CommandList *>(pCommandList));
}

}
