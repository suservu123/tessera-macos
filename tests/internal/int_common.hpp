#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#include <d3d12.h>
#include <dxguids/dxguids.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace d3d12mtl_int {

using Microsoft::WRL::ComPtr;

inline unsigned g_failures = 0;
inline const char *g_section = "init";

inline void section(const char *name) {
  g_section = name;
  printf("  [section] %s\n", name);
  fflush(stdout);
}

inline bool expect(bool ok, const char *fmt, ...) {
  if (ok) return true;
  g_failures++;
  printf("  FAIL [%s]: ", g_section);
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  printf("\n");
  fflush(stdout);
  return false;
}

#define INT_CHECK(expr)                                                      \
  do {                                                                       \
    HRESULT _hr_ = (expr);                                                   \
    if (FAILED(_hr_)) {                                                      \
      d3d12mtl_int::expect(false, "%s failed: hr=0x%08lx (line %d)", #expr,  \
                           (unsigned long)_hr_, __LINE__);                   \
      return false;                                                          \
    }                                                                        \
  } while (0)

inline void dxbc_md5_transform(uint32_t s[4], const uint8_t block[64]) {
  static constexpr uint32_t k[64] = {
      0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
      0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
      0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
      0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
      0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
      0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
      0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
      0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};
  static constexpr uint8_t r[64] = {
      7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
      5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
      4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
      6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
  uint32_t m[16];
  memcpy(m, block, 64);
  uint32_t a = s[0], b = s[1], c = s[2], d = s[3];
  for (uint32_t i = 0; i < 64; i++) {
    uint32_t f, g;
    if (i < 16) { f = (b & c) | ((~b) & d); g = i; }
    else if (i < 32) { f = (d & b) | ((~d) & c); g = (5 * i + 1) & 15; }
    else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
    else { f = c ^ (b | (~d)); g = (7 * i) & 15; }
    uint32_t tmp = d;
    d = c;
    c = b;
    b = b + std::rotl(a + f + k[i] + m[g], r[i]);
    a = tmp;
  }
  s[0] += a; s[1] += b; s[2] += c; s[3] += d;
}

inline void dxbc_sign(std::string &code) {
  if (code.size() < 20 || memcmp(code.data(), "DXBC", 4) != 0) return;
  const uint8_t *data = reinterpret_cast<const uint8_t *>(code.data()) + 20;
  const size_t len = code.size() - 20;
  uint32_t s[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
  size_t off = 0;
  while (off + 64 <= len) {
    dxbc_md5_transform(s, data + off);
    off += 64;
  }
  uint8_t tail[128] = {};
  const size_t rem = len - off;
  if (rem) memcpy(tail, data + off, rem);
  tail[rem] = 0x80;
  const uint32_t bits = static_cast<uint32_t>(len * 8);
  const uint32_t half_len = static_cast<uint32_t>(len * 2 + 1);
  if (rem < 56) {
    memcpy(tail + 56, &bits, 4);
    memcpy(tail + 60, &half_len, 4);
    dxbc_md5_transform(s, tail);
  } else {
    memcpy(tail + 120, &bits, 4);
    memcpy(tail + 124, &half_len, 4);
    dxbc_md5_transform(s, tail);
    dxbc_md5_transform(s, tail + 64);
  }
  memcpy(code.data() + 4, s, 16);
}

struct RuntimeCompiler {
  ComPtr<IDxcCompiler3> dxc;
  decltype(&D3DCompile) fxc_compile = nullptr;
  bool use_dxil = true;

  bool init(bool want_dxil) {
    use_dxil = want_dxil;
    if (want_dxil) {
      HMODULE dll = LoadLibraryA("dxcompiler.dll");
      if (!dll) dll = LoadLibraryA("Z:\\Users\\huuvu\\projects\\mullion\\build-tests\\bin\\dxcompiler.dll");
      auto fn = dll ? reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dll, "DxcCreateInstance")) : nullptr;
      return fn && SUCCEEDED(fn(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc))) && dxc != nullptr;
    }
    HMODULE dll = LoadLibraryA("Z:\\Users\\huuvu\\projects\\mullion\\build-tests\\bin\\d3dcompiler_47.dll");
    if (!dll) dll = LoadLibraryA("d3dcompiler_47.dll");
    fxc_compile = dll ? reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(dll, "D3DCompile")) : nullptr;
    return fxc_compile != nullptr;
  }

  std::string compile(const char *hlsl, const char *entry, const char *stage,
                      const std::vector<std::string> &defines = {},
                      const std::vector<std::wstring> &flags = {}) const {
    const size_t hlen = strlen(hlsl);
    std::string profile = stage;
    if (profile.find('_') == std::string::npos)
      profile += use_dxil ? "_6_0" : "_5_1";
    else if (!use_dxil && profile.find("_5_") == std::string::npos)
      return {};
    std::string out;
    if (!use_dxil) {
      std::vector<std::string> names, vals;
      names.reserve(defines.size());
      vals.reserve(defines.size());
      for (const auto &d : defines) {
        auto eq = d.find('=');
        names.push_back(eq == std::string::npos ? d : d.substr(0, eq));
        vals.push_back(eq == std::string::npos ? "1" : d.substr(eq + 1));
      }
      std::vector<D3D_SHADER_MACRO> macros;
      for (size_t i = 0; i < defines.size(); i++) macros.push_back({names[i].c_str(), vals[i].c_str()});
      macros.push_back({nullptr, nullptr});
      ComPtr<ID3DBlob> code, errs;
      if (SUCCEEDED(fxc_compile(hlsl, hlen, nullptr, macros.data(), nullptr, entry, profile.c_str(), 0, 0, &code, &errs)) && code) {
        out.assign(static_cast<const char *>(code->GetBufferPointer()), code->GetBufferSize());
      } else if (errs) {
        printf("  FXC error (%s/%s): %.*s\n", entry, profile.c_str(), (int)errs->GetBufferSize(),
               static_cast<const char *>(errs->GetBufferPointer()));
      }
      return out;
    }
    auto wide = [](const std::string &s) { return std::wstring(s.begin(), s.end()); };
    std::vector<std::wstring> args = {L"-E", wide(entry), L"-T", wide(profile)};
    args.insert(args.end(), flags.begin(), flags.end());
    for (const auto &d : defines) {
      args.push_back(L"-D");
      args.push_back(wide(d));
    }
    std::vector<const wchar_t *> argv;
    argv.reserve(args.size());
    for (const auto &a : args) argv.push_back(a.c_str());
    DxcBuffer src{hlsl, hlen, DXC_CP_UTF8};
    ComPtr<IDxcResult> res;
    ComPtr<IDxcBlob> blob;
    if (SUCCEEDED(dxc->Compile(&src, argv.data(), (UINT32)argv.size(), nullptr, IID_PPV_ARGS(&res))) &&
        res && SUCCEEDED(res->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&blob), nullptr)) && blob && blob->GetBufferSize() > 0) {
      out.assign(static_cast<const char *>(blob->GetBufferPointer()), blob->GetBufferSize());
      bool zero_hash = out.size() >= 20;
      for (size_t i = 4; zero_hash && i < 20; i++) if (out[i] != 0) zero_hash = false;
      if (zero_hash) dxbc_sign(out);
    } else if (res) {
      ComPtr<IDxcBlobUtf8> errs;
      if (SUCCEEDED(res->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errs), nullptr)) && errs && errs->GetStringLength() > 0)
        printf("  DXC error (%s/%s): %.*s\n", entry, profile.c_str(), (int)errs->GetStringLength(), errs->GetStringPointer());
    }
    return out;
  }
};

