#include "dxr_pipeline.hpp"
#include "dxil_dxr_reporthit.hpp"
#include "atomic64_locks.hpp"
#include "dxil_atomic64_full.hpp"

#include <metal_irconverter/metal_irconverter.h>
#include <metal_irconverter_runtime/metal_irconverter_runtime.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace d3d12mtl::backend {

static constexpr NSUInteger kDxrDispatchArgsBindPoint = 3;
static_assert(sizeof(IRShaderIdentifier) == 32);
static_assert(offsetof(IRDispatchRaysDescriptor, Width) == 88);
static_assert(offsetof(IRDispatchRaysArgument, GRS) == 104);
static_assert(sizeof(IRDispatchRaysArgument) <= 160);

namespace {

struct DxrMsc {
#define DFN(x) decltype(&::x) x = nullptr;
  DFN(IRCompilerCreate)
  DFN(IRCompilerDestroy)
  DFN(IRCompilerSetMinimumGPUFamily)
  DFN(IRCompilerSetMinimumDeploymentTarget)
  DFN(IRCompilerSetGlobalRootSignature)
  DFN(IRCompilerSetLocalRootSignature)
  DFN(IRCompilerSetHitgroupType)
  DFN(IRCompilerSetEntryPointName)
  DFN(IRCompilerSetValidationFlags)
  DFN(IRCompilerIgnoreDebugInformation)
  DFN(IRCompilerSetCompatibilityFlags)
  DFN(IRCompilerSetRayTracingPipelineConfiguration)
  DFN(IRCompilerAllocCompileAndLink)
  DFN(IRCompilerAllocCombineCompileAndLink)
  DFN(IRRayTracingPipelineConfigurationCreate)
  DFN(IRRayTracingPipelineConfigurationDestroy)
  DFN(IRRayTracingPipelineConfigurationSetMaxAttributeSizeInBytes)
  DFN(IRRayTracingPipelineConfigurationSetPipelineFlags)
  DFN(IRRayTracingPipelineConfigurationSetIntrinsicMasks)
  DFN(IRRayTracingPipelineConfigurationSetMaxRecursiveDepth)
  DFN(IRRayTracingPipelineConfigurationSetRayGenerationCompilationMode)
  DFN(IRRayTracingPipelineConfigurationSetIntersectionFunctionCompilationMode)
  DFN(IRMetalLibSynthesizeIndirectRayDispatchFunction)
  DFN(IRMetalLibSynthesizeIndirectIntersectionFunction)
  DFN(IRObjectCreateFromDXIL)
  DFN(IRObjectDestroy)
  DFN(IRObjectGetMetalIRShaderStage)
  DFN(IRObjectGetMetalLibBinary)
  DFN(IRMetalLibBinaryCreate)
  DFN(IRMetalLibBinaryDestroy)
  DFN(IRMetalLibGetBytecodeSize)
  DFN(IRMetalLibGetBytecode)
  DFN(IRRootSignatureCreateFromDescriptor)
  DFN(IRRootSignatureDestroy)
  DFN(IRErrorGetCode)
  DFN(IRErrorDestroy)
#undef DFN
  bool ok = false;
};

DxrMsc &dxr_msc() {
  static DxrMsc m;
  static std::once_flag once;
  std::call_once(once, [] {
    const char *path = getenv("D3D12MTL_MSC_PATH");
    if (!path) path = "/usr/local/lib/libmetalirconverter.dylib";
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;
    bool all = true;
#define DLD(x)                                                                                                         \
  m.x = reinterpret_cast<decltype(m.x)>(dlsym(lib, #x));                                                               \
  if (!m.x) all = false;
    DLD(IRCompilerCreate) DLD(IRCompilerDestroy) DLD(IRCompilerSetMinimumGPUFamily)
    DLD(IRCompilerSetMinimumDeploymentTarget) DLD(IRCompilerSetGlobalRootSignature)
    DLD(IRCompilerSetLocalRootSignature) DLD(IRCompilerSetHitgroupType) DLD(IRCompilerSetEntryPointName)
    DLD(IRCompilerSetValidationFlags) DLD(IRCompilerIgnoreDebugInformation) DLD(IRCompilerSetCompatibilityFlags)
    DLD(IRCompilerSetRayTracingPipelineConfiguration) DLD(IRCompilerAllocCompileAndLink)
    DLD(IRCompilerAllocCombineCompileAndLink) DLD(IRRayTracingPipelineConfigurationCreate)
    DLD(IRRayTracingPipelineConfigurationDestroy) DLD(IRRayTracingPipelineConfigurationSetMaxAttributeSizeInBytes)
    DLD(IRRayTracingPipelineConfigurationSetPipelineFlags) DLD(IRRayTracingPipelineConfigurationSetIntrinsicMasks)
    DLD(IRRayTracingPipelineConfigurationSetMaxRecursiveDepth)
    DLD(IRRayTracingPipelineConfigurationSetRayGenerationCompilationMode)
    DLD(IRRayTracingPipelineConfigurationSetIntersectionFunctionCompilationMode)
    DLD(IRMetalLibSynthesizeIndirectRayDispatchFunction) DLD(IRMetalLibSynthesizeIndirectIntersectionFunction)
    DLD(IRObjectCreateFromDXIL) DLD(IRObjectDestroy) DLD(IRObjectGetMetalIRShaderStage)
    DLD(IRObjectGetMetalLibBinary) DLD(IRMetalLibBinaryCreate) DLD(IRMetalLibBinaryDestroy)
    DLD(IRMetalLibGetBytecodeSize) DLD(IRMetalLibGetBytecode) DLD(IRRootSignatureCreateFromDescriptor)
    DLD(IRRootSignatureDestroy) DLD(IRErrorGetCode) DLD(IRErrorDestroy)
#undef DLD
    m.ok = all;
  });
  return m;
}

struct GUIDx {
  uint32_t a;
  uint16_t b, c;
  uint8_t d[8];
};
typedef int32_t (*DxcCreateFn)(const GUIDx &, const GUIDx &, void **);
const GUIDx kClsidLib = {0x6245d6af, 0x66e0, 0x48fd, {0x80, 0xb4, 0x4d, 0x27, 0x17, 0x96, 0x74, 0x8c}};
const GUIDx kIidLib = {0xe5204dc7, 0xd18c, 0x4c3c, {0xbd, 0xfb, 0x85, 0x16, 0x73, 0x98, 0x0f, 0xe7}};
const GUIDx kClsidLnk = {0xef6a8087, 0xb0ea, 0x4d56, {0x9e, 0x45, 0xd0, 0x7e, 0x1a, 0x8b, 0x78, 0x06}};
const GUIDx kIidLnk = {0xf1b5be2a, 0x62dd, 0x4327, {0xa1, 0xc2, 0x42, 0xac, 0x1e, 0x1e, 0x78, 0xe6}};

template <typename F> F dxc_slot(void *obj, int i) { return reinterpret_cast<F>((*reinterpret_cast<void ***>(obj))[i]); }
void dxc_rel(void *obj) {
  if (obj) dxc_slot<uint32_t (*)(void *)>(obj, 2)(obj);
}

DxcCreateFn get_dxc_create() {
  static DxcCreateFn fn = nullptr;
  static std::once_flag once;
  std::call_once(once, [] {
    std::vector<std::string> paths;
    if (const char *e = getenv("D3D12MTL_DXCOMPILER_PATH")) paths.push_back(e);
    Dl_info info;
    if (dladdr((const void *)&get_dxc_create, &info) && info.dli_fname) {
      std::string self = info.dli_fname;
      paths.push_back(self.substr(0, self.rfind('/') + 1) + "libdxcompiler.dylib");
    }
    paths.push_back("/usr/local/lib/libdxcompiler.dylib");
    for (const auto &p : paths) {
      void *h = dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
      if (!h) continue;
      fn = reinterpret_cast<DxcCreateFn>(dlsym(h, "DxcCreateInstance"));
      if (fn) return;
    }
  });
  return fn;
}

void dxr_md5_block(uint32_t state[4], const uint8_t *block) {
  static const uint32_t shifts[4][4] = {{7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};
  static const uint32_t sines[64] = {
      0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
      0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
      0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
      0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
      0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
      0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
      0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
      0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
  uint32_t words[16], a = state[0], b = state[1], c = state[2], d = state[3];
  memcpy(words, block, sizeof(words));
  for (uint32_t i = 0; i < 64; i++) {
    const uint32_t round = i / 16;
    uint32_t mixed, word;
    if (round == 0) mixed = (b & c) | (~b & d), word = i;
    else if (round == 1) mixed = (d & b) | (~d & c), word = (5 * i + 1) % 16;
    else if (round == 2) mixed = b ^ c ^ d, word = (3 * i + 5) % 16;
    else mixed = c ^ (b | ~d), word = (7 * i) % 16;
    const uint32_t sum = a + mixed + sines[i] + words[word], shift = shifts[round][i % 4];
    a = d; d = c; c = b;
    b += (sum << shift) | (sum >> (32 - shift));
  }
  state[0] += a; state[1] += b; state[2] += c; state[3] += d;
}

void write_dxbc_hash(uint8_t *container, size_t size) {
  uint32_t state[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
  const uint8_t *bytes = container + 20;
  const size_t length = size > 20 ? size - 20 : 0, rest = length % 64;
  for (size_t at = 0; at + 64 <= length; at += 64) dxr_md5_block(state, bytes + at);
  const uint32_t bits = (uint32_t)(length * 8), ending = (bits >> 2) | 1u;
  uint8_t last[2][64] = {};
  const bool alone = rest >= 56;
  uint8_t *block = last[alone];
  if (alone) {
    memcpy(last[0], bytes + length - rest, rest);
    last[0][rest] = 0x80;
    dxr_md5_block(state, last[0]);
    memcpy(block, &bits, 4);
  } else {
    memcpy(block, &bits, 4);
    memcpy(block + 4, bytes + length - rest, rest);
    block[4 + rest] = 0x80;
  }
  memcpy(block + 60, &ending, 4);
  dxr_md5_block(state, block);
  memcpy(container + 4, state, 16);
}

std::vector<uint8_t> strip_dxbc_vers(const uint8_t *data, size_t size) {
  if (!data || size < 32 || memcmp(data, "DXBC", 4) != 0) return {};
  uint32_t part_cnt = 0;
  memcpy(&part_cnt, data + 28, 4);
  if (32ull + (uint64_t)part_cnt * 4ull > size) return {};
  struct Part { uint32_t off, sz; };
  std::vector<Part> keep;
  bool found_vers = false;
  for (uint32_t i = 0; i < part_cnt; i++) {
    uint32_t off = 0;
    memcpy(&off, data + 32 + i * 4, 4);
    if ((uint64_t)off + 8ull > size) return {};
    uint32_t psz = 0;
    memcpy(&psz, data + off + 4, 4);
    if ((uint64_t)off + 8ull + psz > size) return {};
    if (memcmp(data + off, "VERS", 4) == 0) {
      found_vers = true;
      continue;
    }
    keep.push_back({off, psz});
  }
  if (!found_vers) return {};
  uint32_t n = (uint32_t)keep.size();
  uint32_t cur = 32u + n * 4u;
  uint32_t total = cur;
  for (const auto &p : keep) total += 8u + ((p.sz + 3u) & ~3u);
  std::vector<uint8_t> out(total, 0);
  memcpy(out.data(), "DXBC", 4);
  uint32_t one = 1u;
  memcpy(out.data() + 20, &one, 4);
  memcpy(out.data() + 24, &total, 4);
  memcpy(out.data() + 28, &n, 4);
  for (uint32_t i = 0; i < n; i++) {
    memcpy(out.data() + 32 + i * 4, &cur, 4);
    memcpy(out.data() + cur, data + keep[i].off, 8u + keep[i].sz);
    cur += 8u + ((keep[i].sz + 3u) & ~3u);
  }
  write_dxbc_hash(out.data(), out.size());
  return out;
}

bool link_dxil_libraries(const std::vector<std::pair<const uint8_t *, size_t>> &libs, const char *export_ep,
                         std::vector<uint8_t> &out) {
  out.clear();
  DxcCreateFn create = get_dxc_create();
  if (!create || libs.empty()) return false;
  void *dlib = nullptr;
  void *dlnk = nullptr;
  if (create(kClsidLib, kIidLib, &dlib) < 0 || !dlib) return false;
  if (create(kClsidLnk, kIidLnk, &dlnk) < 0 || !dlnk) {
    dxc_rel(dlib);
    return false;
  }

  std::vector<std::wstring> names;
  names.reserve(libs.size());
  std::vector<const wchar_t *> name_ptrs;
  name_ptrs.reserve(libs.size());
  std::vector<void *> blobs;
  std::vector<std::vector<uint8_t>> stripped(libs.size());
  bool ok = true;
  for (size_t i = 0; i < libs.size(); i++) {
    stripped[i] = strip_dxbc_vers(libs[i].first, libs[i].second);
    const uint8_t *lp = stripped[i].empty() ? libs[i].first : stripped[i].data();
    size_t lsz = stripped[i].empty() ? libs[i].second : stripped[i].size();
    void *blob = nullptr;
    int32_t hr = dxc_slot<int32_t (*)(void *, const void *, uint32_t, uint32_t, void **)>(dlib, 6)(
        dlib, lp, (uint32_t)lsz, 0u, &blob);
    if (hr < 0 || !blob) { ok = false; break; }
    blobs.push_back(blob);
    names.push_back(L"lib" + std::to_wstring(i));
    name_ptrs.push_back(names.back().c_str());
    hr = dxc_slot<int32_t (*)(void *, const wchar_t *, void *)>(dlnk, 3)(dlnk, names.back().c_str(), blob);
    if (hr < 0) { BERR("DXC RegisterLibrary[%zu] failed hr=0x%x", i, (unsigned)hr); ok = false; break; }
  }

  std::wstring ep_w;
  if (export_ep && *export_ep) {
    for (const unsigned char *p = (const unsigned char *)export_ep; *p; p++) ep_w.push_back((wchar_t)*p);
  }
  const wchar_t *largs[2] = {L"-exports", ep_w.c_str()};
  const uint32_t larg_cnt = ep_w.empty() ? 0u : 2u;

  if (ok) {
    static const wchar_t *kProfiles[] = {L"lib_6_6", L"lib_6_5", L"lib_6_3"};
    for (int mode = 0; mode < 2 && out.empty(); mode++) {
      const uint32_t ac = (mode == 0) ? larg_cnt : 0u;
      for (const wchar_t *prof : kProfiles) {
        void *res = nullptr;
        int32_t hr = dxc_slot<int32_t (*)(void *, const wchar_t *, const wchar_t *, const wchar_t *const *, uint32_t,
                                          const wchar_t *const *, uint32_t, void **)>(dlnk, 4)(
            dlnk, L"", prof, name_ptrs.data(), (uint32_t)name_ptrs.size(), ac ? largs : nullptr, ac, &res);
        if (hr >= 0 && res) {
          int32_t st = -1;
          dxc_slot<int32_t (*)(void *, int32_t *)>(res, 3)(res, &st);
          if (st >= 0) {
            void *rblob = nullptr;
            if (dxc_slot<int32_t (*)(void *, void **)>(res, 4)(res, &rblob) >= 0 && rblob) {
              const uint8_t *p = reinterpret_cast<const uint8_t *>(dxc_slot<void *(*)(void *)>(rblob, 3)(rblob));
              size_t sz = dxc_slot<size_t (*)(void *)>(rblob, 4)(rblob);
              if (p && sz) out.assign(p, p + sz);
              dxc_rel(rblob);
            }
          } else if (mode == 1) {
            void *eblob = nullptr;
            if (dxc_slot<int32_t (*)(void *, void **)>(res, 5)(res, &eblob) >= 0 && eblob) {
              const char *ep = reinterpret_cast<const char *>(dxc_slot<void *(*)(void *)>(eblob, 3)(eblob));
              size_t esz = dxc_slot<size_t (*)(void *)>(eblob, 4)(eblob);
              if (ep && esz) BERR("DXC link failed (%s): %.*s", export_ep ? export_ep : "-", (int)std::min<size_t>(esz, 256), ep);
              dxc_rel(eblob);
            }
          }
          dxc_rel(res);
        }
        if (!out.empty()) break;
      }
    }
  }

  for (void *b : blobs) dxc_rel(b);
  dxc_rel(dlnk);
  dxc_rel(dlib);
  return !out.empty();
}

uint64_t fnv1a_bytes(uint64_t h, const void *p, size_t n) {
  const auto *b = static_cast<const uint8_t *>(p);
  for (size_t i = 0; i < n; i++) {
    h ^= b[i];
    h *= 1099511628211ull;
  }
  return h;
}

uint64_t fnv1a_u64(uint64_t h, uint64_t v) { return fnv1a_bytes(h, &v, 8); }

uint64_t fnv1a_str(uint64_t h, const char *s) {
  if (!s) return fnv1a_u64(h, 0);
  h = fnv1a_bytes(h, s, strlen(s));
  return fnv1a_u64(h, 0xff);
}

id<MTLLibrary> metallib_to_mtl(id<MTLDevice> dev, IRMetalLibBinary *ml) {
  DxrMsc &m = dxr_msc();
  size_t sz = m.IRMetalLibGetBytecodeSize(ml);
  if (!sz) return nil;
  std::vector<uint8_t> buf(sz);
  m.IRMetalLibGetBytecode(ml, buf.data());
  dispatch_data_t dd = dispatch_data_create(buf.data(), buf.size(), nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  NSError *err = nil;
  id<MTLLibrary> lib = [dev newLibraryWithData:dd error:&err];
  if (!lib) BERR("DXR newLibraryWithData failed: %s", err ? err.localizedDescription.UTF8String : "?");
  return lib;
}

struct RtCompiledExport {
  uint32_t main_slot = 0;
  uint32_t isect_slot = 0;
  id<MTLFunction> main_fn = nil;
  id<MTLFunction> isect_fn = nil;
  uint64_t local_samplers_va = 0;
  uint8_t identifier[32] = {};
};

struct DxrSynthSet {
  id<MTLFunction> ind_fn = nil;
  id<MTLFunction> tri_fn = nil;
  id<MTLFunction> proc_fn = nil;
};

struct DxrDeviceState {
  std::mutex lock;
  std::atomic<uint32_t> next_vft_slot{1};
  std::atomic<uint64_t> next_fn_uid{1};
  IRRootSignature *empty_rs = nullptr;
  IRRootSignature *a64_empty_rs = nullptr;
  std::unordered_map<uint64_t, id<MTLFunction>> fn_cache;
  std::unordered_map<uint64_t, DxrSynthSet> synth_cache;
  std::unordered_map<d3dmtl_handle, std::shared_ptr<RtCompiledExport>> live_exports;
  id<MTLComputePipelineState> ei_prepare_rays = nil;
  id<MTLComputePipelineState> direct_pred_rays = nil;
  id<MTLFunction> custom_raygen_ind = nil;
  ~DxrDeviceState() {
    if (empty_rs && dxr_msc().ok) dxr_msc().IRRootSignatureDestroy(empty_rs);
    if (a64_empty_rs && dxr_msc().ok) dxr_msc().IRRootSignatureDestroy(a64_empty_rs);
  }
};

std::mutex g_dxr_dev_lock;
std::unordered_map<Device *, std::unique_ptr<DxrDeviceState>> g_dxr_devs;

DxrDeviceState &dxr_dev_state(Device *d) {
  std::lock_guard<std::mutex> g(g_dxr_dev_lock);
  auto &p = g_dxr_devs[d];
  if (!p) p = std::make_unique<DxrDeviceState>();
  return *p;
}

IRRootSignature *get_empty_rs(DxrDeviceState &st) {
  std::lock_guard<std::mutex> g(st.lock);
  if (!st.empty_rs) {
    IRVersionedRootSignatureDescriptor desc{};
    desc.version = IRRootSignatureVersion_1_1;
    IRError *err = nullptr;
    st.empty_rs = dxr_msc().IRRootSignatureCreateFromDescriptor(&desc, &err);
    if (err) dxr_msc().IRErrorDestroy(err);
  }
  return st.empty_rs;
}

IRRootSignature *get_a64_empty_rs(DxrDeviceState &st) {
  std::lock_guard<std::mutex> g(st.lock);
  if (!st.a64_empty_rs) {
    IRRootParameter1 p{};
    p.ParameterType = IRRootParameterTypeUAV;
    p.ShaderVisibility = IRShaderVisibilityAll;
    p.Descriptor = {0u, kA64LockSpace, IRRootDescriptorFlagNone};
    IRVersionedRootSignatureDescriptor desc{};
    desc.version = IRRootSignatureVersion_1_1;
    desc.desc_1_1.NumParameters = 1;
    desc.desc_1_1.pParameters = &p;
    IRError *err = nullptr;
    st.a64_empty_rs = dxr_msc().IRRootSignatureCreateFromDescriptor(&desc, &err);
    if (err) dxr_msc().IRErrorDestroy(err);
  }
  return st.a64_empty_rs;
}

NSString *const kDxrIndirectSource = @
"#include <metal_stdlib>\n"
"#include <metal_raytracing>\n"
"using namespace metal;\n"
"struct top_level_global_ab;\n"
"using top_level_local_ab = uchar;\n"
"struct res_desc_heap_ab;\n"
"struct smp_desc_heap_ab;\n"
"struct IRShaderIdentifier { ulong intersectionShaderHandle, shaderHandle, localRootSignatureSamplersBuffer, pad0; };\n"
"struct IRVirtualAddressRange { ulong StartAddress, SizeInBytes; };\n"
"struct IRVirtualAddressRangeAndStride { ulong StartAddress, SizeInBytes, StrideInBytes; };\n"
"struct IRDispatchRaysDescriptor {\n"
"  IRVirtualAddressRange RayGenerationShaderRecord;\n"
"  IRVirtualAddressRangeAndStride MissShaderTable, HitGroupTable, CallableShaderTable;\n"
"  uint Width, Height, Depth;\n"
"};\n"
"struct IRDispatchRaysArgument;\n"
"using RaygenFn = void(constant top_level_global_ab*, constant top_level_local_ab*,\n"
"                      constant res_desc_heap_ab*, constant smp_desc_heap_ab*,\n"
"                      constant IRDispatchRaysArgument*, uint3);\n"
"struct IRDispatchRaysArgument {\n"
"  IRDispatchRaysDescriptor DispatchRaysDesc;\n"
"  ulong GRS, ResDescHeap, SmpDescHeap;\n"
"  visible_function_table<RaygenFn> VisibleFunctionTable;\n"
"  raytracing::intersection_function_table<> IntersectionFunctionTable;\n"
"  ulong IntersectionFunctionTables;\n"
"};\n"
"kernel void RaygenIndirection(constant IRDispatchRaysArgument &arg [[buffer(3)]],\n"
"                              uint3 tid [[thread_position_in_grid]],\n"
"                              uint3 gsz [[threads_per_grid]]) {\n"
"  if (tid.y >= arg.DispatchRaysDesc.Height || tid.z >= arg.DispatchRaysDesc.Depth) return;\n"
"  constant IRShaderIdentifier *id = (constant IRShaderIdentifier *)arg.DispatchRaysDesc.RayGenerationShaderRecord.StartAddress;\n"
"  if (!id || id->shaderHandle == 0ul) return;\n"
"  constant top_level_local_ab *local_ab = (constant top_level_local_ab *)id;\n"
"  for (uint x = tid.x; x < arg.DispatchRaysDesc.Width; x += gsz.x) {\n"
"    arg.VisibleFunctionTable[id->shaderHandle](\n"
"        (constant top_level_global_ab *)arg.GRS, local_ab,\n"
"        (constant res_desc_heap_ab *)arg.ResDescHeap, (constant smp_desc_heap_ab *)arg.SmpDescHeap,\n"
"        &arg, uint3(x, tid.y, tid.z));\n"
"  }\n"
"}\n"
"struct EiRaysParams {\n"
"  ulong src, count, act_out, arg_out, root_src, root_out, res_heap, smp_heap, vft_id, ift_id;\n"
"  uint stride, max, act_off, root_size, npatch, tg_x, pred_op, pad;\n"
"  uint patch[48];\n"
"  ulong pred_va;\n"
"};\n"
"kernel void ei_prepare_rays(device const EiRaysParams &p [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
"  if (i >= p.max) return;\n"
"  uint n = p.count ? min(*(device const uint *)p.count, p.max) : p.max;\n"
"  if (p.pred_va != 0ul) {\n"
"    ulong pv = *(device const ulong *)p.pred_va;\n"
"    bool skip = (p.pred_op == 0u) ? (pv == 0ul) : (pv != 0ul);\n"
"    if (skip) n = 0u;\n"
"  }\n"
"  device const uchar *cmd = (device const uchar *)p.src + (ulong)i * p.stride;\n"
"  device uint *act = (device uint *)(p.act_out + (ulong)i * 16);\n"
"  device uchar *arg = (device uchar *)(p.arg_out + (ulong)i * 160);\n"
"  if (i >= n) { act[0] = act[1] = act[2] = 0u; return; }\n"
"  device const uint *src_d = (device const uint *)(cmd + p.act_off);\n"
"  device uint *dst_d = (device uint *)arg;\n"
"  for (uint k = 0; k < 26u; k++) dst_d[k] = src_d[k];\n"
"  uint W = src_d[22], H = src_d[23], D = src_d[24];\n"
"  bool ok = (W > 0u && H > 0u && D > 0u && W <= (1u << 30) && H <= (1u << 30) && D <= (1u << 30));\n"
"  if (ok) {\n"
"    ulong wh = (ulong)W * (ulong)H;\n"
"    if (wh > (1ul << 30) || wh * (ulong)D > (1ul << 30)) ok = false;\n"
"  }\n"
"  if (!ok) { act[0] = act[1] = act[2] = 0u; return; }\n"
"  act[0] = min((W + p.tg_x - 1u) / p.tg_x, 65535u);\n"
"  act[1] = H;\n"
"  act[2] = D;\n"
"  ulong grs = p.root_src;\n"
"  if (p.root_size && p.npatch) {\n"
"    device uint *r32 = (device uint *)(p.root_out + (ulong)i * p.root_size);\n"
"    device const uint *t32 = (device const uint *)p.root_src;\n"
"    for (uint k = 0; k < (p.root_size >> 2); k++) r32[k] = t32[k];\n"
"    device uchar *r = (device uchar *)r32;\n"
"    for (uint q = 0; q < p.npatch; q++)\n"
"      for (uint k = 0; k < p.patch[q * 3 + 2]; k++) r[p.patch[q * 3 + 1] + k] = cmd[p.patch[q * 3] + k];\n"
"    grs = p.root_out + (ulong)i * p.root_size;\n"
"  }\n"
"  device ulong *tail = (device ulong *)(arg + 104);\n"
"  tail[0] = grs;\n"
"  tail[1] = p.res_heap;\n"
"  tail[2] = p.smp_heap;\n"
"  tail[3] = p.vft_id;\n"
"  tail[4] = p.ift_id;\n"
"  tail[5] = 0ul;\n"
"}\n"
"struct PredDirectRays { ulong pred_va, act_out; uint pred_op, gx, gy, gz; };\n"
"kernel void direct_pred_rays(device const PredDirectRays &p [[buffer(0)]]) {\n"
"  ulong pv = *(device const ulong *)p.pred_va;\n"
"  bool skip = (p.pred_op == 0u) ? (pv == 0ul) : (pv != 0ul);\n"
"  device uint *act = (device uint *)p.act_out;\n"
"  act[0] = skip ? 0u : p.gx;\n"
"  act[1] = skip ? 0u : p.gy;\n"
"  act[2] = skip ? 0u : p.gz;\n"
"}\n";

void ensure_dxr_kernels(Device *d, DxrDeviceState &st) {
  std::lock_guard<std::mutex> g(st.lock);
  if (st.ei_prepare_rays && st.direct_pred_rays && st.custom_raygen_ind) return;
  NSError *err = nil;
  id<MTLLibrary> lib = [d->mtl newLibraryWithSource:kDxrIndirectSource options:nil error:&err];
  if (!lib) { BERR("DXR helper library failed: %s", err ? err.localizedDescription.UTF8String : "?"); return; }
  st.custom_raygen_ind = [lib newFunctionWithName:@"RaygenIndirection"];
  auto make_pso = [&](NSString *name) -> id<MTLComputePipelineState> {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) return nil;
    NSError *e = nil;
    return [d->mtl newComputePipelineStateWithFunction:fn error:&e];
  };
  st.ei_prepare_rays = make_pso(@"ei_prepare_rays");
  st.direct_pred_rays = make_pso(@"direct_pred_rays");
}

DxrSynthSet get_synth_set(Device *d, DxrDeviceState &st, uint32_t max_attr, uint32_t pipeline_flags) {
  ensure_dxr_kernels(d, st);
  const uint32_t eff_attr = std::max<uint32_t>(8u, max_attr);
  const uint64_t key = ((uint64_t)eff_attr << 32) | pipeline_flags;
  {
    std::lock_guard<std::mutex> g(st.lock);
    auto it = st.synth_cache.find(key);
    if (it != st.synth_cache.end()) return it->second;
  }
  DxrMsc &m = dxr_msc();
  IRCompiler *c = m.IRCompilerCreate();
  m.IRCompilerSetValidationFlags(c, IRCompilerValidationFlagNone);
  m.IRCompilerSetMinimumGPUFamily(c, IRGPUFamilyApple7);
  m.IRCompilerSetMinimumDeploymentTarget(c, IROperatingSystem_macOS, "15.0.0");
  IRRayTracingPipelineConfiguration *cfg = m.IRRayTracingPipelineConfigurationCreate();
  m.IRRayTracingPipelineConfigurationSetMaxAttributeSizeInBytes(cfg, eff_attr);
  m.IRRayTracingPipelineConfigurationSetPipelineFlags(cfg, (IRRaytracingPipelineFlags)pipeline_flags);
  m.IRRayTracingPipelineConfigurationSetIntrinsicMasks(cfg, IRIntrinsicMaskClosestHitAll, IRIntrinsicMaskMissShaderAll,
                                                       IRIntrinsicMaskAnyHitShaderAll, IRIntrinsicMaskCallableShaderAll);
  m.IRRayTracingPipelineConfigurationSetMaxRecursiveDepth(cfg, IRRayTracingUnlimitedRecursionDepth);
  m.IRRayTracingPipelineConfigurationSetRayGenerationCompilationMode(cfg, IRRayGenerationCompilationVisibleFunction);
  m.IRRayTracingPipelineConfigurationSetIntersectionFunctionCompilationMode(
      cfg, IRIntersectionFunctionCompilationVisibleFunction);
  m.IRCompilerSetRayTracingPipelineConfiguration(c, cfg);

  DxrSynthSet out;
  out.ind_fn = st.custom_raygen_ind;
  IRMetalLibBinary *ml = nullptr;

  m.IRCompilerSetHitgroupType(c, IRHitGroupTypeTriangles);
  ml = m.IRMetalLibBinaryCreate();
  if (m.IRMetalLibSynthesizeIndirectIntersectionFunction(c, ml)) {
    id<MTLLibrary> l = metallib_to_mtl(d->mtl, ml);
    if (l) out.tri_fn = [l newFunctionWithName:@"irconverter.wrapper.intersection.function.triangle"];
  }
  m.IRMetalLibBinaryDestroy(ml);

  m.IRCompilerSetHitgroupType(c, IRHitGroupTypeProceduralPrimitive);
  ml = m.IRMetalLibBinaryCreate();
  if (m.IRMetalLibSynthesizeIndirectIntersectionFunction(c, ml)) {
    id<MTLLibrary> l = metallib_to_mtl(d->mtl, ml);
    if (l) out.proc_fn = [l newFunctionWithName:@"irconverter.wrapper.intersection.function.procedural"];
  }
  m.IRMetalLibBinaryDestroy(ml);

  m.IRRayTracingPipelineConfigurationDestroy(cfg);
  m.IRCompilerDestroy(c);

  std::lock_guard<std::mutex> g(st.lock);
  st.synth_cache[key] = out;
  return out;
}

id<MTLFunction> compile_dxr_function(Device *d, DxrDeviceState &st, uint32_t kind_tag, IRHitGroupType hg_type,
                                     const uint8_t *dxil_a, size_t sz_a, const char *ep_a, const uint8_t *dxil_b,
                                     size_t sz_b, const char *ep_b, bool combine_mode, RootSignature *grs,
                                     RootSignature *lrs, uint32_t max_attr, uint32_t pipeline_flags,
                                     bool *out_uses_a64_empty_grs = nullptr) {
  std::vector<uint8_t> a64_a, a64_b;
  bool a64_need_lock = false;
  if (emulate_atomic64(d)) {
    const bool same_in = combine_mode && dxil_a && dxil_b && dxil_a == dxil_b && sz_a == sz_b;
    if (dxil_a && sz_a && dxil_needs_a64_full(dxil_a, sz_a)) {
      int rep = 0;
      bool nl = false;
      std::string aerr;
      if (dxil_emulate_i64_atomics_full(dxil_a, sz_a, &a64_a, &rep, &nl, aerr)) {
        if (rep > 0 && !a64_a.empty()) {
          std::vector<uint8_t> relinked;
          if (link_dxil_libraries({{a64_a.data(), a64_a.size()}}, ep_a, relinked) && !relinked.empty()) {
            a64_a.swap(relinked);
          }
          dxil_a = a64_a.data();
          sz_a = a64_a.size();
          if (nl) a64_need_lock = true;
          if (same_in) {
            dxil_b = dxil_a;
            sz_b = sz_a;
          }
        }
      } else {
        BERR("DXR atomic64 full failed: %s", aerr.c_str());
      }
    }
    if (!same_in && dxil_b && sz_b && dxil_needs_a64_full(dxil_b, sz_b)) {
      int rep = 0;
      bool nl = false;
      std::string aerr;
      if (dxil_emulate_i64_atomics_full(dxil_b, sz_b, &a64_b, &rep, &nl, aerr) && rep > 0 && !a64_b.empty()) {
        dxil_b = a64_b.data();
        sz_b = a64_b.size();
        if (nl) a64_need_lock = true;
      }
    }
  }
  const bool use_a64_empty = a64_need_lock && !grs;
  if (out_uses_a64_empty_grs && use_a64_empty) *out_uses_a64_empty_grs = true;
  const uint32_t eff_attr = std::max<uint32_t>(8u, max_attr);
  uint64_t key = 14695981039346656037ull;
  key = fnv1a_u64(key, kind_tag);
  key = fnv1a_u64(key, (uint64_t)hg_type);
  key = fnv1a_u64(key, (combine_mode ? 1ull : 0ull) | (use_a64_empty ? 2ull : 0ull));
  key = fnv1a_u64(key, eff_attr);
  key = fnv1a_u64(key, pipeline_flags);
  key = fnv1a_u64(key, rootsig_get_content_key(grs));
  key = fnv1a_u64(key, rootsig_get_content_key(lrs));
  if (dxil_a && sz_a) key = fnv1a_bytes(key, dxil_a, sz_a);
  key = fnv1a_str(key, ep_a);
  if (dxil_b && sz_b) key = fnv1a_bytes(key, dxil_b, sz_b);
  key = fnv1a_str(key, ep_b);

  {
    std::lock_guard<std::mutex> g(st.lock);
    auto it = st.fn_cache.find(key);
    if (it != st.fn_cache.end()) return it->second;
  }

  DxrMsc &m = dxr_msc();
  IRCompiler *c = m.IRCompilerCreate();
  m.IRCompilerSetValidationFlags(c, IRCompilerValidationFlagNone);
  m.IRCompilerIgnoreDebugInformation(c, true);
  m.IRCompilerSetMinimumGPUFamily(c, IRGPUFamilyApple7);
  m.IRCompilerSetMinimumDeploymentTarget(c, IROperatingSystem_macOS, "15.0.0");
  m.IRCompilerSetCompatibilityFlags(
      c, (IRCompatibilityFlags)(IRCompatibilityFlagBoundsCheck | IRCompatibilityFlagTextureMinLODClamp |
                                IRCompatibilityFlagSamplerLODBias | IRCompatibilityFlagForceTextureArray |
                                IRCompatibilityFlagSampleNanToZero));
  IRRootSignature *g_ir = grs ? rootsig_get_ir(grs) : (use_a64_empty ? get_a64_empty_rs(st) : get_empty_rs(st));
  m.IRCompilerSetGlobalRootSignature(c, g_ir);
  if (lrs && rootsig_get_ir(lrs)) m.IRCompilerSetLocalRootSignature(c, rootsig_get_ir(lrs));

  IRRayTracingPipelineConfiguration *cfg = m.IRRayTracingPipelineConfigurationCreate();
  m.IRRayTracingPipelineConfigurationSetMaxAttributeSizeInBytes(cfg, eff_attr);
  m.IRRayTracingPipelineConfigurationSetPipelineFlags(cfg, (IRRaytracingPipelineFlags)pipeline_flags);
  m.IRRayTracingPipelineConfigurationSetIntrinsicMasks(cfg, IRIntrinsicMaskClosestHitAll, IRIntrinsicMaskMissShaderAll,
                                                       IRIntrinsicMaskAnyHitShaderAll, IRIntrinsicMaskCallableShaderAll);
  m.IRRayTracingPipelineConfigurationSetMaxRecursiveDepth(cfg, IRRayTracingUnlimitedRecursionDepth);
  m.IRRayTracingPipelineConfigurationSetRayGenerationCompilationMode(cfg, IRRayGenerationCompilationVisibleFunction);
  m.IRRayTracingPipelineConfigurationSetIntersectionFunctionCompilationMode(
      cfg, IRIntersectionFunctionCompilationVisibleFunction);
  m.IRCompilerSetRayTracingPipelineConfiguration(c, cfg);
  m.IRCompilerSetHitgroupType(c, hg_type);

  char uname[64] = {};
  if (!combine_mode) {
    snprintf(uname, sizeof(uname), "dxr_fn_%llu", (unsigned long long)st.next_fn_uid.fetch_add(1ull));
    m.IRCompilerSetEntryPointName(c, uname);
  }

  const bool same_buf = combine_mode && dxil_a && dxil_b && dxil_a == dxil_b && sz_a == sz_b;
  std::vector<uint8_t> patched_a;
  if (combine_mode && dxil_a && sz_a) {
    int rep = 0;
    std::string rerr;
    if (dxil_patch_dxr_reporthit(dxil_a, sz_a, &patched_a, &rep, rerr) && rep > 0 && !patched_a.empty()) {
      dxil_a = patched_a.data();
      sz_a = patched_a.size();
      if (same_buf) {
        dxil_b = patched_a.data();
        sz_b = patched_a.size();
      }
    }
  }
  IRObject *obj_a = dxil_a && sz_a ? m.IRObjectCreateFromDXIL(dxil_a, sz_a, IRBytecodeOwnershipNone) : nullptr;
  IRObject *obj_b = same_buf ? obj_a : (dxil_b && sz_b ? m.IRObjectCreateFromDXIL(dxil_b, sz_b, IRBytecodeOwnershipNone) : nullptr);
  IRError *err = nullptr;
  IRObject *out = nullptr;
  if (combine_mode) {
    out = m.IRCompilerAllocCombineCompileAndLink(c, ep_a, obj_a, ep_b, obj_b, &err);
  } else {
    out = m.IRCompilerAllocCompileAndLink(c, ep_a, obj_a, &err);
  }
  if (obj_b && !same_buf) m.IRObjectDestroy(obj_b);
  if (obj_a) m.IRObjectDestroy(obj_a);

  id<MTLFunction> fn = nil;
  if (!out) {
    BERR("DXR compile failed for %s/%s (err=%u)", ep_a ? ep_a : "-", ep_b ? ep_b : "-",
         err ? (unsigned)m.IRErrorGetCode(err) : 0u);
    if (err) m.IRErrorDestroy(err);
  } else {
    IRShaderStage stage = m.IRObjectGetMetalIRShaderStage(out);
    IRMetalLibBinary *ml = m.IRMetalLibBinaryCreate();
    if (m.IRObjectGetMetalLibBinary(out, stage, ml)) {
      id<MTLLibrary> mlib = metallib_to_mtl(d->mtl, ml);
      if (mlib) {
        if (uname[0]) fn = [mlib newFunctionWithName:@(uname)];
        if (!fn && mlib.functionNames.count > 0) fn = [mlib newFunctionWithName:mlib.functionNames[0]];
      }
    }
    m.IRMetalLibBinaryDestroy(ml);
    m.IRObjectDestroy(out);
  }

  m.IRRayTracingPipelineConfigurationDestroy(cfg);
  m.IRCompilerDestroy(c);

  if (fn) {
    std::lock_guard<std::mutex> g(st.lock);
    st.fn_cache[key] = fn;
  }
  return fn;
}

}

struct RtStateObject {
  Device *device = nullptr;
  bool is_collection = false;
  bool uses_a64_empty_grs = false;
  id<MTLComputePipelineState> pso = nil;
  id<MTLVisibleFunctionTable> vft = nil;
  id<MTLIntersectionFunctionTable> ift = nil;
  uint32_t max_tg = 32;
  std::vector<std::shared_ptr<RtCompiledExport>> exports;
  std::vector<d3dmtl_handle> owned_export_handles;

  ~RtStateObject() {
    if (device) {
      if (vft) device->remove(vft);
      if (ift) device->remove(ift);
      if (!owned_export_handles.empty()) {
        auto &st = dxr_dev_state(device);
        std::lock_guard<std::mutex> g(st.lock);
        for (d3dmtl_handle h : owned_export_handles) st.live_exports.erase(h);
      }
    }
  }
};

void dxr_device_cleanup(Device *d) {
  std::lock_guard<std::mutex> g(g_dxr_dev_lock);
  g_dxr_devs.erase(d);
}

uint32_t rt_pso_create(d3dmtl_rt_pso_create *a) {
  if (!a) return D3DMTL_E_INVALIDARG;
  Device *d = dev(a->device);
  if (!d || !dxr_msc().ok) return D3DMTL_E_FAIL;
  DxrDeviceState &st = dxr_dev_state(d);

  const auto *libs = a->libs ? reinterpret_cast<const d3dmtl_rt_lib_in *>((uintptr_t)a->libs) : nullptr;
  const auto *hidxs = a->helper_indices ? reinterpret_cast<const uint32_t *>((uintptr_t)a->helper_indices) : nullptr;
  const auto *eins = a->exports ? reinterpret_cast<const d3dmtl_rt_export_in *>((uintptr_t)a->exports) : nullptr;
  auto *eouts = a->out_exports ? reinterpret_cast<d3dmtl_rt_export_out *>((uintptr_t)a->out_exports) : nullptr;

  auto obj = std::make_unique<RtStateObject>();
  obj->device = d;
  obj->is_collection = a->is_collection != 0;

  std::unordered_map<uint64_t, std::vector<uint8_t>> linked_cache;
  auto get_dxil = [&](uint32_t base_lib, uint32_t h_off, uint32_t h_cnt, bool force_link, const char *ep_filter,
                      const uint8_t **out_ptr, size_t *out_sz) -> bool {
    if (base_lib >= a->num_libs || !libs) return false;
    if (h_cnt == 0 && !force_link) {
      *out_ptr = reinterpret_cast<const uint8_t *>((uintptr_t)libs[base_lib].dxil_ptr);
      *out_sz = (size_t)libs[base_lib].dxil_size;
      return *out_ptr && *out_sz;
    }
    uint64_t lkey = fnv1a_u64(14695981039346656037ull, base_lib);
    if (ep_filter) lkey = fnv1a_str(lkey, ep_filter);
    std::vector<std::pair<const uint8_t *, size_t>> to_link;
    to_link.push_back(
        {reinterpret_cast<const uint8_t *>((uintptr_t)libs[base_lib].dxil_ptr), (size_t)libs[base_lib].dxil_size});
    for (uint32_t k = 0; k < h_cnt; k++) {
      uint32_t hi = hidxs[h_off + k];
      if (hi >= a->num_libs) return false;
      lkey = fnv1a_u64(lkey, hi);
      to_link.push_back(
          {reinterpret_cast<const uint8_t *>((uintptr_t)libs[hi].dxil_ptr), (size_t)libs[hi].dxil_size});
    }
    auto &buf = linked_cache[lkey];
    if (buf.empty()) {
      if (!link_dxil_libraries(to_link, ep_filter, buf)) return false;
    }
    *out_ptr = buf.data();
    *out_sz = buf.size();
    return true;
  };

  for (uint32_t i = 0; i < a->num_exports; i++) {
    const d3dmtl_rt_export_in &ei = eins[i];
    if (ei.reused) {
      std::shared_ptr<RtCompiledExport> ce;
      {
        std::lock_guard<std::mutex> g(st.lock);
        auto it = st.live_exports.find(ei.reused_export);
        if (it != st.live_exports.end()) ce = it->second;
      }
      if (!ce) return D3DMTL_E_INVALIDARG;
      obj->exports.push_back(ce);
      if (eouts) {
        memcpy(eouts[i].identifier, ce->identifier, 32);
        eouts[i].compiled_export = ei.reused_export;
      }
      continue;
    }

    auto *grs = ei.global_rs ? reinterpret_cast<RootSignature *>((uintptr_t)ei.global_rs) : nullptr;
    auto *lrs = ei.local_rs ? reinterpret_cast<RootSignature *>((uintptr_t)ei.local_rs) : nullptr;
    auto ce = std::make_shared<RtCompiledExport>();
    ce->local_samplers_va = lrs ? rootsig_get_static_va(lrs) : 0;

    const bool force_link = ei.pad0 != 0;
    if (ei.kind == D3DMTL_RT_EXPORT_RAYGEN || ei.kind == D3DMTL_RT_EXPORT_MISS ||
        ei.kind == D3DMTL_RT_EXPORT_CALLABLE) {
      const uint8_t *dp = nullptr;
      size_t dsz = 0;
      const char *ep = reinterpret_cast<const char *>((uintptr_t)ei.ep_name);
      if (!ep || !get_dxil(ei.lib_idx, ei.helper_lib_offset, ei.helper_lib_count, force_link, ep, &dp, &dsz))
        return D3DMTL_E_INVALIDARG;
      ce->main_fn = compile_dxr_function(d, st, ei.kind, IRHitGroupTypeTriangles, dp, dsz, ep, nullptr, 0, nullptr,
                                         false, grs, lrs, a->max_attr_bytes, a->pipeline_flags,
                                         &obj->uses_a64_empty_grs);
      if (!ce->main_fn) return D3DMTL_E_INVALIDARG;
      ce->main_slot = st.next_vft_slot.fetch_add(1u);
    } else if (ei.kind == D3DMTL_RT_EXPORT_TRI_HITGROUP || ei.kind == D3DMTL_RT_EXPORT_PROC_HITGROUP) {
      IRHitGroupType hgt =
          (ei.kind == D3DMTL_RT_EXPORT_PROC_HITGROUP) ? IRHitGroupTypeProceduralPrimitive : IRHitGroupTypeTriangles;
      const char *ch_ep = ei.ep_name ? reinterpret_cast<const char *>((uintptr_t)ei.ep_name) : nullptr;
      const char *ah_ep = ei.ah_name ? reinterpret_cast<const char *>((uintptr_t)ei.ah_name) : nullptr;
      const char *is_ep = ei.is_name ? reinterpret_cast<const char *>((uintptr_t)ei.is_name) : nullptr;

      if (ch_ep) {
        const uint8_t *dp = nullptr;
        size_t dsz = 0;
        if (!get_dxil(ei.lib_idx, ei.helper_lib_offset, ei.helper_lib_count, force_link, ch_ep, &dp, &dsz))
          return D3DMTL_E_INVALIDARG;
        ce->main_fn = compile_dxr_function(d, st, 10u + ei.kind, hgt, dp, dsz, ch_ep, nullptr, 0, nullptr, false, grs,
                                           lrs, a->max_attr_bytes, a->pipeline_flags);
        if (!ce->main_fn) return D3DMTL_E_INVALIDARG;
        ce->main_slot = st.next_vft_slot.fetch_add(1u);
      }

      if (ei.kind == D3DMTL_RT_EXPORT_TRI_HITGROUP && ah_ep) {
        const uint8_t *dp = nullptr;
        size_t dsz = 0;
        if (!get_dxil(ei.ah_lib_idx, ei.helper_lib_offset, ei.helper_lib_count, force_link, ah_ep, &dp, &dsz))
          return D3DMTL_E_INVALIDARG;
        ce->isect_fn = compile_dxr_function(d, st, 20u, IRHitGroupTypeTriangles, dp, dsz, ah_ep, nullptr, 0, nullptr,
                                            false, grs, lrs, a->max_attr_bytes, a->pipeline_flags);
        if (!ce->isect_fn) return D3DMTL_E_INVALIDARG;
        ce->isect_slot = st.next_vft_slot.fetch_add(1u);
      } else if (ei.kind == D3DMTL_RT_EXPORT_PROC_HITGROUP && is_ep) {
        const uint8_t *is_dp = nullptr;
        size_t is_sz = 0;
        const uint8_t *ah_dp = nullptr;
        size_t ah_sz = 0;
        if (ah_ep && (force_link || ei.helper_lib_count > 0 || ei.is_lib_idx != ei.ah_lib_idx)) {
          std::string both_ep = std::string(is_ep) + ";" + std::string(ah_ep);
          uint64_t lkey = fnv1a_u64(14695981039346656037ull, ei.is_lib_idx);
          lkey = fnv1a_u64(lkey, ei.ah_lib_idx);
          lkey = fnv1a_str(lkey, both_ep.c_str());
          std::vector<std::pair<const uint8_t *, size_t>> to_link;
          if (ei.is_lib_idx >= a->num_libs || ei.ah_lib_idx >= a->num_libs || !libs) return D3DMTL_E_INVALIDARG;
          to_link.push_back({reinterpret_cast<const uint8_t *>((uintptr_t)libs[ei.is_lib_idx].dxil_ptr),
                             (size_t)libs[ei.is_lib_idx].dxil_size});
          if (ei.ah_lib_idx != ei.is_lib_idx) {
            to_link.push_back({reinterpret_cast<const uint8_t *>((uintptr_t)libs[ei.ah_lib_idx].dxil_ptr),
                               (size_t)libs[ei.ah_lib_idx].dxil_size});
          }
          for (uint32_t k = 0; k < ei.helper_lib_count; k++) {
            uint32_t hi = hidxs[ei.helper_lib_offset + k];
            if (hi >= a->num_libs) return D3DMTL_E_INVALIDARG;
            if (hi == ei.is_lib_idx || hi == ei.ah_lib_idx) continue;
            lkey = fnv1a_u64(lkey, hi);
            to_link.push_back({reinterpret_cast<const uint8_t *>((uintptr_t)libs[hi].dxil_ptr),
                               (size_t)libs[hi].dxil_size});
          }
          auto &buf = linked_cache[lkey];
          if (buf.empty()) {
            if (!link_dxil_libraries(to_link, both_ep.c_str(), buf)) return D3DMTL_E_INVALIDARG;
          }
          is_dp = ah_dp = buf.data();
          is_sz = ah_sz = buf.size();
        } else {
          if (!get_dxil(ei.is_lib_idx, ei.helper_lib_offset, ei.helper_lib_count, force_link, is_ep, &is_dp, &is_sz))
            return D3DMTL_E_INVALIDARG;
          if (ah_ep) {
            if (!get_dxil(ei.ah_lib_idx, ei.helper_lib_offset, ei.helper_lib_count, force_link, ah_ep, &ah_dp, &ah_sz))
              return D3DMTL_E_INVALIDARG;
          }
        }
        ce->isect_fn = compile_dxr_function(d, st, 21u, IRHitGroupTypeProceduralPrimitive, is_dp, is_sz, is_ep, ah_dp,
                                            ah_sz, ah_ep, true, grs, lrs, a->max_attr_bytes, a->pipeline_flags);
        if (!ce->isect_fn) return D3DMTL_E_INVALIDARG;
        ce->isect_slot = st.next_vft_slot.fetch_add(1u);
      }
    } else {
      return D3DMTL_E_INVALIDARG;
    }

    IRShaderIdentifier id{};
    id.shaderHandle = ce->main_slot;
    id.intersectionShaderHandle = ce->isect_slot;
    id.localRootSignatureSamplersBuffer = ce->local_samplers_va;
    id.pad0 = 0;
    memcpy(ce->identifier, &id, 32);

    d3dmtl_handle exp_h = (d3dmtl_handle)(uintptr_t)ce.get();
    {
      std::lock_guard<std::mutex> g(st.lock);
      st.live_exports[exp_h] = ce;
    }
    obj->owned_export_handles.push_back(exp_h);
    obj->exports.push_back(ce);
    if (eouts) {
      memcpy(eouts[i].identifier, ce->identifier, 32);
      eouts[i].compiled_export = exp_h;
    }
  }

  if (!obj->is_collection) {
    DxrSynthSet synth = get_synth_set(d, st, a->max_attr_bytes, a->pipeline_flags);
    if (!synth.ind_fn || !synth.tri_fn || !synth.proc_fn) return D3DMTL_E_FAIL;

    NSMutableArray<id<MTLFunction>> *linked = [NSMutableArray array];
    std::unordered_set<const void *> seen_fn;
    auto push_fn = [&](id<MTLFunction> f) {
      if (!f) return;
      const void *p = (__bridge const void *)f;
      if (seen_fn.insert(p).second) [linked addObject:f];
    };
    push_fn(synth.tri_fn);
    push_fn(synth.proc_fn);
    uint32_t max_slot = 0;
    for (const auto &ce : obj->exports) {
      push_fn(ce->main_fn);
      push_fn(ce->isect_fn);
      max_slot = std::max({max_slot, ce->main_slot, ce->isect_slot});
    }

    MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
    lf.functions = linked;
    MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
    cpd.computeFunction = synth.ind_fn;
    cpd.linkedFunctions = lf;
    cpd.maxCallStackDepth = std::max<NSUInteger>(12, (NSUInteger)a->max_recursion_depth + 8);
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [d->mtl newComputePipelineStateWithDescriptor:cpd
                                                                            options:0
                                                                         reflection:nil
                                                                              error:&err];
    if (!pso) {
      BERR("DXR pipeline link failed: %s", err ? err.localizedDescription.UTF8String : "?");
      return D3DMTL_E_FAIL;
    }
    obj->pso = pso;
    obj->max_tg = std::max<uint32_t>(32u, (uint32_t)pso.maxTotalThreadsPerThreadgroup);

    MTLVisibleFunctionTableDescriptor *vftd = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
    vftd.functionCount = (NSUInteger)max_slot + 1;
    id<MTLVisibleFunctionTable> vft = [pso newVisibleFunctionTableWithDescriptor:vftd];
    for (const auto &ce : obj->exports) {
      if (ce->main_fn && ce->main_slot)
        [vft setFunction:[pso functionHandleWithFunction:ce->main_fn] atIndex:ce->main_slot];
      if (ce->isect_fn && ce->isect_slot)
        [vft setFunction:[pso functionHandleWithFunction:ce->isect_fn] atIndex:ce->isect_slot];
    }

    MTLIntersectionFunctionTableDescriptor *iftd =
        [MTLIntersectionFunctionTableDescriptor intersectionFunctionTableDescriptor];
    iftd.functionCount = 2;
    id<MTLIntersectionFunctionTable> ift = [pso newIntersectionFunctionTableWithDescriptor:iftd];
    [ift setFunction:[pso functionHandleWithFunction:synth.tri_fn] atIndex:0];
    [ift setFunction:[pso functionHandleWithFunction:synth.proc_fn] atIndex:1];

    d->add(vft);
    d->add(ift);
    obj->vft = vft;
    obj->ift = ift;
  }

  a->rt_pso = (d3dmtl_handle)(uintptr_t)obj.release();
  return D3DMTL_OK;
}

uint32_t rt_pso_destroy(const d3dmtl_rt_pso_destroy *a) {
  if (!a || !a->rt_pso) return D3DMTL_OK;
  auto *obj = reinterpret_cast<RtStateObject *>((uintptr_t)a->rt_pso);
  delete obj;
  return D3DMTL_OK;
}

void dxr_dispatch_rays(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc, RtStateObject *rt_pso,
                       const d3dmtl_cmd_dispatch_rays *c, uint64_t grs_va, uint64_t res_heap, uint64_t smp_heap,
                       uint64_t pred_va, uint32_t pred_op, DxrAllocFn alloc_fn, void *alloc_ctx) {
  if (!rt_pso || !rt_pso->pso || !c) return;
  if (!c->width || !c->height || !c->depth) return;
  const __uint128_t total = (__uint128_t)c->width * (__uint128_t)c->height * (__uint128_t)c->depth;
  if (total > (1ull << 30)) return;

  d->commit_residency();

  if (!grs_va) {
    void *z = nullptr;
    grs_va = alloc_fn(alloc_ctx, 16, 16, &z);
    memset(z, 0, 16);
    if (rt_pso->uses_a64_empty_grs) {
      const uint64_t lva = atomic64_lock_buffer_va(d);
      memcpy(z, &lva, 8);
    }
  }

  IRDispatchRaysArgument *arg = nullptr;
  uint64_t arg_va = alloc_fn(alloc_ctx, sizeof(IRDispatchRaysArgument), 16, (void **)&arg);
  memset(arg, 0, sizeof(*arg));
  arg->DispatchRaysDesc.RayGenerationShaderRecord = {c->rg_addr, c->rg_size};
  arg->DispatchRaysDesc.MissShaderTable = {c->ms_addr, c->ms_size, c->ms_stride};
  arg->DispatchRaysDesc.HitGroupTable = {c->hg_addr, c->hg_size, c->hg_stride};
  arg->DispatchRaysDesc.CallableShaderTable = {c->cb_addr, c->cb_size, c->cb_stride};
  arg->DispatchRaysDesc.Width = c->width;
  arg->DispatchRaysDesc.Height = c->height;
  arg->DispatchRaysDesc.Depth = c->depth;
  arg->GRS = grs_va;
  arg->ResDescHeap = res_heap;
  arg->SmpDescHeap = smp_heap;
  arg->VisibleFunctionTable = rt_pso->vft.gpuResourceID;
  arg->IntersectionFunctionTable = rt_pso->ift.gpuResourceID;
  arg->IntersectionFunctionTables = 0;

  uint32_t tg_x = 32u;
  if (c->height == 1u && c->depth == 1u && c->width >= 256u) {
    tg_x = std::min<uint32_t>(256u, (rt_pso->max_tg / 32u) * 32u);
    if (tg_x < 32u) tg_x = 32u;
  }
  const uint32_t gx = std::min<uint32_t>((c->width + tg_x - 1u) / tg_x, 65535u);
  const uint32_t gy = c->height;
  const uint32_t gz = c->depth;

  if (pred_va) {
    DxrDeviceState &st = dxr_dev_state(d);
    ensure_dxr_kernels(d, st);
    if (st.direct_pred_rays) {
      struct PredDirectRays {
        uint64_t pred_va, act_out;
        uint32_t pred_op, gx, gy, gz;
      };
      uint64_t act_va = alloc_fn(alloc_ctx, 16, 16, nullptr);
      PredDirectRays *pp = nullptr;
      uint64_t p_va = alloc_fn(alloc_ctx, sizeof(PredDirectRays), 16, (void **)&pp);
      pp->pred_va = pred_va;
      pp->act_out = act_va;
      pp->pred_op = pred_op;
      pp->gx = gx;
      pp->gy = gy;
      pp->gz = gz;
      [enc setComputePipelineState:st.direct_pred_rays];
      [q->aux_args setAddress:p_va atIndex:0];
      [enc setArgumentTable:q->aux_args];
      [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
      [enc barrierAfterEncoderStages:MTLStageDispatch
                 beforeEncoderStages:MTLStageDispatch
                   visibilityOptions:MTL4VisibilityOptionDevice];
      [enc setComputePipelineState:rt_pso->pso];
      [q->args setAddress:arg_va atIndex:kDxrDispatchArgsBindPoint];
      [enc setArgumentTable:q->args];
      [enc dispatchThreadgroupsWithIndirectBuffer:act_va threadsPerThreadgroup:MTLSizeMake(tg_x, 1, 1)];
      return;
    }
  }

  [enc setComputePipelineState:rt_pso->pso];
  [q->args setAddress:arg_va atIndex:kDxrDispatchArgsBindPoint];
  [enc setArgumentTable:q->args];
  [enc dispatchThreadgroups:MTLSizeMake(gx, gy, gz) threadsPerThreadgroup:MTLSizeMake(tg_x, 1, 1)];
}

void dxr_execute_indirect_rays(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc, RtStateObject *rt_pso,
                               const d3dmtl_cmd_execute_indirect *c, uint64_t grs_va, uint32_t grs_size,
                               uint64_t res_heap, uint64_t smp_heap, uint64_t pred_va, uint32_t pred_op,
                               DxrAllocFn alloc_fn, void *alloc_ctx) {
  if (!rt_pso || !rt_pso->pso || !c || !c->max_count || !c->args_va) return;
  DxrDeviceState &st = dxr_dev_state(d);
  ensure_dxr_kernels(d, st);
  if (!st.ei_prepare_rays) return;

  d->commit_residency();

  if (!grs_va) {
    void *z = nullptr;
    grs_va = alloc_fn(alloc_ctx, 16, 16, &z);
    memset(z, 0, 16);
    if (rt_pso->uses_a64_empty_grs) {
      const uint64_t lva = atomic64_lock_buffer_va(d);
      memcpy(z, &lva, 8);
    }
    grs_size = 16;
  }

  uint32_t tg_x = std::min<uint32_t>(256u, (rt_pso->max_tg / 32u) * 32u);
  if (tg_x < 32u) tg_x = 32u;

  const uint64_t act_base = alloc_fn(alloc_ctx, (size_t)c->max_count * 16u, 16, nullptr);
  const uint64_t arg_base = alloc_fn(alloc_ctx, (size_t)c->max_count * 160u, 16, nullptr);
  uint64_t root_base = 0;
  uint32_t root_sz = 0;
  if (c->num_patches && grs_size) {
    root_sz = (grs_size + 15u) & ~15u;
    root_base = alloc_fn(alloc_ctx, (size_t)c->max_count * root_sz, 16, nullptr);
  }

  struct EiRaysParams {
    uint64_t src, count, act_out, arg_out, root_src, root_out, res_heap, smp_heap, vft_id, ift_id;
    uint32_t stride, max, act_off, root_size, npatch, tg_x, pred_op, pad;
    uint32_t patch[48];
    uint64_t pred_va;
  };
  EiRaysParams *pp = nullptr;
  const uint64_t p_va = alloc_fn(alloc_ctx, sizeof(EiRaysParams), 16, (void **)&pp);
  memset(pp, 0, sizeof(*pp));
  pp->src = c->args_va;
  pp->count = c->count_va;
  pp->act_out = act_base;
  pp->arg_out = arg_base;
  pp->root_src = grs_va;
  pp->root_out = root_base;
  pp->res_heap = res_heap;
  pp->smp_heap = smp_heap;
  pp->vft_id = rt_pso->vft.gpuResourceID._impl;
  pp->ift_id = rt_pso->ift.gpuResourceID._impl;
  pp->stride = c->stride;
  pp->max = c->max_count;
  pp->act_off = c->action_offset;
  pp->root_size = root_sz;
  pp->npatch = std::min<uint32_t>(c->num_patches, 16u);
  pp->tg_x = tg_x;
  pp->pred_op = pred_op;
  pp->pred_va = pred_va;
  for (uint32_t k = 0; k < pp->npatch; k++) {
    pp->patch[k * 3 + 0] = c->patches[k].src_offset;
    pp->patch[k * 3 + 1] = c->patches[k].dst_offset;
    pp->patch[k * 3 + 2] = c->patches[k].size;
  }

  const MTLStages stg = MTLStageDispatch | MTLStageBlit;
  [enc barrierAfterEncoderStages:stg beforeEncoderStages:stg visibilityOptions:MTL4VisibilityOptionDevice];
  [enc setComputePipelineState:st.ei_prepare_rays];
  [q->aux_args setAddress:p_va atIndex:0];
  [enc setArgumentTable:q->aux_args];
  [enc dispatchThreadgroups:MTLSizeMake((c->max_count + 63u) / 64u, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  [enc barrierAfterEncoderStages:stg beforeEncoderStages:stg visibilityOptions:MTL4VisibilityOptionDevice];

  [enc setComputePipelineState:rt_pso->pso];
  for (uint32_t i = 0; i < c->max_count; i++) {
    [q->args setAddress:arg_base + (uint64_t)i * 160ull atIndex:kDxrDispatchArgsBindPoint];
    [enc setArgumentTable:q->args];
    [enc dispatchThreadgroupsWithIndirectBuffer:act_base + (uint64_t)i * 16ull
                          threadsPerThreadgroup:MTLSizeMake(tg_x, 1, 1)];
  }
}

}
