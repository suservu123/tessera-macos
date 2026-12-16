#include "test_common.hpp"
#include "d3d12mtl_abi.h"
#include "d3d12mtl_metalfx.h"

static float f16_to_f32(uint16_t h) {
  uint32_t s = (uint32_t)(h >> 15) << 31;
  uint32_t e = (h >> 10) & 0x1fu;
  uint32_t m = h & 0x3ffu;
  uint32_t f;
  if (e == 0) f = m ? (s | ((127 - 14) << 23)) : s;
  else if (e == 31) f = s | 0x7f800000u | (m << 13);
  else f = s | ((e + (127 - 15)) << 23) | (m << 13);
  float out;
  memcpy(&out, &f, 4);
  return out;
}

static ID3D12Resource *make_tex(ID3D12Device *dev, UINT w, UINT h, DXGI_FORMAT fmt,
                                D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w;
  d.Height = h;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = fmt;
  d.SampleDesc.Count = 1;
  d.Flags = flags;
  ID3D12Resource *r = nullptr;
  dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                               __uuidof(ID3D12Resource), (void **)&r);
  return r;
}

static ID3D12Resource *upload_fill(Gpu &g, ID3D12Resource *tex, UINT w, UINT h, DXGI_FORMAT fmt, const void *pixel, UINT bpp) {
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w;
  d.Height = h;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = fmt;
  d.SampleDesc.Count = 1;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &total);
  ID3D12Resource *up = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint8_t *p = nullptr;
  up->Map(0, nullptr, (void **)&p);
  for (UINT y = 0; y < h; y++) {
    uint8_t *row = p + y * fp.Footprint.RowPitch;
    for (UINT x = 0; x < w; x++) memcpy(row + x * bpp, pixel, bpp);
  }
  up->Unmap(0, nullptr);
  D3D12_TEXTURE_COPY_LOCATION src = {up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {fp}};
  D3D12_TEXTURE_COPY_LOCATION dst = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  return up;
}