inline D3D12_SHADER_BYTECODE bc(const std::string &s) { return {s.data(), s.size()}; }

inline D3D12_RESOURCE_DESC res_desc(ID3D12Resource *r) {
  D3D12_RESOURCE_DESC d{};
  r->GetDesc(&d);
  return d;
}

inline D3D12_CPU_DESCRIPTOR_HANDLE cpu_start(ID3D12DescriptorHeap *h) {
  D3D12_CPU_DESCRIPTOR_HANDLE c{};
  h->GetCPUDescriptorHandleForHeapStart(&c);
  return c;
}

inline ComPtr<ID3D12RootSignature> make_rs(ID3D12Device *dev, const D3D12_ROOT_SIGNATURE_DESC &desc) {
  ComPtr<ID3DBlob> blob, err;
  ComPtr<ID3D12RootSignature> rs;
  if (SUCCEEDED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)))
    dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs));
  return rs;
}

inline ComPtr<ID3D12Resource> make_buffer(ID3D12Device *dev, D3D12_HEAP_TYPE heap_type, UINT64 size,
                                          D3D12_RESOURCE_STATES state,
                                          D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
  D3D12_HEAP_PROPERTIES hp{heap_type};
  D3D12_RESOURCE_DESC rd{};
  rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  rd.Width = size;
  rd.Height = 1;
  rd.DepthOrArraySize = 1;
  rd.MipLevels = 1;
  rd.Format = DXGI_FORMAT_UNKNOWN;
  rd.SampleDesc = {1, 0};
  rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  rd.Flags = flags;
  ComPtr<ID3D12Resource> r;
  dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r));
  return r;
}

