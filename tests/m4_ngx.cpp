#include "test_common.hpp"

#include <dxgi1_6.h>
#include <wintrust.h>

#include <cmath>
#include <cstdlib>
#include <cwchar>

typedef unsigned int NgxResult;
constexpr NgxResult kNgxOk = 1;
struct NgxHandle { unsigned int Id; };
typedef NgxResult(__cdecl *PFN_InitProjectId)(const char *, int, const char *, const wchar_t *, ID3D12Device *, int, const void *);
typedef NgxResult(__cdecl *PFN_GetParams)(void **);
typedef NgxResult(__cdecl *PFN_DestroyParams)(void *);
typedef NgxResult(__cdecl *PFN_Create)(ID3D12GraphicsCommandList *, int, void *, NgxHandle **);
typedef NgxResult(__cdecl *PFN_Evaluate)(ID3D12GraphicsCommandList *, const NgxHandle *, void *, void *);
typedef NgxResult(__cdecl *PFN_Release)(NgxHandle *);
typedef void(__cdecl *PFN_SetUI)(void *, const char *, unsigned);
typedef void(__cdecl *PFN_SetI)(void *, const char *, int);
typedef void(__cdecl *PFN_SetF)(void *, const char *, float);
typedef void(__cdecl *PFN_SetRes)(void *, const char *, ID3D12Resource *);
typedef NgxResult(__cdecl *PFN_GetI)(void *, const char *, int *);
typedef NgxResult(__cdecl *PFN_GetUI)(void *, const char *, unsigned *);
typedef NgxResult(__cdecl *PFN_GetPtr)(void *, const char *, void **);
typedef NgxResult(__cdecl *PFN_Callback)(void *);

typedef NgxResult (*PFN_VGetI)(void *self, const char *, int *);
static NgxResult vtable_get_i(void *params, const char *name, int *out) {
  void **vtbl = *(void ***)params;
  return ((PFN_VGetI)vtbl[11])(params, name, out);
}

