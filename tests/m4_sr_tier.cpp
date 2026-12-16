#include "test_common.hpp"
#include "d3d12mtl_abi.h"
#include "d3d12mtl_metalfx.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

static uint16_t float_to_half(float v) {
  __fp16 h = (__fp16)v;
  uint16_t b = 0;
  memcpy(&b, &h, 2);
  return b;
}

static float half_to_float(uint16_t b) {
  __fp16 h = 0;
  memcpy(&h, &b, 2);
  return (float)h;
}

static float halton_seq(uint32_t idx, uint32_t base) {
  float f = 1.0f, r = 0.0f;
  uint32_t i = idx + 1u;
  while (i > 0u) {
    f /= (float)base;
    r += f * (float)(i % base);
    i /= base;
  }
  return r - 0.5f;
}

static void eval_test_pattern(float u, float v, float &r, float &g, float &b) {
  float diag = u * 0.8f - v * 0.6f;
  float edge = 1.0f / (1.0f + expf(-(diag - 0.1f) * 90.0f));
  float grate = 0.5f + 0.5f * sinf((u * 28.0f + v * 22.0f) * 3.14159265f);
  r = 0.12f * (1.0f - edge) + (0.58f + 0.18f * grate) * edge;
  g = 0.22f * (1.0f - edge) + (0.48f + 0.14f * grate) * edge;
  b = 0.38f * (1.0f - edge) + (0.36f + 0.12f * grate) * edge;
}

