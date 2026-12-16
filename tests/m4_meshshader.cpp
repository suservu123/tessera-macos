#include "test_common.hpp"
#include "meshshader_as.h"
#include "meshshader_ms.h"
#include "meshshader_ms1.h"
#include "meshshader_ps.h"
#include "meshshader_as68.h"
#include "meshshader_ms68.h"
#include "meshshader_ms1_68.h"
#include "meshshader_ps68.h"

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE T, class V> struct alignas(void *) Sub {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = T;
  V v;
};
struct Stream {
  Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature *> rs;
  Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, D3D12_SHADER_BYTECODE> as;
  Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
  Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
  Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> rtf;
  Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rast;
  Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> ds;
};

int main() {
  Gpu g;
  HR(g.init());
  D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7 = {};
  HR(g.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7)));
  CHECK(o7.MeshShaderTier == D3D12_MESH_SHADER_TIER_1, "mesh shader tier 1 reported (%d)", (int)o7.MeshShaderTier);
  D3D12_FEATURE_DATA_SHADER_MODEL sm = {D3D_SHADER_MODEL_6_8};
  HR(g.dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)));
  CHECK(sm.HighestShaderModel == D3D_SHADER_MODEL_6_8, "shader model 6.8 reported (0x%x)", (unsigned)sm.HighestShaderModel);
  D3D12_FEATURE_DATA_D3D12_OPTIONS19 o19 = {};
  HR(g.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &o19, sizeof(o19)));
  CHECK(o19.SupportedSampleCountsWithNoOutputs >= 1 && o19.MaxSamplerDescriptorHeapSize >= 2048 &&
            o19.MaxViewDescriptorHeapSize >= 1000000,
        "OPTIONS19 reported (samples=%u samplers=%u views=%u)", o19.SupportedSampleCountsWithNoOutputs,
        o19.MaxSamplerDescriptorHeapSize, o19.MaxViewDescriptorHeapSize);
  D3D12_FEATURE_DATA_D3D12_OPTIONS21 o21 = {};
  HR(g.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS21, &o21, sizeof(o21)));
  CHECK(o21.SampleCmpGradientAndBiasSupported && o21.WorkGraphsTier == D3D12_WORK_GRAPHS_TIER_NOT_SUPPORTED,
        "OPTIONS21 reported (sampleCmpGradBias=%d workGraphs=%d)", (int)o21.SampleCmpGradientAndBiasSupported,
        (int)o21.WorkGraphsTier);
  ID3D12Device2 *dev2 = nullptr;
  HR(g.dev->QueryInterface(__uuidof(ID3D12Device2), (void **)&dev2));
  ID3D12GraphicsCommandList6 *list6 = nullptr;

  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp.Constants = {0, 0, 1};
  rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  ID3D12RootSignature *root = make_root_signature(g.dev, {1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});

  Stream s = {};
  s.rs.v = root;
  s.ps.v = {meshshader_ps, meshshader_ps_len};
  s.rtf.v.NumRenderTargets = 1;
  s.rtf.v.RTFormats[0] = DXGI_FORMAT_R32_UINT;
  s.rast.v = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, 0, D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
  s.ds.v.DepthEnable = FALSE;
  D3D12_PIPELINE_STATE_STREAM_DESC sd = {sizeof(s), &s};
  ID3D12PipelineState *mesh = nullptr, *amp = nullptr, *mesh68 = nullptr, *amp68 = nullptr;
  s.ms.v = {meshshader_ms, meshshader_ms_len};
  HRESULT hr = dev2->CreatePipelineState(&sd, __uuidof(ID3D12PipelineState), (void **)&mesh);
  CHECK(SUCCEEDED(hr) && mesh, "mesh shader pipeline created (hr %08x)", (unsigned)hr);
  s.as.v = {meshshader_as, meshshader_as_len};
  s.ms.v = {meshshader_ms1, meshshader_ms1_len};
  hr = dev2->CreatePipelineState(&sd, __uuidof(ID3D12PipelineState), (void **)&amp);
  CHECK(SUCCEEDED(hr) && amp, "amplification + mesh shader pipeline created (hr %08x)", (unsigned)hr);

  s.as.v = {nullptr, 0};
  s.ms.v = {meshshader_ms68, meshshader_ms68_len};
  s.ps.v = {meshshader_ps68, meshshader_ps68_len};
  hr = dev2->CreatePipelineState(&sd, __uuidof(ID3D12PipelineState), (void **)&mesh68);
  CHECK(SUCCEEDED(hr) && mesh68, "SM 6.8 mesh shader pipeline created (hr %08x)", (unsigned)hr);
  s.as.v = {meshshader_as68, meshshader_as68_len};
  s.ms.v = {meshshader_ms1_68, meshshader_ms1_68_len};
  hr = dev2->CreatePipelineState(&sd, __uuidof(ID3D12PipelineState), (void **)&amp68);
  CHECK(SUCCEEDED(hr) && amp68, "SM 6.8 amplification + mesh shader pipeline created (hr %08x)", (unsigned)hr);
  if (!mesh || !amp || !mesh68 || !amp68) return finish("m4_meshshader");

  D3D12_INDIRECT_ARGUMENT_DESC arg = {};
  arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
  D3D12_COMMAND_SIGNATURE_DESC csd = {12, 1, &arg, 0};
  ID3D12CommandSignature *sig = nullptr;
  HR(g.dev->CreateCommandSignature(&csd, nullptr, __uuidof(ID3D12CommandSignature), (void **)&sig));
  ID3D12Resource *args = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint32_t *ap = nullptr;
  HR(args->Map(0, nullptr, (void **)&ap));
  ap[0] = 16; ap[1] = 1; ap[2] = 1;

  const UINT W = 64, H = 4;
  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ID3D12Resource *rt = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rtvs = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvs));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtvs);
  g.dev->CreateRenderTargetView(rt, nullptr, rtv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  g.begin();
  HR(g.list->QueryInterface(__uuidof(ID3D12GraphicsCommandList6), (void **)&list6));
  const float zero[4] = {};
  g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  g.list->ClearRenderTargetView(rtv, zero, 0, nullptr);
  D3D12_VIEWPORT vpt = {0, 0, (float)W, (float)H, 0, 1};
  D3D12_RECT sc = {0, 0, (LONG)W, (LONG)H};
  g.list->RSSetViewports(1, &vpt);
  g.list->RSSetScissorRects(1, &sc);
  g.list->SetGraphicsRootSignature(root);
  g.list->SetPipelineState(mesh68);
  g.list->SetGraphicsRoot32BitConstant(0, 0, 0);
  list6->DispatchMesh(64, 1, 1);
  g.list->SetPipelineState(mesh);
  g.list->SetGraphicsRoot32BitConstant(0, 3, 0);
  list6->DispatchMesh(4, 2, 3);
  g.list->SetPipelineState(mesh68);
  g.list->SetGraphicsRoot32BitConstant(0, 2, 0);
  g.list->ExecuteIndirect(sig, 1, args, 0, nullptr, 0);
  g.list->SetPipelineState(amp68);
  g.list->SetGraphicsRoot32BitConstant(0, 1, 0);
  list6->DispatchMesh(8, 1, 1);
  D3D12_RESOURCE_BARRIER b = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &b);
  D3D12_TEXTURE_COPY_LOCATION dst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  dst.PlacedFootprint = fp;
  D3D12_TEXTURE_COPY_LOCATION src = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  g.submit_and_wait();
  const uint8_t *m = nullptr;
  HR(rb->Map(0, nullptr, (void **)&m));
  const UINT drawn[H] = {64, 32, 16, 24};
  const char *what[H] = {"DispatchMesh, mesh shader alone", "amplification shader with payload", "ExecuteIndirect DISPATCH_MESH",
                         "3D DispatchMesh grid"};
  for (UINT y = 0; y < H; y++) {
    uint32_t bad = 0, first = ~0u, got = 0;
    for (UINT x = 0; x < W; x++) {
      const uint32_t v = *(const uint32_t *)(m + fp.Offset + y * fp.Footprint.RowPitch + x * 4), want = x < drawn[y] ? (y + 1) * 1000 + x : 0;
      if (v != want && !bad++) { first = x; got = v; }
    }
    CHECK(bad == 0, "row %u, %s: %u groups drawn (%u of %u pixels wrong; first at x %u: %u)", y, what[y], drawn[y], bad, W, first, got);
  }
  rb->Unmap(0, nullptr);
  rb->Release(); rtvs->Release(); rt->Release(); args->Release(); sig->Release(); list6->Release();
  mesh->Release(); amp->Release(); mesh68->Release(); amp68->Release(); root->Release(); dev2->Release();
  g.release();
  return finish("m4_meshshader");
}
