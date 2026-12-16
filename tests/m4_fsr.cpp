#include "test_common.hpp"
#include "../src/fsr_metalfx/ffx_abi.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cwchar>

static FfxApiResource wrap_res(ID3D12Resource *r, uint32_t state) {
  FfxApiResource out = {};
  out.resource = r;
  out.state = state;
  return out;
}

int main() {
  wchar_t self[MAX_PATH], dir[MAX_PATH], fsr_path[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  wcscpy(dir, self);
  *wcsrchr(dir, L'\\') = 0;
  swprintf(fsr_path, MAX_PATH, L"%ls\\amd_fidelityfx_dx12.dll", dir);

  HMODULE fsr = LoadLibraryW(fsr_path);
  CHECK(fsr != nullptr, "amd_fidelityfx_dx12.dll loads");
  if (!fsr) return finish("m4_fsr");

  auto pCreate = (PfnFfxCreateContext)(void *)GetProcAddress(fsr, "ffxCreateContext");
  auto pDestroy = (PfnFfxDestroyContext)(void *)GetProcAddress(fsr, "ffxDestroyContext");
  auto pConfigure = (PfnFfxConfigure)(void *)GetProcAddress(fsr, "ffxConfigure");
  auto pQuery = (PfnFfxQuery)(void *)GetProcAddress(fsr, "ffxQuery");
  auto pDispatch = (PfnFfxDispatch)(void *)GetProcAddress(fsr, "ffxDispatch");
  CHECK(pCreate && pDestroy && pConfigure && pQuery && pDispatch, "all 5 ffx* exports present");

  Gpu g;
  HR(g.init());

  {
    uint64_t count = 1, vid = 0;
    const char *vname = nullptr;
    ffxQueryDescGetVersions qv = {};
    qv.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    qv.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    qv.device = g.dev;
    qv.outputCount = &count;
    qv.versionIds = &vid;
    qv.versionNames = &vname;
    CHECK(pQuery(nullptr, &qv.header) == FFX_API_RETURN_OK && count == 1 && vname != nullptr,
          "GetVersions Upscale -> %llu (%s)", (unsigned long long)count, vname ? vname : "null");

    count = 1;
    vid = 0;
    vname = nullptr;
    qv.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    CHECK(pQuery(nullptr, &qv.header) == FFX_API_RETURN_OK && count == 1 && vname != nullptr,
          "GetVersions FrameGeneration -> %llu (%s)", (unsigned long long)count, vname ? vname : "null");
  }

  {
    float ratio = 0.0f;
    ffxQueryDescUpscaleGetUpscaleRatioFromQualityMode qr = {};
    qr.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETUPSCALERATIOFROMQUALITYMODE;
    qr.qualityMode = FFX_UPSCALE_QUALITY_MODE_QUALITY;
    qr.pOutUpscaleRatio = &ratio;
    CHECK(pQuery(nullptr, &qr.header) == FFX_API_RETURN_OK && fabsf(ratio - 1.5f) < 0.01f,
          "Quality ratio %.2f (expected 1.50)", ratio);

    uint32_t rw = 0, rh = 0;
    ffxQueryDescUpscaleGetRenderResolutionFromQualityMode qres = {};
    qres.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE;
    qres.displayWidth = 1920;
    qres.displayHeight = 1080;
    qres.qualityMode = FFX_UPSCALE_QUALITY_MODE_QUALITY;
    qres.pOutRenderWidth = &rw;
    qres.pOutRenderHeight = &rh;
    CHECK(pQuery(nullptr, &qres.header) == FFX_API_RETURN_OK && rw == 1280 && rh == 720,
          "Quality 1080p render size %ux%u (expected 1280x720)", rw, rh);

    int32_t pc = 0;
    ffxQueryDescUpscaleGetJitterPhaseCount qpc = {};
    qpc.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    qpc.renderWidth = 1280;
    qpc.displayWidth = 1920;
    qpc.pOutPhaseCount = &pc;
    CHECK(pQuery(nullptr, &qpc.header) == FFX_API_RETURN_OK && pc == 18, "Jitter phase count %d (expected 18)", pc);

    float jx = 99.0f, jy = 99.0f;
    ffxQueryDescUpscaleGetJitterOffset qjo = {};
    qjo.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
    qjo.index = 0;
    qjo.phaseCount = pc;
    qjo.pOutX = &jx;
    qjo.pOutY = &jy;
    CHECK(pQuery(nullptr, &qjo.header) == FFX_API_RETURN_OK && fabsf(jx) <= 0.5f && fabsf(jy) <= 0.5f,
          "Jitter offset %.3f %.3f in [-0.5, 0.5]", jx, jy);
  }

  const UINT IW = 64, IH = 64, OW = 128, OH = 128;
  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  auto tex = [&](UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st) -> ID3D12Resource * {
    D3D12_RESOURCE_DESC d = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, f, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ID3D12Resource *r = nullptr;
    g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, __uuidof(ID3D12Resource), (void **)&r);
    return r;
  };
  ID3D12Resource *color = tex(IW, IH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
  ID3D12Resource *depth = tex(IW, IH, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  ID3D12Resource *motion = tex(OW, OH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
  ID3D12Resource *output = tex(OW, OH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

  D3D12_DESCRIPTOR_HEAP_DESC rh = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
  D3D12_DESCRIPTOR_HEAP_DESC dh = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  ID3D12DescriptorHeap *rheap = nullptr, *dheap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rh, __uuidof(ID3D12DescriptorHeap), (void **)&rheap));
  HR(g.dev->CreateDescriptorHeap(&dh, __uuidof(ID3D12DescriptorHeap), (void **)&dheap));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_color = cpu_start(rheap), rtv_motion = rtv_color, dsv = cpu_start(dheap);
  rtv_motion.ptr += g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  g.dev->CreateRenderTargetView(color, nullptr, rtv_color);
  g.dev->CreateRenderTargetView(motion, nullptr, rtv_motion);
  g.dev->CreateDepthStencilView(depth, nullptr, dsv);

  ffxCreateBackendDX12Desc be = {};
  be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
  be.device = g.dev;

  ffxCreateContextDescUpscale up_create = {};
  up_create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
  up_create.header.pNext = &be.header;
  up_create.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED |
                    FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS;
  up_create.maxRenderSize = {IW, IH};
  up_create.maxUpscaleSize = {OW, OH};

  ffxContext up_ctx = nullptr;
  CHECK(pCreate(&up_ctx, &up_create.header, nullptr) == FFX_API_RETURN_OK && up_ctx != nullptr, "create FSR upscale context");

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
  UINT64 total = 0;
  D3D12_RESOURCE_DESC od = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, OW, OH, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  g.dev->GetCopyableFootprints(&od, 0, 1, 0, &fp, nullptr, nullptr, &total);
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  const float flat[4] = {0.25f, 0.5f, 0.75f, 1.0f}, zero[4] = {};
  for (int frame = 0; frame < 4 && up_ctx; frame++) {
    g.begin();
    g.list->ClearRenderTargetView(rtv_color, flat, 0, nullptr);
    g.list->ClearRenderTargetView(rtv_motion, zero, 0, nullptr);
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);

    ffxDispatchDescUpscale ud = {};
    ud.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    ud.commandList = g.list;
    ud.color = wrap_res(color, 0);
    ud.depth = wrap_res(depth, 0);
    ud.motionVectors = wrap_res(motion, 0);
    ud.output = wrap_res(output, 0);
    ud.jitterOffset = {frame & 1 ? 0.25f : -0.25f, frame & 2 ? 0.25f : -0.25f};
    ud.motionVectorScale = {1.0f, 1.0f};
    ud.renderSize = {IW, IH};
    ud.upscaleSize = {OW, OH};
    ud.frameTimeDelta = 16.6f;
    ud.preExposure = 1.0f;
    ud.reset = (frame == 0);
    ud.cameraNear = 0.1f;
    ud.cameraFar = 1000.0f;
    ud.cameraFovAngleVertical = 1.0f;
    CHECK(pDispatch(&up_ctx, &ud.header) == FFX_API_RETURN_OK, "FSR upscale dispatch frame %d", frame);

    if (frame == 3) {
      D3D12_RESOURCE_BARRIER b = transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      g.list->ResourceBarrier(1, &b);
      D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
      dst.PlacedFootprint = fp;
      D3D12_TEXTURE_COPY_LOCATION src = {output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    g.submit_and_wait();
  }

  if (up_ctx) {
    uint16_t *m = nullptr;
    HR(readback->Map(0, nullptr, (void **)&m));
    const uint16_t *px = (const uint16_t *)((const uint8_t *)m + (OH / 2) * fp.Footprint.RowPitch) + (OW / 2) * 4;
    float out_px[4] = {};
    for (int c = 0; c < 4; c++) {
      uint16_t v = px[c];
      int e = (v >> 10) & 31, f = v & 1023;
      out_px[c] = e ? ldexpf(1.0f + f / 1024.0f, e - 15) : ldexpf(f / 1024.0f, -14);
    }
    readback->Unmap(0, nullptr);
    bool ok = true;
    for (int c = 0; c < 3; c++) ok = ok && fabsf(out_px[c] - flat[c]) < 0.08f;
    CHECK(ok, "FSR -> MetalFX output %.3f %.3f %.3f (expected %.2f %.2f %.2f)", out_px[0], out_px[1], out_px[2], flat[0], flat[1], flat[2]);
    CHECK(pDestroy(&up_ctx, nullptr) == FFX_API_RETURN_OK && up_ctx == nullptr, "destroy FSR upscale context");
  }

  ffxCreateContextDescFrameGeneration fg_create = {};
  fg_create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
  fg_create.header.pNext = &be.header;
  fg_create.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;
  fg_create.displaySize = {OW, OH};
  fg_create.maxRenderSize = {IW, IH};
  fg_create.backBufferFormat = 4;

  ffxContext fg_ctx = nullptr;
  CHECK(pCreate(&fg_ctx, &fg_create.header, nullptr) == FFX_API_RETURN_OK && fg_ctx != nullptr, "create FSR FG context");

  ID3D12Resource *hudless = tex(OW, OH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
  ID3D12Resource *fg_out = tex(OW, OH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
  if (fg_ctx) {
    ffxConfigureDescFrameGeneration cfg = {};
    cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cfg.frameGenerationEnabled = true;
    cfg.HUDLessColor = wrap_res(hudless, 0);
    cfg.frameID = 1;
    CHECK(pConfigure(&fg_ctx, &cfg.header) == FFX_API_RETURN_OK, "configure FSR FG enabled");

    g.begin();
    ffxDispatchDescFrameGenerationPrepare prep = {};
    prep.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
    prep.frameID = 1;
    prep.commandList = g.list;
    prep.renderSize = {IW, IH};
    prep.jitterOffset = {0.125f, -0.125f};
    prep.motionVectorScale = {1.0f, 1.0f};
    prep.frameTimeDelta = 16.6f;
    prep.cameraNear = 0.1f;
    prep.cameraFar = 1000.0f;
    prep.cameraFovAngleVertical = 1.0f;
    prep.depth = wrap_res(depth, 0);
    prep.motionVectors = wrap_res(motion, 0);
    CHECK(pDispatch(&fg_ctx, &prep.header) == FFX_API_RETURN_OK, "FSR FG Prepare v1");

    ffxDispatchDescFrameGenerationPrepareV2 prep2 = {};
    prep2.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prep2.frameID = 2;
    prep2.commandList = g.list;
    prep2.renderSize = {IW, IH};
    prep2.jitterOffset = {-0.125f, 0.125f};
    prep2.motionVectorScale = {1.0f, 1.0f};
    prep2.frameTimeDelta = 16.6f;
    prep2.reset = false;
    prep2.cameraNear = 0.1f;
    prep2.cameraFar = 1000.0f;
    prep2.cameraFovAngleVertical = 1.0f;
    prep2.depth = wrap_res(depth, 0);
    prep2.motionVectors = wrap_res(motion, 0);
    CHECK(pDispatch(&fg_ctx, &prep2.header) == FFX_API_RETURN_OK, "FSR FG Prepare v2");

    ffxDispatchDescFrameGeneration fg_disp = {};
    fg_disp.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
    fg_disp.commandList = g.list;
    fg_disp.presentColor = wrap_res(hudless, 0);
    fg_disp.outputs[0] = wrap_res(fg_out, 0);
    fg_disp.numGeneratedFrames = 1;
    fg_disp.frameID = 2;
    CHECK(pDispatch(&fg_ctx, &fg_disp.header) == FFX_API_RETURN_OK, "FSR FG Dispatch");
    g.submit_and_wait();

    CHECK(pDestroy(&fg_ctx, nullptr) == FFX_API_RETURN_OK && fg_ctx == nullptr, "destroy FSR FG context");
  }

  SetEnvironmentVariableA("D3D12MTL_FSR_HOOK_UPSCALER", "0");
  ffxContext disabled_ctx = nullptr;
  ffxReturnCode_t drc = pCreate(&disabled_ctx, &up_create.header, nullptr);
  CHECK(drc == FFX_API_RETURN_NO_PROVIDER && disabled_ctx == nullptr,
        "D3D12MTL_FSR_HOOK_UPSCALER=0 skips hook cleanly (rc=%u)", drc);
  SetEnvironmentVariableA("D3D12MTL_FSR_HOOK_UPSCALER", "1");

  fg_out->Release();
  hudless->Release();
  readback->Release();
  dheap->Release();
  rheap->Release();
  output->Release();
  motion->Release();
  depth->Release();
  color->Release();
  FreeLibrary(fsr);
  return finish("m4_fsr");
}