int main() {
  Gpu g;
  HR(g.init());

  static const GUID kMfxGuid = D3DMTL_METALFX_GUID_INIT;
  const UINT OW = 192, OH = 128;

  struct PresetCase {
    const char *name;
    float scale;
    uint32_t flag;
  };
  const PresetCase kPresets[6] = {
      {"Native / DLAA (DLSS 4)",         1.0000f, D3DMTL_MFX_PRESET_DLSS4},
      {"Ultra Quality (DLSS 4)",         0.7700f, D3DMTL_MFX_PRESET_DLSS4},
      {"Quality (DLSS 4)",               0.6667f, D3DMTL_MFX_PRESET_DLSS4},
      {"Balanced (DLSS 4)",              0.5800f, D3DMTL_MFX_PRESET_DLSS4},
      {"Performance (FSR 4.1.2)",        0.5000f, D3DMTL_MFX_PRESET_FSR412},
      {"Ultra Performance (FSR 4.1.2)",  0.3333f, D3DMTL_MFX_PRESET_FSR412},
  };

  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  auto make_tex = [&](UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st) -> ID3D12Resource * {
    D3D12_RESOURCE_DESC d = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, fmt, {1, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN, fl};
    ID3D12Resource *r = nullptr;
    HRESULT hr = g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, __uuidof(ID3D12Resource), (void **)&r);
    if (FAILED(hr)) {
      fprintf(stderr, "CreateCommittedResource failed: 0x%x\n", (unsigned)hr);
      std::exit(1);
    }
    return r;
  };

  ID3D12Resource *color  = make_tex(OW, OH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
  ID3D12Resource *depth  = make_tex(OW, OH, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  ID3D12Resource *motion = make_tex(OW, OH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
  ID3D12Resource *output = make_tex(OW, OH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

  D3D12_DESCRIPTOR_HEAP_DESC rh = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  D3D12_DESCRIPTOR_HEAP_DESC dh = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  ID3D12DescriptorHeap *rheap = nullptr, *dheap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rh, __uuidof(ID3D12DescriptorHeap), (void **)&rheap));
  HR(g.dev->CreateDescriptorHeap(&dh, __uuidof(ID3D12DescriptorHeap), (void **)&dheap));
  g.dev->CreateRenderTargetView(motion, nullptr, cpu_start(rheap));
  g.dev->CreateDepthStencilView(depth, nullptr, cpu_start(dheap));

  D3D12_RESOURCE_DESC cd = color->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT cfp = {}, ofp = {};
  UINT64 csz = 0, osz = 0;
  g.dev->GetCopyableFootprints(&cd, 0, 1, 0, &cfp, nullptr, nullptr, &csz);
  D3D12_RESOURCE_DESC od = output->GetDesc();
  g.dev->GetCopyableFootprints(&od, 0, 1, 0, &ofp, nullptr, nullptr, &osz);

  ID3D12Resource *up = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, csz, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, osz, D3D12_RESOURCE_STATE_COPY_DEST);

  std::vector<float> gt(OW * OH * 3);
  for (UINT y = 0; y < OH; ++y) {
    for (UINT x = 0; x < OW; ++x) {
      eval_test_pattern(((float)x + 0.5f) / (float)OW, ((float)y + 0.5f) / (float)OH,
                        gt[(y * OW + x) * 3 + 0], gt[(y * OW + x) * 3 + 1], gt[(y * OW + x) * 3 + 2]);
    }
  }

  g.begin();
  const float zero4[4] = {0, 0, 0, 0};
  g.list->ClearRenderTargetView(cpu_start(rheap), zero4, 0, nullptr);
  g.list->ClearDepthStencilView(cpu_start(dheap), D3D12_CLEAR_FLAG_DEPTH, 0.25f, 0, 0, nullptr);
  D3D12_RESOURCE_BARRIER init_b[2] = {
      transition(motion, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
      transition(depth,  D3D12_RESOURCE_STATE_DEPTH_WRITE,   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
  };
  g.list->ResourceBarrier(2, init_b);
  g.submit_and_wait();

  for (int p_idx = 0; p_idx < 6; ++p_idx) {
    const auto &pr = kPresets[p_idx];
    const UINT iw = (UINT)lroundf((float)OW * pr.scale);
    const UINT ih = (UINT)lroundf((float)OH * pr.scale);

    for (uint32_t f = 0; f < 4; ++f) {
      const float jx = (iw == OW) ? 0.0f : halton_seq(f, 2);
      const float jy = (ih == OH) ? 0.0f : halton_seq(f, 3);

      uint8_t *um = nullptr;
      HR(up->Map(0, nullptr, (void **)&um));
      memset(um, 0, (size_t)csz);
      for (UINT y = 0; y < ih; ++y) {
        uint16_t *row = reinterpret_cast<uint16_t *>(um + (size_t)y * cfp.Footprint.RowPitch);
        for (UINT x = 0; x < iw; ++x) {
          float u = ((float)x + 0.5f + jx) / (float)iw;
          float v = ((float)y + 0.5f + jy) / (float)ih;
          float r, gr, bl;
          eval_test_pattern(u, v, r, gr, bl);
          row[x * 4 + 0] = float_to_half(r);
          row[x * 4 + 1] = float_to_half(gr);
          row[x * 4 + 2] = float_to_half(bl);
          row[x * 4 + 3] = float_to_half(1.0f);
        }
      }
      up->Unmap(0, nullptr);

      g.begin();
      if (p_idx > 0 || f > 0) {
        D3D12_RESOURCE_BARRIER to_cp = transition(color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        g.list->ResourceBarrier(1, &to_cp);
      }
      D3D12_TEXTURE_COPY_LOCATION dc = {color, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      D3D12_TEXTURE_COPY_LOCATION sc = {up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {cfp}};
      g.list->CopyTextureRegion(&dc, 0, 0, 0, &sc, nullptr);
      D3D12_RESOURCE_BARRIER to_srv = transition(color, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      g.list->ResourceBarrier(1, &to_srv);

      d3dmtl_metalfx_params mp = {};
      mp.version      = D3DMTL_METALFX_VERSION_2;
      mp.flags        = (f == 0 ? D3DMTL_MFX_RESET : 0u) | D3DMTL_MFX_DEPTH_REVERSED | D3DMTL_MFX_DISPLAY_RES_MV |
                        (f < 2 ? pr.flag : 0u);
      mp.color        = color;
      mp.depth        = depth;
      mp.motion       = motion;
      mp.output       = output;
      mp.render_w     = iw;
      mp.render_h     = ih;
      mp.out_w        = OW;
      mp.out_h        = OH;
      mp.jitter_x     = jx;
      mp.jitter_y     = jy;
      mp.mv_scale_x   = 1.0f;
      mp.mv_scale_y   = 1.0f;
      mp.pre_exposure = 1.0f;
      HR(g.list->SetPrivateData(kMfxGuid, sizeof(mp), &mp));

      if (f == 3) {
        D3D12_RESOURCE_BARRIER ob = transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g.list->ResourceBarrier(1, &ob);
        D3D12_TEXTURE_COPY_LOCATION do_loc = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {ofp}};
        D3D12_TEXTURE_COPY_LOCATION so_loc = {output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        g.list->CopyTextureRegion(&do_loc, 0, 0, 0, &so_loc, nullptr);
        D3D12_RESOURCE_BARRIER back = transition(output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g.list->ResourceBarrier(1, &back);
      }
      g.submit_and_wait();
    }

    uint8_t *rm = nullptr;
    HR(rb->Map(0, nullptr, (void **)&rm));
    double mse = 0.0;
    uint32_t nonfinite = 0;
    for (UINT y = 0; y < OH; ++y) {
      const uint16_t *row = reinterpret_cast<const uint16_t *>(rm + (size_t)y * ofp.Footprint.RowPitch);
      for (UINT x = 0; x < OW; ++x) {
        float or_ = half_to_float(row[x * 4 + 0]);
        float og_ = half_to_float(row[x * 4 + 1]);
        float ob_ = half_to_float(row[x * 4 + 2]);
        if (!std::isfinite(or_) || !std::isfinite(og_) || !std::isfinite(ob_)) {
          nonfinite++;
          continue;
        }
        double dr = or_ - gt[(y * OW + x) * 3 + 0];
        double dg = og_ - gt[(y * OW + x) * 3 + 1];
        double db = ob_ - gt[(y * OW + x) * 3 + 2];
        mse += (dr * dr + dg * dg + db * db) / 3.0;
      }
    }
    rb->Unmap(0, nullptr);
    mse /= (double)(OW * OH);
    double psnr = (mse <= 1e-12) ? 99.0 : (10.0 * log10(1.0 / mse));
    const double min_psnr = (pr.scale < 0.40f) ? 24.0 : 27.5;
    CHECK(nonfinite == 0 && psnr >= min_psnr,
          "%s (%ux%u -> %ux%u): nonfinite=%u, PSNR=%.2f dB (min %.1f dB)",
          pr.name, iw, ih, OW, OH, nonfinite, psnr, min_psnr);
  }

  rb->Release();
  up->Release();
  dheap->Release();
  rheap->Release();
  output->Release();
  motion->Release();
  depth->Release();
  color->Release();
  g.release();
  return finish("m4_sr_tier");
}