int main() {
  SetEnvironmentVariableA("D3D12MTL_NGX_SIGNED_FILE", "test");

  IDXGIFactory1 *factory = nullptr;
  HR(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory));
  wchar_t self[MAX_PATH], dir[MAX_PATH], ngx_path[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  wcscpy(dir, self);
  *wcsrchr(dir, L'\\') = 0;
  swprintf(ngx_path, MAX_PATH, L"%ls\\nvngx.dll", dir);
  auto wvt = (LONG(WINAPI *)(HWND, GUID *, LPVOID))(void *)GetProcAddress(LoadLibraryW(L"wintrust.dll"), "WinVerifyTrust");
  CHECK(wvt != nullptr, "WinVerifyTrust found");
  if (wvt) {
    GUID action = {0xaac56b, 0xcd44, 0x11d0, {0x8c, 0xc2, 0x0, 0xc0, 0x4f, 0xc2, 0x95, 0xee}};
    auto verify = [&](const wchar_t *path) {
      WINTRUST_FILE_INFO fi = {sizeof(fi), path, nullptr, nullptr};
      WINTRUST_DATA wd = {};
      wd.cbStruct = sizeof(wd);
      wd.dwUIChoice = WTD_UI_NONE;
      wd.fdwRevocationChecks = WTD_REVOKE_NONE;
      wd.dwUnionChoice = WTD_CHOICE_FILE;
      wd.pFile = &fi;
      wd.dwStateAction = WTD_STATEACTION_VERIFY;
      LONG r = wvt(nullptr, &action, &wd);
      wd.dwStateAction = WTD_STATEACTION_CLOSE;
      wvt(nullptr, &action, &wd);
      return r;
    };
    LONG ours = verify(ngx_path), other = verify(self);
    CHECK(ours == 0, "our NGX core passes the signature check (%#lx)", (unsigned long)ours);
    CHECK(other != 0, "another unsigned file still fails it (%#lx)", (unsigned long)other);
  }

  HMODULE ngx = LoadLibraryW(ngx_path);
  CHECK(ngx != nullptr, "nvngx.dll loads");
  if (!ngx) return finish("m4_ngx");
#define NGX(type, name) auto name = (type)(void *)GetProcAddress(ngx, "NVSDK_NGX_" #name)
  NGX(PFN_InitProjectId, D3D12_Init_ProjectID);
  NGX(PFN_GetParams, D3D12_GetCapabilityParameters);
  NGX(PFN_GetParams, D3D12_AllocateParameters);
  NGX(PFN_DestroyParams, D3D12_DestroyParameters);
  NGX(PFN_Create, D3D12_CreateFeature);
  NGX(PFN_Evaluate, D3D12_EvaluateFeature);
  NGX(PFN_Release, D3D12_ReleaseFeature);
  NGX(PFN_SetUI, Parameter_SetUI);
  NGX(PFN_SetI, Parameter_SetI);
  NGX(PFN_SetF, Parameter_SetF);
  NGX(PFN_SetRes, Parameter_SetD3d12Resource);
  NGX(PFN_GetI, Parameter_GetI);
  NGX(PFN_GetUI, Parameter_GetUI);
  NGX(PFN_GetPtr, Parameter_GetVoidPointer);
#undef NGX
  CHECK(D3D12_Init_ProjectID && D3D12_GetCapabilityParameters && D3D12_CreateFeature && D3D12_EvaluateFeature &&
            Parameter_GetI && Parameter_GetVoidPointer,
        "NGX exports present");

  Gpu g;
  HR(g.init());
  CHECK(D3D12_Init_ProjectID("test", 1, "5.4", L".", g.dev, 0x15, nullptr) == kNgxOk, "init");
  void *caps = nullptr;
  CHECK(D3D12_GetCapabilityParameters(&caps) == kNgxOk && caps, "capability parameters");
  int avail = -1, avail_v = -1, avail_short = -1;
  Parameter_GetI(caps, "SuperSampling.Available", &avail);
  vtable_get_i(caps, "SuperSampling.Available", &avail_v);
  Parameter_GetI(caps, "#\x01", &avail_short);
  CHECK(avail == 1 && avail_v == 1 && avail_short == 1, "DLSS available (C %d, vtable %d, short code %d)", avail, avail_v,
        avail_short);
  int fg_avail = -1;
  unsigned mfg_max = 0;
  vtable_get_i(caps, "FrameGeneration.Available", &fg_avail);
  Parameter_GetUI(caps, "DLSSG.MultiFrameCountMax", &mfg_max);
  CHECK(fg_avail == 1 && mfg_max == 2, "frame generation offered, multi-frame up to 2 generated (%d, %u)", fg_avail, mfg_max);
  int needs_driver = -1;
  vtable_get_i(caps, "SuperSampling.NeedsUpdatedDriver", &needs_driver);
  CHECK(needs_driver == 0, "no driver update needed (%d)", needs_driver);

  void *cb = nullptr;
  Parameter_GetVoidPointer(caps, "DLSSOptimalSettingsCallback", &cb);
  CHECK(cb != nullptr, "optimal settings callback");
  if (cb) {
    Parameter_SetUI(caps, "Width", 1728);
    Parameter_SetUI(caps, "Height", 1117);
    Parameter_SetI(caps, "PerfQualityValue", 2);
    CHECK(((PFN_Callback)cb)(caps) == kNgxOk, "callback runs");
    unsigned w = 0, h = 0;
    Parameter_GetUI(caps, "OutWidth", &w);
    Parameter_GetUI(caps, "OutHeight", &h);
    CHECK(w == 1152 && h == 745, "Quality render size %ux%u (1152x745)", w, h);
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

  void *params = nullptr;
  CHECK(D3D12_AllocateParameters(&params) == kNgxOk && params, "parameters");
  Parameter_SetUI(params, "Width", IW);
  Parameter_SetUI(params, "Height", IH);
  Parameter_SetUI(params, "OutWidth", OW);
  Parameter_SetUI(params, "OutHeight", OH);
  Parameter_SetI(params, "PerfQualityValue", 0);
  Parameter_SetI(params, "DLSS.Feature.Create.Flags", (1 << 0) | (1 << 3) | (1 << 6));
  NgxHandle *h = nullptr;
  g.begin();
  CHECK(D3D12_CreateFeature(g.list, 1, params, &h) == kNgxOk && h, "create DLSS feature");

  const float flat[4] = {0.25f, 0.5f, 0.75f, 1.0f}, zero[4] = {};
  float out_px[4] = {};
  ID3D12Resource *readback = nullptr;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
  UINT64 total = 0;
  {
    D3D12_RESOURCE_DESC od = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, OW, OH, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    g.dev->GetCopyableFootprints(&od, 0, 1, 0, &fp, nullptr, nullptr, &total);
    readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
  }
  for (int frame = 0; frame < 4 && h; frame++) {
    if (frame) g.begin();
    g.list->ClearRenderTargetView(rtv_color, flat, 0, nullptr);
    g.list->ClearRenderTargetView(rtv_motion, zero, 0, nullptr);
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
    Parameter_SetD3d12Resource(params, "Color", color);
    Parameter_SetD3d12Resource(params, "Depth", depth);
    Parameter_SetD3d12Resource(params, "MotionVectors", motion);
    Parameter_SetD3d12Resource(params, "Output", output);
    Parameter_SetF(params, "Jitter.Offset.X", frame & 1 ? 0.25f : -0.25f);
    Parameter_SetF(params, "Jitter.Offset.Y", frame & 2 ? 0.25f : -0.25f);
    Parameter_SetF(params, "MV.Scale.X", 1.0f);
    Parameter_SetF(params, "MV.Scale.Y", 1.0f);
    Parameter_SetI(params, "Reset", frame == 0);
    Parameter_SetUI(params, "DLSS.Render.Subrect.Dimensions.Width", IW);
    Parameter_SetUI(params, "DLSS.Render.Subrect.Dimensions.Height", IH);
    CHECK(D3D12_EvaluateFeature(g.list, h, params, nullptr) == kNgxOk, "evaluate frame %d", frame);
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
  if (h) {
    uint16_t *m = nullptr;
    HR(readback->Map(0, nullptr, (void **)&m));

    const uint16_t *px = (const uint16_t *)((const uint8_t *)m + (OH / 2) * fp.Footprint.RowPitch) + (OW / 2) * 4;
    for (int c = 0; c < 4; c++) {
      uint16_t v = px[c];
      int e = (v >> 10) & 31, f = v & 1023;
      out_px[c] = e ? ldexpf(1.0f + f / 1024.0f, e - 15) : ldexpf(f / 1024.0f, -14);
    }
    readback->Unmap(0, nullptr);
    bool ok = true;
    for (int c = 0; c < 3; c++) ok = ok && fabsf(out_px[c] - flat[c]) < 0.08f;
    CHECK(ok, "MetalFX output %.3f %.3f %.3f (expected %.2f %.2f %.2f)", out_px[0], out_px[1], out_px[2], flat[0], flat[1], flat[2]);
    CHECK(D3D12_ReleaseFeature(h) == kNgxOk, "release");
  }

  void *fg_params = nullptr;
  NgxHandle *fgh = nullptr;
  CHECK(D3D12_AllocateParameters(&fg_params) == kNgxOk && fg_params, "FG parameters");
  if (fg_params) {
    g.begin();
    CHECK(D3D12_CreateFeature(g.list, 11, fg_params, &fgh) == kNgxOk && fgh, "create DLSS-G feature");
    ID3D12Resource *bb = tex(OW, OH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
    ID3D12Resource *out_real = tex(OW, OH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    ID3D12Resource *out_interp = tex(OW, OH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    Parameter_SetD3d12Resource(fg_params, "DLSSG.Backbuffer", bb);
    Parameter_SetD3d12Resource(fg_params, "DLSSG.OutputReal", out_real);
    Parameter_SetD3d12Resource(fg_params, "DLSSG.OutputInterpolated", out_interp);
    Parameter_SetD3d12Resource(fg_params, "DLSSG.Depth", depth);
    Parameter_SetD3d12Resource(fg_params, "DLSSG.MVecs", motion);
    Parameter_SetUI(fg_params, "DLSSG.DepthSubrectWidth", IW);
    Parameter_SetUI(fg_params, "DLSSG.DepthSubrectHeight", IH);
    Parameter_SetF(fg_params, "DLSSG.MvecScaleX", 1.0f);
    Parameter_SetF(fg_params, "DLSSG.MvecScaleY", 1.0f);
    Parameter_SetI(fg_params, "DLSSG.DepthInverted", 1);
    Parameter_SetI(fg_params, "DLSSG.MultiFrameCount", 2);
    Parameter_SetI(fg_params, "DLSSG.MultiFrameIndex", 1);
    CHECK(D3D12_EvaluateFeature(g.list, fgh, fg_params, nullptr) == kNgxOk, "evaluate DLSS-G 3x index 1");
    Parameter_SetD3d12Resource(fg_params, "DLSSG.OutputReal", nullptr);
    Parameter_SetI(fg_params, "DLSSG.MultiFrameIndex", 2);
    CHECK(D3D12_EvaluateFeature(g.list, fgh, fg_params, nullptr) == kNgxOk, "evaluate DLSS-G 3x index 2 (null OutputReal)");
    g.submit_and_wait();
    if (fgh) CHECK(D3D12_ReleaseFeature(fgh) == kNgxOk, "release DLSS-G feature");
    out_interp->Release();
    out_real->Release();
    bb->Release();
    D3D12_DestroyParameters(fg_params);
  }

  {
    ID3D12Resource *c11 = tex(IW, IH, DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource *o11 = tex(OW, OH, DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12Resource *rm  = tex(IW, IH, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RESOURCE_DESC cd11 = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, IW, IH, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    D3D12_RESOURCE_DESC od11 = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, OW, OH, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC rmd  = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, IW, IH, 1, 1, DXGI_FORMAT_R8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT cfp = {}, ofp = {}, rfp = {};
    UINT64 ctot = 0, otot = 0, rtot = 0;
    g.dev->GetCopyableFootprints(&cd11, 0, 1, 0, &cfp, nullptr, nullptr, &ctot);
    g.dev->GetCopyableFootprints(&od11, 0, 1, 0, &ofp, nullptr, nullptr, &otot);
    g.dev->GetCopyableFootprints(&rmd,  0, 1, 0, &rfp, nullptr, nullptr, &rtot);
    ID3D12Resource *up_c = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, ctot, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *up_r = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, rtot, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *rb_o = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, otot, D3D12_RESOURCE_STATE_COPY_DEST);
    uint8_t *cm = nullptr, *rmm = nullptr;
    HR(up_c->Map(0, nullptr, (void **)&cm));
    HR(up_r->Map(0, nullptr, (void **)&rmm));
    for (UINT y = 0; y < IH; y++) {
      uint32_t *row = (uint32_t *)(cm + y * cfp.Footprint.RowPitch);
      uint8_t *rrow = rmm + y * rfp.Footprint.RowPitch;
      for (UINT x = 0; x < IW; x++) {
        bool puddle = (x >= 26 && x < 38 && y >= 26 && y < 38);
        row[x] = puddle ? 0xF83E07C0u : 0x781E03C0u;
        rrow[x] = puddle ? 0xFFu : 0x10u;
      }
    }
    up_c->Unmap(0, nullptr);
    up_r->Unmap(0, nullptr);

    void *p11 = nullptr;
    NgxHandle *h11 = nullptr;
    CHECK(D3D12_AllocateParameters(&p11) == kNgxOk && p11, "RG11B10 parameters");
    Parameter_SetUI(p11, "Width", IW);
    Parameter_SetUI(p11, "Height", IH);
    Parameter_SetUI(p11, "OutWidth", OW);
    Parameter_SetUI(p11, "OutHeight", OH);
    Parameter_SetI(p11, "PerfQualityValue", 0);
    Parameter_SetI(p11, "DLSS.Feature.Create.Flags", (1 << 0) | (1 << 3) | (1 << 6));
    g.begin();
    D3D12_TEXTURE_COPY_LOCATION dc = {c11, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, sc = {up_c, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    sc.PlacedFootprint = cfp;
    g.list->CopyTextureRegion(&dc, 0, 0, 0, &sc, nullptr);
    D3D12_TEXTURE_COPY_LOCATION dr = {rm, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, sr = {up_r, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    sr.PlacedFootprint = rfp;
    g.list->CopyTextureRegion(&dr, 0, 0, 0, &sr, nullptr);
    D3D12_RESOURCE_BARRIER in_b[2] = {
        transition(c11, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        transition(rm,  D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
    g.list->ResourceBarrier(2, in_b);
    CHECK(D3D12_CreateFeature(g.list, 1, p11, &h11) == kNgxOk && h11, "create RG11B10 DLSS feature");
    for (int f = 0; f < 3 && h11; f++) {
      if (f) g.begin();
      Parameter_SetD3d12Resource(p11, "Color", c11);
      Parameter_SetD3d12Resource(p11, "Depth", depth);
      Parameter_SetD3d12Resource(p11, "MotionVectors", motion);
      Parameter_SetD3d12Resource(p11, "DLSS.Input.Bias.Current.Color.Mask", rm);
      Parameter_SetD3d12Resource(p11, "Output", o11);
      Parameter_SetF(p11, "Jitter.Offset.X", 0.0f);
      Parameter_SetF(p11, "Jitter.Offset.Y", 0.0f);
      Parameter_SetF(p11, "MV.Scale.X", 1.0f);
      Parameter_SetF(p11, "MV.Scale.Y", 1.0f);
      Parameter_SetI(p11, "Reset", f == 0);
      Parameter_SetUI(p11, "DLSS.Render.Subrect.Dimensions.Width", IW);
      Parameter_SetUI(p11, "DLSS.Render.Subrect.Dimensions.Height", IH);
      CHECK(D3D12_EvaluateFeature(g.list, h11, p11, nullptr) == kNgxOk, "evaluate RG11B10 frame %d", f);
      if (f == 2) {
        D3D12_RESOURCE_BARRIER ob = transition(o11, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g.list->ResourceBarrier(1, &ob);
        D3D12_TEXTURE_COPY_LOCATION do11 = {rb_o, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}}, so11 = {o11, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        do11.PlacedFootprint = ofp;
        g.list->CopyTextureRegion(&do11, 0, 0, 0, &so11, nullptr);
      }
      g.submit_and_wait();
    }
    if (h11) {
      auto dec11 = [](uint32_t bits) -> float {
        int e = (bits >> 6) & 31, m = bits & 63;
        if (e == 31) return m ? NAN : INFINITY;
        return e ? ldexpf(1.0f + m / 64.0f, e - 15) : ldexpf(m / 64.0f, -14);
      };
      auto dec10 = [](uint32_t bits) -> float {
        int e = (bits >> 5) & 31, m = bits & 31;
        if (e == 31) return m ? NAN : INFINITY;
        return e ? ldexpf(1.0f + m / 32.0f, e - 15) : ldexpf(m / 32.0f, -14);
      };
      uint8_t *om = nullptr;
      HR(rb_o->Map(0, nullptr, (void **)&om));
      UINT nonfinite = 0, dark_core = 0, dark_ring = 0;
      float core_r = 0.0f;
      for (UINT y = 0; y < OH; y++) {
        const uint32_t *row = (const uint32_t *)(om + y * ofp.Footprint.RowPitch);
        for (UINT x = 0; x < OW; x++) {
          uint32_t p = row[x];
          float r = dec11(p & 0x7FFu), gr = dec11((p >> 11) & 0x7FFu), b = dec10((p >> 22) & 0x3FFu);
          if (!std::isfinite(r) || !std::isfinite(gr) || !std::isfinite(b)) nonfinite++;
          if (x >= 56 && x < 72 && y >= 56 && y < 72) {
            if (r < 100.0f || gr < 100.0f || b < 100.0f) dark_core++;
            if (x == 64 && y == 64) core_r = r;
          } else if (r < 0.7f || gr < 0.7f || b < 0.7f) {
            dark_ring++;
          }
        }
      }
      rb_o->Unmap(0, nullptr);
      CHECK(nonfinite == 0 && dark_core == 0 && dark_ring == 0,
            "RG11B10 +Inf puddle stays finite bright without black core or dark ring (core=%.1f, nonfinite=%u, dark_core=%u, dark_ring=%u)",
            core_r, nonfinite, dark_core, dark_ring);
      D3D12_ReleaseFeature(h11);
    }
    D3D12_DestroyParameters(p11);
    rb_o->Release(); up_r->Release(); up_c->Release(); rm->Release(); o11->Release(); c11->Release();
  }

  {
    int rr_avail = 0;
    Parameter_GetI(caps, "SuperSamplingDenoising.Available", &rr_avail);
    CHECK(rr_avail == 1, "DLSS Ray Reconstruction (feature 13) advertised available (%d)", rr_avail);
    ID3D12Resource *diff = tex(IW, IH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource *spec = tex(IW, IH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource *norm = tex(IW, IH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource *rgh = tex(IW, IH, DXGI_FORMAT_R16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource *rr_out = tex(OW, OH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12Resource *rr_mv = tex(IW, IH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    void *prr = nullptr;
    D3D12_AllocateParameters(&prr);
    Parameter_SetUI(prr, "Width", IW); Parameter_SetUI(prr, "Height", IH);
    Parameter_SetUI(prr, "OutWidth", OW); Parameter_SetUI(prr, "OutHeight", OH);
    Parameter_SetI(prr, "DLSS.Feature.Create.Flags", (1 << 0) | (1 << 6));
    NgxHandle *hrr = nullptr;
    g.begin();
    CHECK(D3D12_CreateFeature(g.list, 13, prr, &hrr) == kNgxOk && hrr, "create DLSS Ray Reconstruction feature (13)");
    if (hrr) {
      Parameter_SetD3d12Resource(prr, "Color", color);
      Parameter_SetD3d12Resource(prr, "Depth", depth);
      Parameter_SetD3d12Resource(prr, "MotionVectors", rr_mv);
      Parameter_SetD3d12Resource(prr, "DiffuseAlbedo", diff);
      Parameter_SetD3d12Resource(prr, "SpecularAlbedo", spec);
      Parameter_SetD3d12Resource(prr, "Normals", norm);
      Parameter_SetD3d12Resource(prr, "Roughness", rgh);
      Parameter_SetD3d12Resource(prr, "Output", rr_out);
      Parameter_SetI(prr, "Reset", 1);
      CHECK(D3D12_EvaluateFeature(g.list, hrr, prr, nullptr) == kNgxOk, "evaluate DLSS Ray Reconstruction feature (13)");
    }
    g.submit_and_wait();
    if (hrr) CHECK(D3D12_ReleaseFeature(hrr) == kNgxOk, "release feature 13");
    D3D12_DestroyParameters(prr);
    rr_mv->Release(); rr_out->Release(); rgh->Release(); norm->Release(); spec->Release(); diff->Release();
  }

  {
    const int kQuals[3] = {2  , 1  , 5  };
    const UINT kInW[3]  = {85, 74, 128};
    for (int qi = 0; qi < 3; ++qi) {
      UINT qw = kInW[qi];
      void *pq = nullptr;
      D3D12_AllocateParameters(&pq);
      Parameter_SetUI(pq, "Width", qw); Parameter_SetUI(pq, "Height", qw);
      Parameter_SetUI(pq, "OutWidth", OW); Parameter_SetUI(pq, "OutHeight", OH);
      Parameter_SetI(pq, "PerfQualityValue", kQuals[qi]);
      Parameter_SetI(pq, "DLSS.Feature.Create.Flags", (1 << 0) | (1 << 3) | (1 << 6));
      ID3D12Resource *qc = tex(qw, qw, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
      ID3D12Resource *qd = tex(qw, qw, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
      D3D12_DESCRIPTOR_HEAP_DESC qrh = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
      D3D12_DESCRIPTOR_HEAP_DESC qdh = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
      ID3D12DescriptorHeap *qrheap = nullptr, *qdheap = nullptr;
      HR(g.dev->CreateDescriptorHeap(&qrh, __uuidof(ID3D12DescriptorHeap), (void **)&qrheap));
      HR(g.dev->CreateDescriptorHeap(&qdh, __uuidof(ID3D12DescriptorHeap), (void **)&qdheap));
      g.dev->CreateRenderTargetView(qc, nullptr, cpu_start(qrheap));
      g.dev->CreateDepthStencilView(qd, nullptr, cpu_start(qdheap));

      NgxHandle *hq = nullptr;
      g.begin();
      g.list->ClearRenderTargetView(cpu_start(qrheap), flat, 0, nullptr);
      g.list->ClearDepthStencilView(cpu_start(qdheap), D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, nullptr);
      CHECK(D3D12_CreateFeature(g.list, 1, pq, &hq) == kNgxOk && hq, "create DLSS 4 preset %d (%ux%u -> %ux%u)", kQuals[qi], qw, qw, OW, OH);
      if (hq) {
        Parameter_SetD3d12Resource(pq, "Color", qc);
        Parameter_SetD3d12Resource(pq, "Depth", qd);
        Parameter_SetD3d12Resource(pq, "MotionVectors", motion);
        Parameter_SetD3d12Resource(pq, "Output", output);
        Parameter_SetF(pq, "Jitter.Offset.X", 0.0f);
        Parameter_SetF(pq, "Jitter.Offset.Y", 0.0f);
        Parameter_SetI(pq, "Reset", 1);
        CHECK(D3D12_EvaluateFeature(g.list, hq, pq, nullptr) == kNgxOk, "evaluate DLSS 4 preset %d", kQuals[qi]);
        D3D12_RESOURCE_BARRIER ob = transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g.list->ResourceBarrier(1, &ob);
        D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}}, src = {output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst.PlacedFootprint = fp;
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        D3D12_RESOURCE_BARRIER back = transition(output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g.list->ResourceBarrier(1, &back);
      }
      g.submit_and_wait();
      if (hq) {
        uint8_t *mapped = nullptr;
        HR(readback->Map(0, nullptr, (void **)&mapped));
        const uint16_t *px = (const uint16_t *)(mapped + 64 * fp.Footprint.RowPitch) + 64 * 4;
        auto h2f = [](uint16_t bits) -> float {
          uint32_t s = (uint32_t)(bits & 0x8000u) << 16;
          uint32_t e = (bits >> 10) & 0x1Fu;
          uint32_t m = bits & 0x3FFu;
          uint32_t v = (e == 0) ? s : (s | ((e + 112u) << 23) | (m << 13));
          float f = 0.0f;
          memcpy(&f, &v, 4);
          return f;
        };
        float r = h2f(px[0]), gr = h2f(px[1]), b = h2f(px[2]);
        readback->Unmap(0, nullptr);
        CHECK(std::fabs(r - 0.25f) < 0.03f && std::fabs(gr - 0.5f) < 0.03f && std::fabs(b - 0.75f) < 0.03f,
              "DLSS 4 preset %d center=(%.3f,%.3f,%.3f) ~= (0.25,0.50,0.75)", kQuals[qi], r, gr, b);
        D3D12_ReleaseFeature(hq);
      }
      D3D12_DestroyParameters(pq);
      qdheap->Release(); qrheap->Release(); qd->Release(); qc->Release();
    }
  }

  D3D12_DestroyParameters(params);
  D3D12_DestroyParameters(caps);
  readback->Release();
  output->Release();
  motion->Release();
  depth->Release();
  color->Release();
  rheap->Release();
  dheap->Release();
  g.release();
  factory->Release();
  return finish("m4_ngx");
}