inline ComPtr<ID3D12Resource> make_tex2d(ID3D12Device *dev, UINT w, UINT h, DXGI_FORMAT fmt,
                                         D3D12_RESOURCE_STATES state,
                                         D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE,
                                         UINT samples = 1, const D3D12_CLEAR_VALUE *cv = nullptr) {
  D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC rd{};
  rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  rd.Width = w;
  rd.Height = h;
  rd.DepthOrArraySize = 1;
  rd.MipLevels = 1;
  rd.Format = fmt;
  rd.SampleDesc = {samples, 0};
  rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  rd.Flags = flags;
  ComPtr<ID3D12Resource> r;
  dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, cv, IID_PPV_ARGS(&r));
  return r;
}

inline void transition(ID3D12GraphicsCommandList *cl, ID3D12Resource *res,
                       D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
  cl->ResourceBarrier(1, &b);
}

inline void uav_barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *res = nullptr) {
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  b.UAV.pResource = res;
  cl->ResourceBarrier(1, &b);
}

inline HRESULT submit_sync(ID3D12Device *dev, ID3D12CommandQueue *q, ID3D12GraphicsCommandList *cl) {
  HRESULT hr = cl->Close();
  if (FAILED(hr)) return hr;
  ID3D12CommandList *lists[] = {cl};
  q->ExecuteCommandLists(1, lists);
  ComPtr<ID3D12Fence> f;
  hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f));
  if (FAILED(hr)) return hr;
  HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
  if (!ev) return E_FAIL;
  hr = q->Signal(f.Get(), 1);
  if (SUCCEEDED(hr)) hr = f->SetEventOnCompletion(1, ev);
  if (SUCCEEDED(hr)) {
    DWORD w = WaitForSingleObject(ev, 30000);
    if (w != WAIT_OBJECT_0) hr = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
  }
  CloseHandle(ev);
  return hr;
}

inline int64_t working_set_bytes() {
  PROCESS_MEMORY_COUNTERS pmc{sizeof(pmc)};
  if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) return 0;
  return static_cast<int64_t>(pmc.WorkingSetSize);
}

inline std::string make_temp_dir(const char *prefix) {
  char tmp[MAX_PATH] = {};
  GetTempPathA(sizeof(tmp), tmp);
  for (unsigned i = 0; i < 1000; i++) {
    std::string dir = std::string(tmp) + prefix + "_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(i);
    if (CreateDirectoryA(dir.c_str(), nullptr)) return dir;
  }
  return {};
}

inline int run_self_child(const std::string &args, const std::vector<std::pair<std::string, std::string>> &env_overrides,
                          std::string *captured_output = nullptr, DWORD timeout_ms = 60000) {
  char exe[MAX_PATH] = {};
  GetModuleFileNameA(nullptr, exe, MAX_PATH);
  std::string cmd = std::string("\"") + exe + "\" " + args;

  std::vector<std::pair<std::string, std::pair<bool, std::string>>> saved;
  for (const auto &kv : env_overrides) {
    char buf[4096] = {};
    DWORD n = GetEnvironmentVariableA(kv.first.c_str(), buf, sizeof(buf));
    saved.push_back({kv.first, {n > 0 && n < sizeof(buf), n > 0 ? std::string(buf) : std::string()}});
    SetEnvironmentVariableA(kv.first.c_str(), kv.second.empty() ? nullptr : kv.second.c_str());
  }

  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE rd = nullptr, wr = nullptr;
  STARTUPINFOA si{sizeof(si)};
  if (captured_output && CreatePipe(&rd, &wr, &sa, 0)) {
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  }
  PROCESS_INFORMATION pi{};
  BOOL ok = CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, captured_output ? TRUE : FALSE, 0, nullptr, nullptr, &si, &pi);
  if (wr) CloseHandle(wr);

  for (const auto &s : saved)
    SetEnvironmentVariableA(s.first.c_str(), s.second.first ? s.second.second.c_str() : nullptr);

  if (!ok) {
    if (rd) CloseHandle(rd);
    return -1;
  }
  if (captured_output && rd) {
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got > 0)
      captured_output->append(buf, got);
    CloseHandle(rd);
  }
  DWORD wait_r = WaitForSingleObject(pi.hProcess, timeout_ms);
  DWORD code = 255;
  if (wait_r == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
  else TerminateProcess(pi.hProcess, 124);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return static_cast<int>(code);
}

inline int finish_suite(const char *suite_name) {
  printf("=== %s: %s (%u failures) ===\n", suite_name, g_failures ? "FAILED" : "PASSED", g_failures);
  fflush(stdout);
  return g_failures ? 1 : 0;
}

}