int main() {
  Gpu g;
  HR(g.init());

  const UINT IW = 64, IH = 64, OW = 128, OH = 128;
  ID3D12Resource *color = make_tex(g.dev, IW, IH, DXGI_FORMAT_R16G16B16A16_FLOAT);
  ID3D12Resource *depth = make_tex(g.dev, IW, IH, DXGI_FORMAT_R32_FLOAT);
  ID3D12Resource *motion = make_tex(g.dev, IW, IH, DXGI_FORMAT_R16G16_FLOAT);
  ID3D12Resource *diffuse = make_tex(g.dev, IW, IH, DXGI_FORMAT_R16G16B16A16_FLOAT);
  ID3D12Resource *specular = make_tex(g.dev, IW, IH, DXGI_FORMAT_R16G16B16A16_FLOAT);
  ID3D12Resource *normal = make_tex(g.dev, IW, IH, DXGI_FORMAT_R16G16B16A16_FLOAT);
  ID3D12Resource *rough = make_tex(g.dev, IW, IH, DXGI_FORMAT_R16_FLOAT);
  ID3D12Resource *spec_hit = make_tex(g.dev, IW, IH, DXGI_FORMAT_R16_FLOAT);
  ID3D12Resource *strength = make_tex(g.dev, IW, IH, DXGI_FORMAT_R8_UNORM);
  ID3D12Resource *output = make_tex(g.dev, OW, OH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  CHECK(color && depth && motion && diffuse && specular && normal && rough && spec_hit && strength && output,
        "denoiser textures created");

  const uint16_t kColor[4] = {0x3800, 0x3a00, 0x3c00, 0x3c00};
  const float kDepth = 0.5f;
  const uint16_t kMotion[2] = {0x0000, 0x0000};
  const uint16_t kDiff[4] = {0x3800, 0x3800, 0x3800, 0x3c00};
  const uint16_t kSpec[4] = {0x3400, 0x3400, 0x3400, 0x3c00};
  const uint16_t kNorm[4] = {0x0000, 0x0000, 0x3c00, 0x0000};
  const uint16_t kRough = 0x3800;
  const uint16_t kHit = 0x3c00;
  const uint8_t kStrength = 0x80;

  g.begin();
  ID3D12Resource *ups[9] = {
      upload_fill(g, color, IW, IH, DXGI_FORMAT_R16G16B16A16_FLOAT, kColor, 8),
      upload_fill(g, depth, IW, IH, DXGI_FORMAT_R32_FLOAT, &kDepth, 4),
      upload_fill(g, motion, IW, IH, DXGI_FORMAT_R16G16_FLOAT, kMotion, 4),
      upload_fill(g, diffuse, IW, IH, DXGI_FORMAT_R16G16B16A16_FLOAT, kDiff, 8),
      upload_fill(g, specular, IW, IH, DXGI_FORMAT_R16G16B16A16_FLOAT, kSpec, 8),
      upload_fill(g, normal, IW, IH, DXGI_FORMAT_R16G16B16A16_FLOAT, kNorm, 8),
      upload_fill(g, rough, IW, IH, DXGI_FORMAT_R16_FLOAT, &kRough, 2),
      upload_fill(g, spec_hit, IW, IH, DXGI_FORMAT_R16_FLOAT, &kHit, 2),
      upload_fill(g, strength, IW, IH, DXGI_FORMAT_R8_UNORM, &kStrength, 1),
  };
  g.submit_and_wait();
  for (auto *u : ups) u->Release();

  D3D12_RESOURCE_DESC od = {};
  od.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  od.Width = OW;
  od.Height = OH;
  od.DepthOrArraySize = 1;
  od.MipLevels = 1;
  od.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  od.SampleDesc.Count = 1;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&od, 0, 1, 0, &fp, nullptr, nullptr, &total);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  static const GUID kDenoiseGuid = D3DMTL_METALFX_DENOISE_GUID_INIT;
  d3dmtl_metalfx_denoise_params dp = {};
  dp.version = D3DMTL_METALFX_VERSION;
  dp.color = color;
  dp.depth = depth;
  dp.motion = motion;
  dp.diffuse_albedo = diffuse;
  dp.specular_albedo = specular;
  dp.normal = normal;
  dp.roughness = rough;
  dp.specular_hit_distance = spec_hit;
  dp.denoise_strength_mask = strength;
  dp.output = output;
  dp.render_w = IW;
  dp.render_h = IH;
  dp.out_w = OW;
  dp.out_h = OH;
  dp.mv_scale_x = 1.0f;
  dp.mv_scale_y = 1.0f;
  dp.pre_exposure = 1.0f;

  dp.world_to_view[0] = dp.world_to_view[5] = dp.world_to_view[10] = dp.world_to_view[15] = 1.0f;
  dp.view_to_clip[0] = 1.0f;
  dp.view_to_clip[5] = 1.0f;
  dp.view_to_clip[10] = 1.001f;
  dp.view_to_clip[11] = 1.0f;
  dp.view_to_clip[14] = -0.1001f;

  for (int frame = 0; frame < 2; frame++) {
    dp.flags = (frame == 0 ? D3DMTL_MFX_RESET : 0) | D3DMTL_MFX_AUTO_EXPOSURE;
    g.begin();
    HR(g.list->SetPrivateData(kDenoiseGuid, sizeof(dp), &dp));
    if (frame == 1) {
      D3D12_RESOURCE_BARRIER b = transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      g.list->ResourceBarrier(1, &b);
      D3D12_TEXTURE_COPY_LOCATION dst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {fp}};
      D3D12_TEXTURE_COPY_LOCATION src = {output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    g.submit_and_wait();
  }

  uint8_t *p = nullptr;
  HR(rb->Map(0, nullptr, (void **)&p));
  UINT non_zero = 0, bad_nan = 0;
  float sr = 0, sg = 0, sb = 0;
  for (UINT y = 0; y < OH; y++) {
    const uint16_t *row = (const uint16_t *)(p + y * fp.Footprint.RowPitch);
    for (UINT x = 0; x < OW; x++) {
      float r = f16_to_f32(row[x * 4 + 0]);
      float gr = f16_to_f32(row[x * 4 + 1]);
      float b = f16_to_f32(row[x * 4 + 2]);
      if (!std::isfinite(r) || !std::isfinite(gr) || !std::isfinite(b)) bad_nan++;
      if (r > 0.01f || gr > 0.01f || b > 0.01f) non_zero++;
      if (x == OW / 2 && y == OH / 2) { sr = r; sg = gr; sb = b; }
    }
  }
  CHECK(bad_nan == 0 && non_zero > (OW * OH) / 2,
        "MetalFX temporal denoised scaler output: center=(%.3f,%.3f,%.3f) non_zero=%u/%u nan=%u",
        sr, sg, sb, non_zero, OW * OH, bad_nan);
  rb->Unmap(0, nullptr);

  rb->Release();
  output->Release();
  strength->Release();
  spec_hit->Release();
  rough->Release();
  normal->Release();
  specular->Release();
  diffuse->Release();
  motion->Release();
  depth->Release();
  color->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M4 denoiser");
}
