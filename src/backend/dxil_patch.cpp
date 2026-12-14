// d3d12mtl — DXIL rewriting: 64-bit typed-UAV atomics emulated with 32-bit ones (Apple7 / M1).
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Unreal's Nanite rasterizers write their visibility buffer with InterlockedMax on a
// RWTexture2D<uint64> (R32G32_UINT): depth in the high word, cluster/triangle ids in the low word.
// M1 GPUs have no 64-bit atomics, so Metal refuses those pipelines. With
// D3D12MTL_ATOMIC64_EMU=1 each such atomic (UMax, result unused: every case in UE 5.4) becomes
// three 32-bit atomics on the same memory seen as a raw buffer:
//   old_hi = atomicUMax(hi, new_hi)
//   atomicAnd(lo, new_hi > old_hi ? 0 : ~0)          // a nearer surface won: forget the old ids
//   atomicUMax(lo, new_hi >= old_hi ? new_lo : 0)    // ties keep the larger id, like the 64-bit max
// No loops, so no GPU hang. A loser that raced past a later winner can leave its ids in one
// pixel for one frame.
// The texture lives in a buffer (backend texture_create: linear, bytesPerRow 32768) and its UAV
// descriptor carries that buffer's address and size next to the texture view: shaders that were
// not rewritten see the texture, rewritten ones a raw buffer, through the same descriptor.
//
// The rewrite goes through DXC's own disassembler and assembler (libdxcompiler.dylib next to
// d3d12.so): container -> LLVM IR text -> edited text -> container.
#include "d3d12mtl_abi.h"
#include "../../rust/dxil-patch-ffi/include/dxil_patch_ffi.h"
#include <algorithm>
#include <strings.h>
#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <map>
#include <unordered_set>
#include <regex>
#include <set>
#include <string>
#include <unordered_map>
#include <map>
#include <vector>

namespace d3d12mtl::backend {

namespace {


struct GUIDx { uint32_t a; uint16_t b, c; uint8_t d[8]; };
typedef int32_t (*CreateFn)(const GUIDx &, const GUIDx &, void **);

const GUIDx kClsidCompiler = {0x73e22d93, 0xe6ce, 0x47f3, {0xb5, 0xbf, 0xf0, 0x66, 0x4f, 0x39, 0xc1, 0xb0}};
const GUIDx kClsidLibrary = {0x6245d6af, 0x66e0, 0x48fd, {0x80, 0xb4, 0x4d, 0x27, 0x17, 0x96, 0x74, 0x8c}};
const GUIDx kClsidAssembler = {0xd728db68, 0xf903, 0x4f80, {0x94, 0xcd, 0xdc, 0xcf, 0x76, 0xec, 0x71, 0x51}};
const GUIDx kIidLibrary = {0xe5204dc7, 0xd18c, 0x4c3c, {0xbd, 0xfb, 0x85, 0x16, 0x73, 0x98, 0x0f, 0xe7}};
const GUIDx kIidCompiler = {0x8c210bf3, 0x011f, 0x4422, {0x8d, 0x70, 0x6f, 0x9a, 0xcb, 0x8d, 0xb6, 0x17}};
const GUIDx kIidAssembler = {0x091f7a26, 0x1c1f, 0x4948, {0x90, 0x4b, 0xe6, 0xe3, 0xa8, 0xa7, 0x71, 0xd5}};

// COM through vtables (IUnknown: 0 QueryInterface, 1 AddRef, 2 Release).
template <typename F> F slot(void *obj, int i) { return reinterpret_cast<F>((*reinterpret_cast<void ***>(obj))[i]); }
void release(void *obj) {
  if (obj) slot<uint32_t (*)(void *)>(obj, 2)(obj);
}
const uint8_t *blob_ptr(void *b) { return (const uint8_t *)slot<void *(*)(void *)>(b, 3)(b); }
size_t blob_size(void *b) { return slot<size_t (*)(void *)>(b, 4)(b); }

struct Dxc {
  void *library = nullptr, *compiler = nullptr, *assembler = nullptr;
  std::mutex lock;
  std::string error;
};

// DxcCreateInstance of the library found once; each thread then gets its own library, compiler
// and assembler objects (one shared set behind a lock serialised every shader-compiling thread:
// a first launch of Lies of P spent ~16 minutes of CPU there).
CreateFn dxc_create(std::string *error) {
  static CreateFn create = nullptr;
  static std::string err;
  static std::once_flag once;
  std::call_once(once, [] {
    std::vector<std::string> paths;
    if (const char *e = getenv("D3D12MTL_DXCOMPILER_PATH")) paths.push_back(e);
    Dl_info info;
    if (dladdr((const void *)&dxc_create, &info) && info.dli_fname) {
      std::string self = info.dli_fname;
      paths.push_back(self.substr(0, self.rfind('/') + 1) + "libdxcompiler.dylib");
    }
    paths.push_back("/usr/local/lib/libdxcompiler.dylib");
    for (auto &p : paths) {
      void *lib = dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
      if (!lib) continue;
      if ((create = (CreateFn)dlsym(lib, "DxcCreateInstance"))) return;
    }
    err = "libdxcompiler.dylib not found or incomplete";
  });
  if (error) *error = err;
  return create;
}

Dxc &dxc() {
  thread_local Dxc d;
  thread_local bool tried = false;
  if (!tried) {
    tried = true;
    CreateFn create = dxc_create(&d.error);
    if (create && !(create(kClsidLibrary, kIidLibrary, &d.library) >= 0 && create(kClsidCompiler, kIidCompiler, &d.compiler) >= 0 &&
                    create(kClsidAssembler, kIidAssembler, &d.assembler) >= 0)) {
      d.library = nullptr;
      d.error = "libdxcompiler.dylib: DxcCreateInstance failed";
    }
  }
  return d;
}

// Row pitch of a 64-bit UAV texture kept in a buffer:
// - Compact staggered pitch (D3D12MTL_A64_COMPACT=1, default unless D3D12MTL_A64_PITCH is set):
//   256-byte header at offset 0 (row pitch in word 0), texture starts at offset 256, bytesPerRow
//   aligned to 256 bytes and never a multiple of 1024 (eliminates L1 cache-set aliasing and cuts
//   VisBuffer VRAM by 58-87%).
// - Legacy fixed power-of-two pitch (D3D12MTL_A64_COMPACT=0 or explicit D3D12MTL_A64_PITCH):
//   8192..65536 bytes (default 32768 = 4096 texels x 8 bytes).
int pitch_shift() {
  static const int shift = [] {
    const char *e = getenv("D3D12MTL_A64_PITCH");
    const unsigned long v = e ? strtoul(e, nullptr, 10) : 32768;
    for (int s = 13; s <= 16; s++)
      if (v == (1ul << s)) return s;
    return 15;
  }();
  return shift;
}

bool env_flag_on(const char *name) {
  const char *v = getenv(name);
  return !v || v[0] != '0';
}

bool env_flag_opt_in(const char *name) {
  const char *v = getenv(name);
  return v && v[0] != '0';
}

constexpr uint32_t kLogicOpSpace = 0x4C4F50; // same value as backend.hpp (not included here)
constexpr uint32_t kStreamOutSpace = 0x7FFF0002u; // same value as backend.hpp

struct A64RewriteOpts {
  bool is_ps = false;
  bool allow_hsr = false;
  bool allow_fbf = false;
  bool hsr_enabled = false;
  bool fbf_enabled = false;
  uint32_t fbf_space = 0;
  uint32_t fbf_reg = 0;
};
thread_local A64RewriteOpts g_a64_opts;

std::vector<std::string> split_lines(const std::string &s) {
  std::vector<std::string> v;
  size_t a = 0;
  while (a <= s.size()) {
    size_t b = s.find('\n', a);
    if (b == std::string::npos) b = s.size();
    v.emplace_back(s, a, b - a);
    a = b + 1;
  }
  return v;
}

// Static check: returns 2 when the pixel shader has no discard/SV_Depth output and EVERY 64-bit
// atomicBinOp UMax uses bitcast(SV_Position.z) (with optional saturate) as its high 32-bit word
// (opaque early-Z + write), 1 when the same holds WITH discard (masked early-Z-test + late-Z-write,
// without DXIL EarlyDepthStencil so discarded pixels never write depth), or 0 when unsafe.
int analyze_hsr_safe(const std::vector<std::string> &L, const std::string &ir) {
  const bool has_discard = ir.find("call void @dx.op.discard(") != std::string::npos;
  std::string low(ir);
  std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return (char)tolower(c); });
  if (low.find("!\"sv_depth\"") != std::string::npos) return 0;

  std::map<std::string, std::string> def;
  for (const std::string &l : L) {
    if (l.size() > 4 && l[2] == '%') {
      size_t eq = l.find(" = ");
      if (eq != std::string::npos) def[l.substr(2, eq - 2)] = l.substr(eq + 3);
    }
  }
  static const std::string kEmpty;
  auto rhs_of = [&](const std::string &n) -> const std::string & {
    auto it = def.find(n);
    return it == def.end() ? kEmpty : it->second;
  };
  static const std::regex atomic_re(R"(@dx\.op\.atomicBinOp\.i64\(i32 78, [^,]+, i32 7, [^,]+, [^,]+, [^,]+, i64 (%[\w.]+)\))");
  static const std::regex or_re(R"((?:or|add(?: nuw)?(?: nsw)?) i64 (%[\w.]+), (%[\w.]+))");
  static const std::regex shl_re(R"(shl (?:nuw )?(?:nsw )?i64 (%[\w.]+), 32)");
  static const std::regex zext_re(R"(zext i32 (%[\w.]+) to i64)");
  static const std::regex bc_re(R"(bitcast float (%[\w.]+) to i32)");
  static const std::regex sat_re(R"(@dx\.op\.unary\.f32\(i32 7, float (%[\w.]+)\))");
  static const std::regex clamp_re(R"(@dx\.op\.binary\.f32\(i32 (?:35|36), float (%[\w.]+), float [0-9.eE+-]+\)|@dx\.op\.binary\.f32\(i32 (?:35|36), float [0-9.eE+-]+, float (%[\w.]+)\))");
  static const std::regex li_re(R"(@dx\.op\.loadInput\.f32\(i32 4, i32 (\d+), i32 \d+, i8 2, )");

  int checked = 0;
  for (const std::string &l : L) {
    std::smatch m;
    if (!std::regex_search(l, m, atomic_re)) continue;
    checked++;
    const std::string &orr = rhs_of(m[1]);
    if (!std::regex_search(orr, m, or_re)) return 0;
    std::string a = m[1], b = m[2], hi;
    if (std::regex_search(rhs_of(a), m, shl_re)) hi = m[1];
    else if (std::regex_search(rhs_of(b), m, shl_re)) hi = m[1];
    else return 0;
    if (!std::regex_search(rhs_of(hi), m, zext_re)) return 0;
    std::string w32 = m[1];
    if (!std::regex_search(rhs_of(w32), m, bc_re)) return 0;
    std::string f = m[1];
    for (int step = 0; step < 3; step++) {
      if (std::regex_search(rhs_of(f), m, sat_re)) f = m[1];
      else if (std::regex_search(rhs_of(f), m, clamp_re)) f = m[1].matched ? m[1].str() : m[2].str();
      else break;
    }
    if (!std::regex_search(rhs_of(f), m, li_re)) return 0;
    std::string sig = m[1];
    if (low.find("!{i32 " + sig + ", !\"sv_position\"") == std::string::npos) return 0;
  }
  return checked > 0 ? (has_discard ? 1 : 2) : 0;
}

// Rewrites an eligible attachment-less SM 6.6+ pixel shader from 64-bit UAV atomics on a single
// RWTexture2D<uint64> (indexed at SV_Position.xy) to tile-local framebuffer fetch (Texture2D<uint2>
// SRV in register space kLogicOpSpace, reg 0) + SV_Target0 uint2 output. Returns true on success
// (replacing `ir`), or false to fall back cleanly to the raw-buffer emulation path.
bool try_rewrite_fbf(std::string &ir, const std::vector<std::string> &L,
                     const std::map<std::string, std::string> &annot_base,
                     const std::map<std::string, std::pair<std::string, std::string>> &base_bind,
                     const std::set<std::string> &bases, const std::set<std::string> &handles,
                     bool use_hsr, uint32_t *out_space, uint32_t *out_reg, std::string *why_not) {
  auto fail = [&](const std::string &r) -> bool { if (why_not) *why_not = r; return false; };
  if (bases.size() != 1) return fail("bases=" + std::to_string(bases.size()));
  const std::string base_name = *bases.begin();
  auto bbit = base_bind.find(base_name);
  if (bbit == base_bind.end()) return fail("no base_bind");

  // Require SM 6.6+ pixel shader (createHandleFromBinding).
  bool sm66_ps = false;
  static const std::regex sm_re(R"(^!\d+ = !\{!"ps", i32 6, i32 (\d+)\})");
  for (const std::string &l : L) {
    std::smatch sm;
    if (std::regex_search(l, sm, sm_re)) {
      if (std::stoi(sm[1]) >= 6) sm66_ps = true;
      break;
    }
  }
  if (!sm66_ps) return fail("not ps_6_6+");

  std::string low(ir);
  std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return (char)tolower(c); });
  if (low.find("!\"sv_target\"") != std::string::npos) return fail("has SV_Target");

  // Build SSA def map and metadata node map.
  std::map<std::string, std::string> def;
  std::map<std::string, size_t> node;
  for (size_t i = 0; i < L.size(); i++) {
    const std::string &l = L[i];
    if (l.size() > 4 && l[2] == '%') {
      size_t eq = l.find(" = ");
      if (eq != std::string::npos) def[l.substr(2, eq - 2)] = l.substr(eq + 3);
    } else if (l.size() > 1 && l[0] == '!' && isdigit((unsigned char)l[1])) {
      node[l.substr(0, l.find(' '))] = i;
    }
  }

  // Locate SV_Position input signature id.
  std::string svpos_sig;
  static const std::regex svpos_re(R"(^!\d+ = !\{i32 (\d+), !"[Ss][Vv]_[Pp]osition",)");
  for (const std::string &l : L) {
    std::smatch sm;
    if (std::regex_search(l, sm, svpos_re)) { svpos_sig = sm[1]; break; }
  }
  if (svpos_sig.empty()) return fail("no SV_Position");

  // Locate entry point & verify output signature list is null (attachment-less).
  auto split_md = [](const std::string &s) -> std::vector<std::string> {
    std::vector<std::string> f;
    size_t open = s.find("!{"), close = s.rfind('}');
    if (open == std::string::npos || close == std::string::npos || close <= open + 2) return f;
    std::string body = s.substr(open + 2, close - open - 2);
    for (size_t a = 0;;) {
      size_t b = body.find(", ", a);
      f.push_back(body.substr(a, b == std::string::npos ? std::string::npos : b - a));
      if (b == std::string::npos) break;
      a = b + 2;
    }
    return f;
  };
  std::string ep_id;
  for (const std::string &l : L) {
    std::smatch em;
    if (l.rfind("!dx.entryPoints = !{", 0) == 0 && std::regex_search(l, em, std::regex(R"(\{(!\d+)\})"))) {
      ep_id = em[1];
      break;
    }
  }
  if (ep_id.empty() || !node.count(ep_id)) return fail("no entryPoint");
  auto ep_fields = split_md(L[node[ep_id]]);
  if (ep_fields.size() < 5 || ep_fields[2] == "null" || !node.count(ep_fields[2])) return fail("no sigs");
  auto sig_fields = split_md(L[node[ep_fields[2]]]);
  if (sig_fields.size() < 3 || sig_fields[1] != "null") return fail("out_sig=" + (sig_fields.size() >= 2 ? sig_fields[1] : std::string("?")));

  // Verify every access to the 64-bit UAV uses (SV_Position.x, SV_Position.y) and there are no other uses.
  auto is_svpos_axis = [&](const std::string &v, int col) -> bool {
    auto it = def.find(v);
    if (it == def.end()) return false;
    std::smatch sm;
    static const std::regex cvt_re(R"(fpto[su]i float (%[\w.]+) to i32)");
    if (!std::regex_search(it->second, sm, cvt_re)) return false;
    auto it2 = def.find(sm[1]);
    if (it2 == def.end()) return false;
    std::smatch lm;
    static const std::regex li_re(R"(@dx\.op\.loadInput\.f32\(i32 4, i32 (\d+), i32 \d+, i8 (\d+), )");
    if (!std::regex_search(it2->second, lm, li_re)) return false;
    return lm[1] == svpos_sig && std::stoi(lm[2]) == col;
  };
  static const std::regex atomic_re(
      R"(^  (%[\w.]+) = call i64 @dx\.op\.atomicBinOp\.i64\(i32 78, %dx\.types\.Handle (%[\w.]+), i32 (\d+), i32 ([^,]+), i32 ([^,]+), i32 ([^,]+), i64 ([^)]+)\).*)");
  static const std::regex annot_re(
      R"(^  (%[\w.]+) = call %dx\.types\.Handle @dx\.op\.annotateHandle\(i32 216, %dx\.types\.Handle (%[\w.]+), %dx\.types\.ResourceProperties \{ i32 (\d+), i32 (\d+) \}\).*)");
  static const std::regex bind_re(
      R"(^  (%[\w.]+) = call %dx\.types\.Handle @dx\.op\.createHandleFromBinding\(i32 217, %dx\.types\.ResBind \{ i32 (\d+), i32 (\d+), i32 (\d+), i8 1 \}, i32 (\d+), i1 false\).*)");
  static const std::regex load_re(
      R"(^  (%[\w.]+) = call %dx\.types\.ResRet\.i32 @dx\.op\.textureLoad\.i32\(i32 66, %dx\.types\.Handle (%[\w.]+), i32 ([^,]+), i32 ([^,]+), i32 ([^,]+), i32 ([^,]+), i32 ([^,]+), i32 ([^,]+), i32 ([^)]+)\).*)");
  static const std::regex name_re(R"(%[\w.]+)");

  int ret_count = 0;
  bool found_bind = false;
  uint32_t static_reg = (uint32_t)std::stoul(bbit->second.second);
  bool in_fn = false;
  for (const std::string &l : L) {
    if (l.compare(0, 12, "define void ") == 0) in_fn = true;
    else if (in_fn && l == "}") in_fn = false;
    if (!in_fn) continue;
    if (l == "  ret void") { ret_count++; continue; }

    std::smatch m;
    if (std::regex_match(l, m, bind_re) && m[1] == base_name) {
      static_reg = (uint32_t)std::stoul(m[5]);
      found_bind = true;
      continue;
    }
    if (std::regex_match(l, m, annot_re) && m[2] == base_name && handles.count(m[1])) continue;
    if (std::regex_match(l, m, atomic_re) && handles.count(m[2])) {
      if (m[6] != "undef" || !is_svpos_axis(m[4], 0) || !is_svpos_axis(m[5], 1))
        return fail("atomic_xy: " + l.substr(0, 120));
      continue;
    }
    if (std::regex_match(l, m, load_re) && handles.count(m[2])) {
      if ((m[3] != "0" && m[3] != "undef") || m[6] != "undef" || !is_svpos_axis(m[4], 0) || !is_svpos_axis(m[5], 1))
        return fail("load_xy(mip=" + m[3].str() + "): " + l.substr(0, 120));
      continue;
    }
    for (auto it = std::sregex_iterator(l.begin(), l.end(), name_re); it != std::sregex_iterator(); ++it) {
      const std::string tok = it->str();
      if (tok == base_name || handles.count(tok))
        return fail("other_use: " + l.substr(0, 140));
    }
  }
  if (!found_bind) return fail("dynamic_or_nonuniform_bind");
  if (!ret_count) return fail("no_ret");

  // Rewrite function body: FBF load in entry block, branchless 64-bit UMax against allocas,
  // local load for any textureLoad, and SV_Target0 storeOutput before every ret void.
  std::vector<std::string> out;
  out.reserve(L.size() + 64);
  in_fn = false;
  bool prologue_pending = false;
  int ak = 0, lk = 0, rk = 0;
  auto emit_prologue = [&]() {
    out.push_back("  %a64f.fx = call float @dx.op.loadInput.f32(i32 4, i32 " + svpos_sig + ", i32 0, i8 0, i32 undef)");
    out.push_back("  %a64f.fy = call float @dx.op.loadInput.f32(i32 4, i32 " + svpos_sig + ", i32 0, i8 1, i32 undef)");
    out.push_back("  %a64f.ix = fptosi float %a64f.fx to i32");
    out.push_back("  %a64f.iy = fptosi float %a64f.fy to i32");
    out.push_back("  %a64f.b = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                  std::to_string(kLogicOpSpace) + ", i8 0 }, i32 0, i1 false)");
    out.push_back("  %a64f.h = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %a64f.b, %dx.types.ResourceProperties { i32 2, i32 517 })");
    out.push_back("  %a64f.ld = call %dx.types.ResRet.i32 @dx.op.textureLoad.i32(i32 66, %dx.types.Handle %a64f.h, i32 0, i32 %a64f.ix, i32 %a64f.iy, i32 undef, i32 undef, i32 undef, i32 undef)");
    out.push_back("  %a64f.c0 = extractvalue %dx.types.ResRet.i32 %a64f.ld, 0");
    out.push_back("  %a64f.c1 = extractvalue %dx.types.ResRet.i32 %a64f.ld, 1");
    out.push_back("  store i32 %a64f.c0, i32* %a64f.lo, align 4");
    out.push_back("  store i32 %a64f.c1, i32* %a64f.hi, align 4");
    prologue_pending = false;
  };

  for (const std::string &l : L) {
    if (l.compare(0, 12, "define void ") == 0) {
      in_fn = true;
      prologue_pending = true;
      out.push_back(l);
      out.push_back("  %a64f.lo = alloca i32, align 4");
      out.push_back("  %a64f.hi = alloca i32, align 4");
      continue;
    }
    if (in_fn && l == "}") {
      in_fn = false;
      out.push_back(l);
      continue;
    }
    if (in_fn) {
      if (prologue_pending) {
        if (l.find(" = alloca ") != std::string::npos) { out.push_back(l); continue; }
        emit_prologue();
      }
      std::smatch m;
      if (std::regex_match(l, m, annot_re) && m[2] == base_name && handles.count(m[1])) {
        // Keep unnamed SSA numbering intact; matches the patched RawBuffer UAV record (0 runtime uses).
        out.push_back("  " + m[1].str() + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " +
                      m[2].str() + ", %dx.types.ResourceProperties { i32 4107, i32 0 })");
        continue;
      }
      if (std::regex_match(l, m, load_re) && handles.count(m[2])) {
        std::string p = "%a64f.L" + std::to_string(lk++) + ".";
        out.push_back("  " + p + "lo = load i32, i32* %a64f.lo, align 4");
        out.push_back("  " + p + "hi = load i32, i32* %a64f.hi, align 4");
        out.push_back("  " + p + "r0 = insertvalue %dx.types.ResRet.i32 undef, i32 " + p + "lo, 0");
        out.push_back("  " + p + "r1 = insertvalue %dx.types.ResRet.i32 " + p + "r0, i32 " + p + "hi, 1");
        out.push_back("  " + p + "r2 = insertvalue %dx.types.ResRet.i32 " + p + "r1, i32 0, 2");
        out.push_back("  " + p + "r3 = insertvalue %dx.types.ResRet.i32 " + p + "r2, i32 0, 3");
        out.push_back("  " + m[1].str() + " = insertvalue %dx.types.ResRet.i32 " + p + "r3, i32 0, 4");
        continue;
      }
      if (std::regex_match(l, m, atomic_re) && handles.count(m[2])) {
        std::string p = "%a64f.A" + std::to_string(ak++) + ".", v = m[7];
        out.push_back("  " + p + "vh64 = lshr i64 " + v + ", 32");
        out.push_back("  " + p + "vh = trunc i64 " + p + "vh64 to i32");
        out.push_back("  " + p + "vl = trunc i64 " + v + " to i32");
        out.push_back("  " + p + "cl = load i32, i32* %a64f.lo, align 4");
        out.push_back("  " + p + "ch = load i32, i32* %a64f.hi, align 4");
        out.push_back("  " + p + "gt = icmp ugt i32 " + p + "vh, " + p + "ch");
        out.push_back("  " + p + "eq = icmp eq i32 " + p + "vh, " + p + "ch");
        out.push_back("  " + p + "lg = icmp ugt i32 " + p + "vl, " + p + "cl");
        out.push_back("  " + p + "ea = and i1 " + p + "eq, " + p + "lg");
        out.push_back("  " + p + "w = or i1 " + p + "gt, " + p + "ea");
        out.push_back("  " + p + "nl = select i1 " + p + "w, i32 " + p + "vl, i32 " + p + "cl");
        out.push_back("  " + p + "nh = select i1 " + p + "w, i32 " + p + "vh, i32 " + p + "ch");
        out.push_back("  store i32 " + p + "nl, i32* %a64f.lo, align 4");
        out.push_back("  store i32 " + p + "nh, i32* %a64f.hi, align 4");
        out.push_back("  " + m[1].str() + " = add i64 " + v + ", 0");
        continue;
      }
      if (l == "  ret void") {
        std::string p = "%a64f.R" + std::to_string(rk++) + ".";
        out.push_back("  " + p + "lo = load i32, i32* %a64f.lo, align 4");
        out.push_back("  " + p + "hi = load i32, i32* %a64f.hi, align 4");
        out.push_back("  call void @dx.op.storeOutput.i32(i32 5, i32 0, i32 0, i8 0, i32 " + p + "lo)");
        out.push_back("  call void @dx.op.storeOutput.i32(i32 5, i32 0, i32 0, i8 1, i32 " + p + "hi)");
        out.push_back(l);
        continue;
      }
    }
    out.push_back(l);
  }

  // Rebuild metadata map on `out`.
  std::map<std::string, size_t> onode;
  int max_node = 0;
  for (size_t i = 0; i < out.size(); i++) {
    if (out[i].size() > 1 && out[i][0] == '!' && isdigit((unsigned char)out[i][1])) {
      std::string id = out[i].substr(0, out[i].find(' '));
      onode[id] = i;
      max_node = std::max(max_node, atoi(id.c_str() + 1));
    }
  }

  // 1. Patch old UAV record to RawBuffer + append FBF Texture2D<uint2> SRV record in !dx.resources.
  std::string res_node_id;
  for (const std::string &l : out) {
    std::smatch rm;
    if (std::regex_match(l, rm, std::regex(R"(^!dx\.resources = !\{(![\d]+)\}.*)"))) { res_node_id = rm[1]; break; }
  }
  if (res_node_id.empty() || !onode.count(res_node_id)) return false;
  auto res_fields = split_md(out[onode[res_node_id]]);
  if (res_fields.size() < 4 || res_fields[1] == "null" || !onode.count(res_fields[1])) return false;

  bool patched_uav = false;
  {
    const std::string &ul = out[onode[res_fields[1]]];
    static const std::regex ref_re(R"(![\d]+)");
    for (auto it = std::sregex_iterator(ul.begin() + ul.find('{'), ul.end(), ref_re); it != std::sregex_iterator(); ++it) {
      auto rec = onode.find(it->str());
      if (rec == onode.end()) continue;
      std::string &r = out[rec->second];
      auto f = split_md(r);
      if (f.size() < 11) continue;
      if (f[3] != "i32 " + bbit->second.first || f[4] != "i32 " + bbit->second.second) continue;
      f[6] = "i32 11";
      f[9] = "i1 false";
      f[10] = "null";
      size_t open = r.find("!{"), close = r.rfind('}');
      std::string nb;
      for (size_t i = 0; i < f.size(); i++) nb += (i ? ", " : "") + f[i];
      r = r.substr(0, open + 2) + nb + r.substr(close);
      patched_uav = true;
      break;
    }
  }
  if (!patched_uav) return false;

  int srv_count = 0;
  std::string srv_list = res_fields[0] == "null" ? "" : res_fields[0];
  if (!srv_list.empty()) {
    if (!onode.count(srv_list)) return false;
    const std::string &sl = out[onode[srv_list]];
    for (size_t k = sl.find('{'); (k = sl.find('!', k + 1)) != std::string::npos;) srv_count++;
  }
  const std::string tex_type = "%\"class.Texture2D<vector<unsigned int, 2> >\"";
  const std::string extra_id = "!" + std::to_string(++max_node);
  const std::string srv_rec_id = "!" + std::to_string(++max_node);
  std::vector<std::string> new_nodes;
  new_nodes.push_back(extra_id + " = !{i32 0, i32 5}");
  new_nodes.push_back(srv_rec_id + " = !{i32 " + std::to_string(srv_count) + ", " + tex_type + "* undef, !\"\", i32 " +
                      std::to_string(kLogicOpSpace) + ", i32 0, i32 1, i32 2, i32 0, " + extra_id + "}");
  if (!srv_list.empty()) {
    std::string &sl = out[onode[srv_list]];
    sl.insert(sl.rfind('}'), ", " + srv_rec_id);
  } else {
    const std::string new_sl = "!" + std::to_string(++max_node);
    new_nodes.push_back(new_sl + " = !{" + srv_rec_id + "}");
    std::string &rl = out[onode[res_node_id]];
    size_t b = rl.find("!{null");
    if (b == std::string::npos) return false;
    rl.replace(b, 6, "!{" + new_sl);
  }

  // 2. Add SV_Target0 uint2 output signature to !dx.entryPoints -> sigs tuple.
  const std::string idx0_id = "!" + std::to_string(++max_node);
  const std::string umask_id = "!" + std::to_string(++max_node);
  const std::string svt_id = "!" + std::to_string(++max_node);
  const std::string osig_id = "!" + std::to_string(++max_node);
  new_nodes.push_back(idx0_id + " = !{i32 0}");
  new_nodes.push_back(umask_id + " = !{i32 3, i32 3}");
  new_nodes.push_back(svt_id + " = !{i32 0, !\"SV_Target\", i8 5, i8 16, " + idx0_id +
                      ", i8 0, i32 1, i8 2, i32 0, i8 0, " + umask_id + "}");
  new_nodes.push_back(osig_id + " = !{" + svt_id + "}");
  {
    std::string &sl = out[onode[ep_fields[2]]];
    auto sf = split_md(sl);
    if (sf.size() < 3 || sf[1] != "null") return false;
    sf[1] = osig_id;
    size_t open = sl.find("!{"), close = sl.rfind('}');
    std::string nb;
    for (size_t i = 0; i < sf.size(); i++) nb += (i ? ", " : "") + sf[i];
    sl = sl.substr(0, open + 2) + nb + sl.substr(close);
  }

  // 3. Entry-point flags (inspect UsesViewID, optionally OR EarlyDepthStencil = 0x8).
  uint64_t ep_flags = 0;
  static const std::regex flag_pair_re(R"((i32 0, i64 )(\d+))");
  {
    std::string &e = out[onode[ep_id]];
    auto ef = split_md(e);
    if (ef.size() >= 5) {
      if (ef[4] != "null" && onode.count(ef[4])) {
        std::smatch fm;
        if (std::regex_search(out[onode[ef[4]]], fm, flag_pair_re)) ep_flags = std::stoull(fm[2]);
      }
      if (use_hsr) {
        if (ef[4] == "null") {
          std::string nid = "!" + std::to_string(++max_node);
          ef[4] = nid;
          size_t open = e.find("!{"), close = e.rfind('}');
          std::string nb;
          for (size_t i = 0; i < ef.size(); i++) nb += (i ? ", " : "") + ef[i];
          e = e.substr(0, open + 2) + nb + e.substr(close);
          new_nodes.push_back(nid + " = !{i32 0, i64 8}");
        } else if (onode.count(ef[4])) {
          std::string &p = out[onode[ef[4]]];
          std::smatch fm;
          if (std::regex_search(p, fm, flag_pair_re)) {
            uint64_t cur = std::stoull(fm[2]);
            p.replace((size_t)fm.position(2), (size_t)fm.length(2), std::to_string(cur | 0x8ull));
          } else if (size_t cl = p.rfind('}'); cl != std::string::npos) {
            bool empty = p.find("!{}") != std::string::npos;
            p.insert(cl, (empty ? "" : ", ") + std::string("i32 0, i64 8"));
          }
        }
      }
    }
  }

  // 4. Update !dx.viewIdState for the new 2-component SV_Target0 output.
  for (const std::string &l : out) {
    std::smatch vm;
    if (l.rfind("!dx.viewIdState = !{", 0) == 0 && std::regex_search(l, vm, std::regex(R"(\{(!\d+)\})"))) {
      auto vit = onode.find(vm[1]);
      if (vit != onode.end()) {
        std::string &vl = out[vit->second];
        std::smatch am;
        if (std::regex_match(vl, am, std::regex(R"(^(!\d+) = !\{\[2 x i32\] \[i32 (\d+), i32 0\]\}$)"))) {
          int num_in = std::stoi(am[2]);
          int extra_vid = (ep_flags & 0x1000000ull) ? 1 : 0; // ViewID
          int nmask = num_in + extra_vid;
          std::string nv = am[1].str() + " = !{[" + std::to_string(2 + nmask) + " x i32] [i32 " + std::to_string(num_in) + ", i32 2";
          for (int i = 0; i < nmask; i++) nv += ", i32 3";
          nv += "]}";
          vl = nv;
        }
      }
      break;
    }
  }

  for (const std::string &nn : new_nodes) out.push_back(nn);

  std::string text;
  for (const std::string &l : out) text += l + "\n";

  // 5. Types and declarations.
  auto add_type = [&](const std::string &decl, const std::string &name) {
    if (text.find(name + " = type") != std::string::npos) return true;
    size_t at = text.find("\n%");
    if (at == std::string::npos) at = text.find("\ndefine ");
    if (at == std::string::npos) return false;
    text.insert(at + 1, decl + "\n");
    return true;
  };
  if (!add_type("%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }", "%dx.types.ResRet.i32") ||
      !add_type(tex_type + " = type { <2 x i32>, %\"class.Texture2D<vector<unsigned int, 2> >::mips_type\" }", tex_type) ||
      !add_type("%\"class.Texture2D<vector<unsigned int, 2> >::mips_type\" = type { i32 }",
                "%\"class.Texture2D<vector<unsigned int, 2> >::mips_type\""))
    return false;

  int max_attr = 10;
  static const std::regex attr_re(R"(attributes #(\d+) =)");
  for (auto it = std::sregex_iterator(text.begin(), text.end(), attr_re); it != std::sregex_iterator(); ++it)
    max_attr = std::max(max_attr, std::stoi((*it)[1]));
  const std::string a_rw = "#" + std::to_string(max_attr + 1);
  const std::string a_ro = "#" + std::to_string(max_attr + 2);
  const std::string a_rn = "#" + std::to_string(max_attr + 3);

  std::string decls, attrs;
  if (text.find("declare %dx.types.ResRet.i32 @dx.op.textureLoad.i32(") == std::string::npos) {
    decls += "declare %dx.types.ResRet.i32 @dx.op.textureLoad.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32) " + a_ro + "\n";
    attrs += "attributes " + a_ro + " = { nounwind readonly }\n";
  }
  if (text.find("declare void @dx.op.storeOutput.i32(") == std::string::npos) {
    decls += "declare void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32) " + a_rw + "\n";
    attrs += "attributes " + a_rw + " = { nounwind }\n";
  }
  if (text.find("declare float @dx.op.loadInput.f32(") == std::string::npos) {
    decls += "declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) " + a_rn + "\n";
    attrs += "attributes " + a_rn + " = { nounwind readnone }\n";
  }
  if (!decls.empty()) {
    size_t at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at == std::string::npos) return false;
    text.insert(at + 1, decls + attrs);
  }

  ir.swap(text);
  *out_space = (uint32_t)std::stoul(bbit->second.first);
  *out_reg = static_reg;
  return true;
}

// Rewrites the IR text. Returns the number of atomics replaced, or -1 (with `err`) when the
// shader uses its 64-bit UAV texture in a way the emulation does not handle.
//
// Pixel shaders (D3D12MTL_A64_ROV=1, default): converts the UAV to a RasterizerOrderedByteAddressBuffer
// (IsROV = true, Metal raster_order_group(0)) so 64-bit InterlockedMax becomes a non-atomic, bit-exact
// 64-bit load / compare / conditional store (0 atomics, 0 low-word races). When allow_hsr and
// analyze_hsr_safe() hold, also sets the DXIL EarlyDepthStencil entry-point flag (bit 0x8) so Metal
// enables hardware TBDR HSR against a memoryless Depth32Float attachment.
// Compute shaders (and pixel shaders with D3D12MTL_A64_ROV=0): early-z depth load + atomicUMax(hi),
// followed by default compute single-branch (D3D12MTL_A64_SW_XCHG=1: winner atomicExchange(lo), loser 0;
// =0 falls back to A64_V2), branch-after-max (D3D12MTL_A64_V2=1: winner atomicExchange(lo), tie atomicUMax(lo),
// loser 0 atomics), or legacy 3 unconditional atomics (D3D12MTL_A64_V2=0).
int rewrite(std::string &ir, std::string &err) {
  std::vector<std::string> L = split_lines(ir);
  static const std::regex atomic_re(
      R"(^  (%[\w.]+) = call i64 @dx\.op\.atomicBinOp\.i64\(i32 78, %dx\.types\.Handle (%[\w.]+), i32 (\d+), i32 ([^,]+), i32 ([^,]+), i32 ([^,]+), i64 ([^)]+)\).*)");
  static const std::regex annot_re(
      R"(^  (%[\w.]+) = call %dx\.types\.Handle @dx\.op\.annotateHandle\(i32 216, %dx\.types\.Handle (%[\w.]+), %dx\.types\.ResourceProperties \{ i32 (\d+), i32 (\d+) \}\).*)");
  static const std::regex bind_re(
      R"(^  (%[\w.]+) = call %dx\.types\.Handle @dx\.op\.createHandleFromBinding\(i32 217, %dx\.types\.ResBind \{ i32 (\d+), i32 (\d+), i32 (\d+), i8 1 \}.*)");
  static const std::regex load_re(
      R"(^  (%[\w.]+) = call %dx\.types\.ResRet\.i32 @dx\.op\.textureLoad\.i32\(i32 66, %dx\.types\.Handle (%[\w.]+), i32 ([^,]+), i32 ([^,]+), i32 ([^,]+), i32 ([^,]+), i32 ([^,]+), i32 ([^,]+), i32 ([^)]+)\).*)");
  static const std::regex name_re(R"(%[\w.]+)");

  // Which handles annotate which base, where bases are bound, and every use of every name.
  std::map<std::string, std::string> annot_base;
  std::map<std::string, std::pair<std::string, std::string>> base_bind; // base -> (space, lower)
  std::map<std::string, int> uses;
  std::set<std::string> bases;
  int atomics = 0;
  for (const std::string &l : L) {
    std::smatch m;
    if (std::regex_match(l, m, annot_re)) annot_base[m[1]] = m[2];
    else if (std::regex_match(l, m, bind_re)) base_bind[m[1]] = {m[4], m[2]};
    for (auto it = std::sregex_iterator(l.begin(), l.end(), name_re); it != std::sregex_iterator(); ++it) uses[it->str()]++;
  }
  for (const std::string &l : L) {
    std::smatch m;
    if (!std::regex_match(l, m, atomic_re)) continue;
    if (m[3] != "7") { err = "64-bit atomic op " + m[3].str() + " (only UMax is emulated)"; return -1; }
    if (uses[m[1]] > 1) { err = "64-bit atomic result is used"; return -1; }
    auto a = annot_base.find(m[2]);
    if (a == annot_base.end()) { err = "64-bit atomic on a handle without annotateHandle"; return -1; }
    if (!base_bind.count(a->second)) { err = "64-bit atomic on a resource not bound by register"; return -1; }
    bases.insert(a->second);
    atomics++;
  }
  if (!atomics) return 0;
  std::set<std::string> handles;
  for (auto &[h, b] : annot_base)
    if (bases.count(b)) handles.insert(h);

  const bool use_rov = g_a64_opts.is_ps && env_flag_opt_in("D3D12MTL_A64_ROV");
  const bool use_sw_xchg = !g_a64_opts.is_ps && env_flag_on("D3D12MTL_A64_SW_XCHG");
  const bool use_v2 = !use_sw_xchg && env_flag_on("D3D12MTL_A64_V2");
  const bool use_compact = !getenv("D3D12MTL_A64_PITCH") && env_flag_on("D3D12MTL_A64_COMPACT");
  const bool earlyz = env_flag_on("D3D12MTL_A64_EARLYZ");
  const int hsr_kind = (g_a64_opts.is_ps && g_a64_opts.allow_hsr && env_flag_on("D3D12MTL_A64_HSR")) ? analyze_hsr_safe(L, ir) : 0;
  const bool use_hsr_early = (hsr_kind == 2);
  const bool use_hsr_attach = (hsr_kind == 2) || (hsr_kind == 1 && env_flag_on("D3D12MTL_A64_HSR_MASKED"));
  g_a64_opts.hsr_enabled = use_hsr_attach;

  if (g_a64_opts.is_ps && g_a64_opts.allow_fbf && env_flag_on("D3D12MTL_A64_FBF")) {
    uint32_t fbf_space = 0, fbf_reg = 0;
    if (try_rewrite_fbf(ir, L, annot_base, base_bind, bases, handles, use_hsr_early, &fbf_space, &fbf_reg, nullptr)) {
      g_a64_opts.fbf_enabled = true;
      g_a64_opts.fbf_space = fbf_space;
      g_a64_opts.fbf_reg = fbf_reg;
      return atomics;
    }
  }

  std::vector<std::string> out;
  out.reserve(L.size() + atomics * 40);
  int k = 0, pidx = 0;
  std::map<std::string, std::string> pitch_var; // handle SSA name -> hoisted bytesPerRow SSA value
  static const std::regex label_re(R"(^; <label>:(\d+).*)");
  static const std::regex num_label_re(R"(^(\d+):.*)");
  std::string cur_orig = "0";
  std::map<std::string, std::string> last_block; // original block number -> block ending with its terminator
  auto offset = [&](const std::string &p, const std::string &h, const std::string &x, const std::string &y) {
    out.push_back("  " + p + "col = shl i32 " + x + ", 3");
    if (use_compact) {
      std::string pv;
      auto it = pitch_var.find(h);
      if (it != pitch_var.end()) {
        pv = it->second;
      } else {
        out.push_back("  " + p + "ph = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " + h +
                      ", i32 0, i32 undef, i8 1, i32 4)");
        out.push_back("  " + p + "pitch = extractvalue %dx.types.ResRet.i32 " + p + "ph, 0");
        pv = p + "pitch";
      }
      out.push_back("  " + p + "row = mul i32 " + y + ", " + pv);
      out.push_back("  " + p + "lo0 = add i32 " + p + "row, " + p + "col");
      out.push_back("  " + p + "lo = add i32 " + p + "lo0, 256");
    } else {
      out.push_back("  " + p + "row = shl i32 " + y + ", " + std::to_string(pitch_shift()));
      out.push_back("  " + p + "lo = add i32 " + p + "row, " + p + "col");
    }
  };
  for (const std::string &l : L) {
    std::smatch m;
    if (l.compare(0, 7, "define ") == 0) cur_orig = "0";
    else if (l.compare(0, 10, "; <label>:") == 0 && std::regex_match(l, m, label_re)) cur_orig = m[1];
    else if (!l.empty() && isdigit((unsigned char)l[0]) && std::regex_match(l, m, num_label_re)) cur_orig = m[1];
    if (std::regex_match(l, m, annot_re) && bases.count(m[2])) {
      // RawBuffer (11) | UAV (bit 12 = 4096) [| IsROV (bit 13 = 8192)]
      out.push_back("  " + m[1].str() + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " + m[2].str() +
                    ", %dx.types.ResourceProperties { i32 " + (use_rov ? "12299" : "4107") + ", i32 0 })");
      if (use_compact) {
        std::string pv = "%a64p." + std::to_string(pidx++);
        out.push_back("  " + pv + ".ld = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " + m[1].str() +
                      ", i32 0, i32 undef, i8 1, i32 4)");
        out.push_back("  " + pv + " = extractvalue %dx.types.ResRet.i32 " + pv + ".ld, 0");
        pitch_var[m[1].str()] = pv;
      }
      continue;
    }
    if (std::regex_match(l, m, load_re) && handles.count(m[2])) {
      std::string p = "%a64e." + std::to_string(k++) + ".";
      offset(p, m[2], m[4], m[5]);
      out.push_back("  " + m[1].str() + " = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " +
                    m[2].str() + ", i32 " + p + "lo, i32 undef, i8 3, i32 4)");
      continue;
    }
    if (std::regex_match(l, m, atomic_re) && handles.count(m[2])) {
      std::string p = "%a64e." + std::to_string(k++) + ".", h = m[2], v = m[7];
      offset(p, h, m[4], m[5]);
      out.push_back("  " + p + "hi = add i32 " + p + "lo, 4");
      out.push_back("  " + p + "vh64 = lshr i64 " + v + ", 32");
      out.push_back("  " + p + "vh = trunc i64 " + p + "vh64 to i32");
      out.push_back("  " + p + "vl = trunc i64 " + v + " to i32");
      std::string blk = p.substr(1); // "a64e.N."
      if (use_rov) {
        out.push_back("  " + p + "ld = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " + h +
                      ", i32 " + p + "lo, i32 undef, i8 3, i32 4)");
        out.push_back("  " + p + "cl = extractvalue %dx.types.ResRet.i32 " + p + "ld, 0");
        out.push_back("  " + p + "ch = extractvalue %dx.types.ResRet.i32 " + p + "ld, 1");
        out.push_back("  " + p + "gt = icmp ugt i32 " + p + "vh, " + p + "ch");
        out.push_back("  " + p + "eq = icmp eq i32 " + p + "vh, " + p + "ch");
        out.push_back("  " + p + "lg = icmp ugt i32 " + p + "vl, " + p + "cl");
        out.push_back("  " + p + "ea = and i1 " + p + "eq, " + p + "lg");
        out.push_back("  " + p + "w = or i1 " + p + "gt, " + p + "ea");
        out.push_back("  br i1 " + p + "w, label %" + blk + "wr, label %" + blk + "z");
        out.push_back(blk + "wr:");
        out.push_back("  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle " + h + ", i32 " + p + "lo, i32 undef, i32 " +
                      p + "vl, i32 " + p + "vh, i32 undef, i32 undef, i8 3, i32 4)");
        out.push_back("  br label %" + blk + "z");
        out.push_back(blk + "z:");
        last_block[cur_orig] = blk + "z";
      } else {
        // D3D12MTL_A64_EARLYZ=1: a plain load of the depth word first; a surface strictly farther than
        // what it reads skips the atomics. The word only grows, so a stale read can only fail to skip.
        if (earlyz) {
          out.push_back("  " + p + "ld = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " + h +
                        ", i32 " + p + "hi, i32 undef, i8 1, i32 4)");
          out.push_back("  " + p + "cur = extractvalue %dx.types.ResRet.i32 " + p + "ld, 0");
          out.push_back("  " + p + "far = icmp ult i32 " + p + "vh, " + p + "cur");
          out.push_back("  br i1 " + p + "far, label %" + blk + "z, label %" + blk + "a");
          out.push_back(blk + "a:");
        }
        out.push_back("  " + p + "oh = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h + ", i32 7, i32 " + p +
                      "hi, i32 undef, i32 undef, i32 " + p + "vh)");
        if (use_sw_xchg) {
          // D3D12MTL_A64_SW_XCHG=1 (compute default; =0 for A64_V2): single branch after atomicUMax(hi);
          // drops A64_V2's stale-winner re-read and tie-break branch for better Apple7 SIMD convergence.
          out.push_back("  " + p + "gt = icmp ugt i32 " + p + "vh, " + p + "oh");
          out.push_back("  br i1 " + p + "gt, label %" + blk + "t, label %" + blk + "z");
          out.push_back(blk + "t:");
          out.push_back("  " + p + "xc = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h + ", i32 8, i32 " + p +
                        "lo, i32 undef, i32 undef, i32 " + p + "vl)");
          out.push_back("  br label %" + blk + "z");
          out.push_back(blk + "z:");
          last_block[cur_orig] = blk + "z";
        } else if (use_v2) {
          out.push_back("  " + p + "lt = icmp ult i32 " + p + "vh, " + p + "oh");
          out.push_back("  br i1 " + p + "lt, label %" + blk + "z, label %" + blk + "v");
          out.push_back(blk + "v:");
          out.push_back("  " + p + "ld2 = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " + h +
                        ", i32 " + p + "hi, i32 undef, i8 1, i32 4)");
          out.push_back("  " + p + "cur2 = extractvalue %dx.types.ResRet.i32 " + p + "ld2, 0");
          out.push_back("  " + p + "stale = icmp ult i32 " + p + "vh, " + p + "cur2");
          out.push_back("  br i1 " + p + "stale, label %" + blk + "z, label %" + blk + "w");
          out.push_back(blk + "w:");
          out.push_back("  " + p + "gt = icmp ugt i32 " + p + "vh, " + p + "oh");
          out.push_back("  br i1 " + p + "gt, label %" + blk + "t, label %" + blk + "e");
          out.push_back(blk + "t:");
          out.push_back("  " + p + "xc = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h + ", i32 8, i32 " + p +
                        "lo, i32 undef, i32 undef, i32 " + p + "vl)");
          out.push_back("  br label %" + blk + "z");
          out.push_back(blk + "e:");
          out.push_back("  " + p + "max = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h + ", i32 7, i32 " + p +
                        "lo, i32 undef, i32 undef, i32 " + p + "vl)");
          out.push_back("  br label %" + blk + "z");
          out.push_back(blk + "z:");
          last_block[cur_orig] = blk + "z";
        } else {
          out.push_back("  " + p + "gt = icmp ugt i32 " + p + "vh, " + p + "oh");
          out.push_back("  " + p + "ge = icmp uge i32 " + p + "vh, " + p + "oh");
          out.push_back("  " + p + "mask = select i1 " + p + "gt, i32 0, i32 -1");
          out.push_back("  " + p + "and = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h + ", i32 1, i32 " + p +
                        "lo, i32 undef, i32 undef, i32 " + p + "mask)");
          out.push_back("  " + p + "nl = select i1 " + p + "ge, i32 " + p + "vl, i32 0");
          out.push_back("  " + p + "max = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h + ", i32 7, i32 " + p +
                        "lo, i32 undef, i32 undef, i32 " + p + "nl)");
          if (earlyz) {
            out.push_back("  br label %" + blk + "z");
            out.push_back(blk + "z:");
            last_block[cur_orig] = blk + "z";
          }
        }
      }
      // The original numbered value stays defined (LLVM IR text numbers unnamed values in order).
      out.push_back("  " + m[1].str() + " = add i64 " + v + ", 0");
      continue;
    }
    out.push_back(l);
  }
  // Phis: an edge from a split block now comes from its last part.
  if (!last_block.empty())
    for (std::string &l : out) {
      if (l.find(" = phi ") == std::string::npos) continue;
      for (auto &[orig, last] : last_block) {
        std::string from = ", %" + orig + " ]", to = ", %" + last + " ]";
        for (size_t at = 0; (at = l.find(from, at)) != std::string::npos; at += to.size()) l.replace(at, from.size(), to);
      }
    }
  // Any other use of the converted handles is not handled.
  for (const std::string &l : out) {
    if (l.find("@dx.op.") == std::string::npos || l.find("annotateHandle") != std::string::npos) continue;
    for (const std::string &h : handles)
      if (l.find(h + ",") != std::string::npos || l.find(h + ")") != std::string::npos) {
        bool ok = l.find("@dx.op.atomicBinOp.i32(") != std::string::npos || l.find("@dx.op.rawBufferLoad.i32(") != std::string::npos ||
                  l.find("@dx.op.rawBufferStore.i32(") != std::string::npos ||
                  l.find("@dx.op.atomicCompareExchange.i32(") != std::string::npos;
        if (!ok) { err = "64-bit UAV texture used by: " + l.substr(0, 160); return -1; }
      }
  }

  // !dx.resources = !{srvs, uavs, cbvs, samplers}: the UAV records of the converted bindings.
  std::map<std::string, size_t> node; // "!N" -> line
  int max_node = 0;
  for (size_t i = 0; i < out.size(); i++)
    if (out[i].size() > 1 && out[i][0] == '!' && isdigit((unsigned char)out[i][1])) {
      std::string id = out[i].substr(0, out[i].find(' '));
      node[id] = i;
      max_node = std::max(max_node, atoi(id.c_str() + 1));
    }
  std::smatch rm;
  std::string uav_list;
  for (const std::string &l : out)
    if (std::regex_match(l, rm, std::regex(R"(^!dx\.resources = !\{(![\d]+)\}.*)"))) {
      auto it = node.find(rm[1]);
      if (it != node.end() && std::regex_match(out[it->second], rm, std::regex(R"(^![\d]+ = !\{[^,]+, (![\d]+|null), .*)")))
        uav_list = rm[1];
    }
  if (uav_list.empty() || !node.count(uav_list)) { err = "no UAV list in !dx.resources"; return -1; }
  int patched = 0;
  {
    const std::string &ul = out[node[uav_list]];
    static const std::regex ref_re(R"(![\d]+)");
    for (auto it = std::sregex_iterator(ul.begin() + ul.find('{'), ul.end(), ref_re); it != std::sregex_iterator(); ++it) {
      auto rec = node.find(it->str());
      if (rec == node.end()) continue;
      std::string &r = out[rec->second];
      size_t open = r.find("!{"), close = r.rfind('}');
      if (open == std::string::npos || close == std::string::npos) continue;
      std::vector<std::string> f;
      std::string body = r.substr(open + 2, close - open - 2);
      for (size_t a = 0;;) {
        size_t b = body.find(", ", a);
        f.push_back(body.substr(a, b == std::string::npos ? std::string::npos : b - a));
        if (b == std::string::npos) break;
        a = b + 2;
      }
      if (f.size() < 11) continue;
      for (auto &[b, bind] : base_bind) {
        if (!bases.count(b) || f[3] != "i32 " + bind.first || f[4] != "i32 " + bind.second) continue;
        f[6] = "i32 11"; // ResourceKind::RawBuffer
        f[9] = use_rov ? "i1 true" : "i1 false"; // IsROV
        f[10] = "null";  // no element type
        std::string nb;
        for (size_t i = 0; i < f.size(); i++) nb += (i ? ", " : "") + f[i];
        r = r.substr(0, open + 2) + nb + r.substr(close);
        patched++;
        break;
      }
    }
  }
  if (patched != (int)bases.size()) { err = "UAV record of the 64-bit texture not found"; return -1; }

  // Entry-point shader flags: ROVs (0x10) and/or EarlyDepthStencil (0x8).
  // Traced strictly from !dx.entryPoints -> entry tuple -> 5th field (props) so unrelated nodes stay untouched.
  const uint64_t add_flags = (use_rov ? 0x10ull : 0ull) | (use_hsr_early ? 0x8ull : 0ull);
  if (add_flags) {
    static const std::regex ep_ref_re(R"(![\d]+)");
    static const std::regex flag_pair_re(R"((i32 0, i64 )(\d+))");
    std::vector<std::string> ep_ids;
    for (const std::string &l : out)
      if (l.rfind("!dx.entryPoints = !{", 0) == 0)
        for (auto it = std::sregex_iterator(l.begin() + 19, l.end(), ep_ref_re); it != std::sregex_iterator(); ++it)
          ep_ids.push_back(it->str());
    for (const std::string &ep : ep_ids) {
      auto it = node.find(ep);
      if (it == node.end()) continue;
      std::string &e = out[it->second];
      size_t open = e.find("!{"), close = e.rfind('}');
      if (open == std::string::npos || close == std::string::npos) continue;
      std::vector<std::string> f;
      std::string body = e.substr(open + 2, close - open - 2);
      for (size_t a = 0;;) {
        size_t b = body.find(", ", a);
        f.push_back(body.substr(a, b == std::string::npos ? std::string::npos : b - a));
        if (b == std::string::npos) break;
        a = b + 2;
      }
      if (f.size() < 5) continue;
      if (f[4] == "null") {
        std::string nid = "!" + std::to_string(++max_node);
        f[4] = nid;
        std::string nb;
        for (size_t i = 0; i < f.size(); i++) nb += (i ? ", " : "") + f[i];
        e = e.substr(0, open + 2) + nb + e.substr(close);
        out.push_back(nid + " = !{i32 0, i64 " + std::to_string(add_flags) + "}");
      } else if (node.count(f[4])) {
        std::string &p = out[node[f[4]]];
        std::smatch fm;
        if (std::regex_search(p, fm, flag_pair_re)) {
          uint64_t cur = std::stoull(fm[2]);
          p.replace((size_t)fm.position(2), (size_t)fm.length(2), std::to_string(cur | add_flags));
        } else if (size_t cl = p.rfind('}'); cl != std::string::npos) {
          bool empty = p.find("!{}") != std::string::npos;
          p.insert(cl, (empty ? "" : ", ") + std::string("i32 0, i64 ") + std::to_string(add_flags));
        }
      }
    }
  }

  // Declarations the new code needs.
  std::string attr_rw = "#1", attr_ro = "#2";
  for (const std::string &l : out) {
    if (std::regex_match(l, rm, std::regex(R"(^declare i64 @dx\.op\.atomicBinOp\.i64\(.*\) (#\d+))"))) attr_rw = rm[1];
    if (std::regex_match(l, rm, std::regex(R"(^declare %dx\.types\.ResRet\.i32 @dx\.op\.textureLoad\.i32\(.*\) (#\d+))"))) attr_ro = rm[1];
  }
  bool have_ro = false;
  for (const std::string &l : out)
    if (std::regex_match(l, rm, std::regex(R"(^declare %dx\.types\.ResRet\.i32 @dx\.op\.textureLoad\.i32\(.*\) (#\d+))"))) have_ro = true;
  if (!have_ro) attr_ro = attr_rw;
  std::string text;
  for (const std::string &l : out) text += l + "\n";
  std::string decls;
  if (text.find("declare i32 @dx.op.atomicBinOp.i32(") == std::string::npos &&
      text.find("@dx.op.atomicBinOp.i32(i32 78") != std::string::npos)
    decls += "declare i32 @dx.op.atomicBinOp.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32) " + attr_rw + "\n";
  if (text.find("declare i32 @dx.op.atomicCompareExchange.i32(") == std::string::npos &&
      text.find("@dx.op.atomicCompareExchange.i32(i32 79") != std::string::npos)
    decls += "declare i32 @dx.op.atomicCompareExchange.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32) " + attr_rw + "\n";
  if (text.find("declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(") == std::string::npos &&
      text.find("@dx.op.rawBufferLoad.i32(i32 139") != std::string::npos)
    decls += "declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32, %dx.types.Handle, i32, i32, i8, i32) " + attr_ro + "\n";
  if (text.find("declare void @dx.op.rawBufferStore.i32(") == std::string::npos &&
      text.find("@dx.op.rawBufferStore.i32(i32 140") != std::string::npos)
    decls += "declare void @dx.op.rawBufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8, i32) " + attr_rw + "\n";
  size_t at = text.find("\ndeclare ");
  if (at == std::string::npos) { err = "no declarations in the module"; return -1; }
  text.insert(at + 1, decls);
  if (text.find("@dx.op.rawBufferLoad.i32(i32 139") != std::string::npos && text.find("%dx.types.ResRet.i32 = type") == std::string::npos) {
    size_t t = text.find("%dx.types.Handle = type");
    if (t == std::string::npos) { err = "no %dx.types.Handle type to put ResRet.i32 next to"; return -1; }
    text.insert(t, "%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }\n");
  }
  ir.swap(text);
  return atomics;
}


// ---- Typed buffer views that do not start on a 16-byte boundary ----
// Implemented in safe zero-regex Rust (`rust/dxil-ir-passes`, linked via `libdxil_patch_ffi.a`).
int rewrite_typed(std::string &ir, std::string &err) {
  DxilRsBuf out_b{}, err_b{};
  int n = dxil_rs_rewrite_typed(ir.data(), ir.size(), &out_b, &err_b);
  if (n > 0 && out_b.ptr) ir.assign(reinterpret_cast<const char *>(out_b.ptr), out_b.len);
  else if (n < 0 && err_b.ptr) err.assign(reinterpret_cast<const char *>(err_b.ptr), err_b.len);
  dxil_rs_buf_free(&out_b);
  dxil_rs_buf_free(&err_b);
  return n;
}

// D3D12 logic ops (integer render targets; Metal has none): every SV_Target store to a render
// target with a logic op reads the target through Metal Shader Converter's framebuffer fetch (a
// Texture2D<uint> SRV in register space kLogicOpSpace, register = render target index) and stores
// op(value, target) instead. SM 6.0-6.5 only (createHandle); i32 stores only.
thread_local const uint32_t *g_logic_ops; // per render target: 0x100 | D3D12_LOGIC_OP, or 0

int rewrite_logic(std::string &ir, std::string &err) {
  const uint32_t *ops = g_logic_ops;
  if (!ops) return 0;
  DxilRsBuf out_b{}, err_b{};
  int n = dxil_rs_rewrite_logic(ir.data(), ir.size(), ops, &out_b, &err_b);
  if (n > 0 && out_b.ptr) ir.assign(reinterpret_cast<const char *>(out_b.ptr), out_b.len);
  else if (n < 0 && err_b.ptr) err.assign(reinterpret_cast<const char *>(err_b.ptr), err_b.len);
  dxil_rs_buf_free(&out_b);
  dxil_rs_buf_free(&err_b);
  return n;
}

} // namespace

// ---- SV_CullDistance ----
int rewrite_cull(std::string &ir, std::string &) {
  DxilRsBuf out_b{};
  int n = dxil_rs_rewrite_cull(ir.data(), ir.size(), &out_b);
  if (n > 0 && out_b.ptr) ir.assign(reinterpret_cast<const char *>(out_b.ptr), out_b.len);
  dxil_rs_buf_free(&out_b);
  return n;
}

// ---- Early returns in pixel shaders of PSOs that write no attachment ----
int rewrite_ps_returns(std::string &ir, std::string &) {
  DxilRsBuf out_b{};
  int n = dxil_rs_rewrite_ps_returns(ir.data(), ir.size(), &out_b);
  if (n > 0 && out_b.ptr) ir.assign(reinterpret_cast<const char *>(out_b.ptr), out_b.len);
  dxil_rs_buf_free(&out_b);
  return n;
}

// ---- VSM 32-bit texture UMax early-z guard (D3D12MTL_VSM_EARLYZ) ----
int rewrite_vsm_earlyz(std::string &ir, std::string &err) {
  (void)err;
  DxilRsBuf out_b{};
  int n = dxil_rs_rewrite_vsm_earlyz(ir.data(), ir.size(), &out_b);
  if (n > 0 && out_b.ptr) ir.assign(reinterpret_cast<const char *>(out_b.ptr), out_b.len);
  dxil_rs_buf_free(&out_b);
  return n;
}

bool dxil_uses_cull_distance(const void *code, size_t size) {
  return dxil_rs_uses_cull_distance(code, size);
}

// True when the container's feature flags (SFI0) ask for 64-bit atomics on typed resources,
// group shared memory or heap resources.
bool dxil_uses_i64_atomics(const void *code, size_t size) {
  return dxil_rs_uses_i64_atomics(code, size);
}

// D3D12MTL_ATOMIC64_EMU=1: see the top of this file. Returns false with `err` when the shader
// cannot be rewritten; *replaced = number of atomics emulated (0: nothing to do, out untouched).
static bool transform(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                      int (*rw)(std::string &, std::string &), const char *dump_env);

bool dxil_emulate_i64_atomics(const void *code, size_t size, bool is_ps, bool allow_hsr, bool allow_fbf,
                              std::vector<uint8_t> *out, int *replaced, bool *hsr_enabled, bool *fbf_enabled,
                              uint32_t *fbf_space, uint32_t *fbf_reg, std::string &err) {
  g_a64_opts = {is_ps, allow_hsr, allow_fbf, false, false, 0, 0};
  bool ok = transform(code, size, out, replaced, err, rewrite, "D3D12MTL_DUMP_A64_IR");
  const bool did = ok && *replaced > 0;
  if (hsr_enabled) *hsr_enabled = did && g_a64_opts.hsr_enabled;
  if (fbf_enabled) *fbf_enabled = did && g_a64_opts.fbf_enabled;
  if (fbf_space) *fbf_space = did && g_a64_opts.fbf_enabled ? g_a64_opts.fbf_space : 0;
  if (fbf_reg) *fbf_reg = did && g_a64_opts.fbf_enabled ? g_a64_opts.fbf_reg : 0;
  g_a64_opts = {};
  return ok;
}

bool dxil_fix_typed_offsets(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err) {
  return transform(code, size, out, replaced, err, rewrite_typed, "D3D12MTL_DUMP_TBO_IR");
}

bool dxil_emulate_logic_ops(const void *code, size_t size, const uint32_t *ops, std::vector<uint8_t> *out, int *replaced, std::string &err) {
  g_logic_ops = ops;
  bool ok = transform(code, size, out, replaced, err, rewrite_logic, "D3D12MTL_DUMP_LOP_IR");
  g_logic_ops = nullptr;
  return ok;
}

// D3D12MTL_CULL_TO_CLIP=0 turns it off; it needs libdxcompiler.dylib.
bool cull_distance_fix() {
  static const bool on = !(getenv("D3D12MTL_CULL_TO_CLIP") && *getenv("D3D12MTL_CULL_TO_CLIP") == '0') && dxc().library;
  return on;
}

bool dxil_cull_to_clip(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err) {
  return transform(code, size, out, replaced, err, rewrite_cull, "D3D12MTL_DUMP_CULL_IR");
}

// ---- MUL-03: macOS 27.3 Metal compiler miscompilation of 32-bit constant dividends ----
// On Apple Silicon macOS 27.3, Metal's AIR optimizer miscompiles udiv/urem/sdiv/srem with a
// non-zero 32-bit constant LHS and variable RHS (e.g. 0xfffffffe / 3 = 0x55555555 instead of
// 0x55555554; 77 / 1,048,576 wrong results). Wrapping the constant through two back-to-back
// DXIL Bfrev ops (@dx.op.unary.i32(i32 30, ...)) is identity at runtime and prevents MSC/AIR
// from constant-folding the dividend back into the broken optimizer pattern (0 / 1,048,576 errors).
static int rewrite_const_div(std::string &ir, std::string &) {
  DxilRsBuf out_b{};
  int n = dxil_rs_rewrite_const_div(ir.data(), ir.size(), &out_b);
  if (n > 0 && out_b.ptr) ir.assign(reinterpret_cast<const char *>(out_b.ptr), out_b.len);
  dxil_rs_buf_free(&out_b);
  return n;
}

// ---- Phase 2 Upgrade 3: Safe single-pass DXIL IR optimizations before MSC ----
// 1) Bit-exact IEEE-754 power-of-2 float `fdiv` -> `fmul` reciprocal (zero precision loss).
// 2) `fast` / `arcp` float `fdiv` by finite normal non-zero constant -> `fmul` reciprocal.
// 3) Bit-exact power-of-2 `udiv` -> `lshr` and `urem` -> `and` on `i32`.
static bool parse_llvm_float_const(const std::string &tok, float *out) {
  if (tok.empty()) return false;
  if (tok[0] == '%' || tok[0] == '@' || tok == "undef" || tok == "poison" || tok == "null") return false;
  char *end = nullptr;
  double d = 0.0;
  if (tok.size() > 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) {
    if (tok.size() != 18) return false; // LLVM double hex literal is always 0x + 16 hex digits
    uint64_t bits = strtoull(tok.c_str() + 2, &end, 16);
    if (!end || *end != '\0') return false;
    memcpy(&d, &bits, 8);
  } else {
    d = strtod(tok.c_str(), &end);
    if (!end || *end != '\0') return false;
  }
  if (!std::isfinite(d) || d == 0.0) return false;
  float f = (float)d;
  if (!std::isfinite(f) || f == 0.0f) return false;
  *out = f;
  return true;
}

static bool parse_u32_pow2(const std::string &tok, uint32_t *out_val, uint32_t *out_shift) {
  if (tok.empty() || tok[0] < '1' || tok[0] > '9') return false;
  char *end = nullptr;
  unsigned long long v = strtoull(tok.c_str(), &end, 10);
  if (!end || *end != '\0') return false;
  if (v < 2ull || v > (1ull << 30)) return false;
  uint32_t u = (uint32_t)v;
  if ((u & (u - 1u)) != 0u) return false;
  *out_val = u;
  *out_shift = (uint32_t)__builtin_ctz(u);
  return true;
}

static int rewrite_dxil_opt(std::string &ir) {
  int total = 0;
  std::string out;
  out.reserve(ir.size() + 256);
  size_t pos = 0;
  while (pos < ir.size()) {
    size_t nl = ir.find('\n', pos);
    const size_t line_end = (nl == std::string::npos) ? ir.size() : nl;
    const std::string line = ir.substr(pos, line_end - pos);
    std::string rewritten;
    bool changed = false;

    const size_t eq = line.find(" = ");
    if (eq != std::string::npos && eq > 0 && line[0] == ' ') {
      const size_t op_start = eq + 3;
      const size_t semi = line.find(';', op_start);
      const size_t code_end = (semi == std::string::npos) ? line.size() : semi;
      const std::string tail_comment = (semi == std::string::npos) ? std::string() : line.substr(semi);
      std::string code = line.substr(op_start, code_end - op_start);
      while (!code.empty() && (code.back() == ' ' || code.back() == '\t' || code.back() == '\r')) code.pop_back();

      // Separate trailing LLVM metadata (e.g. `, !dbg !123`)
      std::string md_suffix;
      size_t md_pos = code.find(", !");
      if (md_pos != std::string::npos) {
        md_suffix = code.substr(md_pos);
        code.resize(md_pos);
      }

      if (code.rfind("fdiv ", 0) == 0) {
        const size_t ty_pos = code.find(" float ", 4);
        if (ty_pos != std::string::npos) {
          const std::string flags = (ty_pos > 5) ? code.substr(5, ty_pos - 5) : std::string();
          const bool fast_ok = (flags.find("fast") != std::string::npos) || (flags.find("arcp") != std::string::npos);
          const size_t ops_start = ty_pos + 7;
          const size_t comma = code.find(", ", ops_start);
          if (comma != std::string::npos && code.find(',', comma + 1) == std::string::npos) {
            const std::string lhs = code.substr(ops_start, comma - ops_start);
            const std::string rhs = code.substr(comma + 2);
            float c = 0.0f;
            if (parse_llvm_float_const(rhs, &c)) {
              const float ac = fabsf(c);
              if (ac >= 1e-30f && ac <= 1e30f) {
                uint32_t cu = 0;
                memcpy(&cu, &c, 4);
                const uint32_t cexp = cu & 0x7F800000u;
                const bool is_pow2 = ((cu & 0x007FFFFFu) == 0u) && cexp != 0u && cexp != 0x7F800000u;
                if (is_pow2 || fast_ok) {
                  const float r = 1.0f / c;
                  uint32_t ru = 0;
                  memcpy(&ru, &r, 4);
                  const uint32_t rexp = ru & 0x7F800000u;
                  if (std::isfinite(r) && r != 0.0f && rexp != 0u && rexp != 0x7F800000u) {
                    const double rd = (double)r;
                    uint64_t rbits = 0;
                    memcpy(&rbits, &rd, 8);
                    char hex[24];
                    snprintf(hex, sizeof(hex), "0x%016llX", (unsigned long long)rbits);
                    rewritten = line.substr(0, op_start) + "fmul " + code.substr(5, comma + 2 - 5) + hex + md_suffix + tail_comment;
                    changed = true;
                  }
                }
              }
            }
          }
        }
      } else if (code.rfind("udiv ", 0) == 0 || code.rfind("urem ", 0) == 0) {
        const bool is_udiv = (code[1] == 'd');
        const size_t ty_pos = code.find(" i32 ", 4);
        if (ty_pos != std::string::npos) {
          const size_t ops_start = ty_pos + 5;
          const size_t comma = code.find(", ", ops_start);
          if (comma != std::string::npos && code.find(',', comma + 1) == std::string::npos) {
            const std::string rhs = code.substr(comma + 2);
            uint32_t cval = 0, shift = 0;
            if (parse_u32_pow2(rhs, &cval, &shift)) {
              const char *new_op = is_udiv ? "lshr " : "and ";
              const uint32_t new_imm = is_udiv ? shift : (cval - 1u);
              rewritten = line.substr(0, op_start) + new_op + code.substr(5, comma + 2 - 5) +
                          std::to_string(new_imm) + md_suffix + tail_comment;
              changed = true;
            }
          }
        }
      }
    }

    if (changed) {
      out.append(rewritten);
      total++;
    } else {
      out.append(line);
    }
    if (nl != std::string::npos) {
      out.push_back('\n');
      pos = nl + 1;
    } else {
      break;
    }
  }
  if (total > 0) ir.swap(out);
  return total;
}

bool dxil_opt_enabled() {
  static const bool on = !(getenv("D3D12MTL_DXIL_OPT") && *getenv("D3D12MTL_DXIL_OPT") == '0') && dxc().library;
  return on;
}

bool const_div_fix() {
  static const bool on = !(getenv("D3D12MTL_FIX_CONST_DIV") && *getenv("D3D12MTL_FIX_CONST_DIV") == '0') && dxc().library;
  return on;
}

bool dxil_fix_const_div(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err) {
  return transform(code, size, out, replaced, err, rewrite_const_div, "D3D12MTL_DUMP_CDIV_IR");
}

bool dxil_optimize_and_fix_const_div(const void *code, size_t size, bool do_opt, bool do_cdiv,
                                     std::vector<uint8_t> *out, int *opt_replaced, int *cdiv_replaced, std::string &err) {
  if (opt_replaced) *opt_replaced = 0;
  if (cdiv_replaced) *cdiv_replaced = 0;
  if (!do_opt && !do_cdiv) return true;
  if (!do_opt) {
    int r = 0;
    bool ok = dxil_fix_const_div(code, size, out, &r, err);
    if (cdiv_replaced) *cdiv_replaced = r;
    return ok;
  }
  static thread_local bool tl_do_cdiv = false;
  static thread_local int tl_opt_n = 0;
  static thread_local int tl_cdiv_n = 0;
  tl_do_cdiv = do_cdiv;
  tl_opt_n = 0;
  tl_cdiv_n = 0;
  auto combined = [](std::string &ir, std::string &e) -> int {
    tl_opt_n = rewrite_dxil_opt(ir);
    tl_cdiv_n = tl_do_cdiv ? rewrite_const_div(ir, e) : 0;
    if (tl_cdiv_n < 0) return -1;
    return tl_opt_n + tl_cdiv_n;
  };
  int total = 0;
  bool ok = transform(code, size, out, &total, err, combined, "D3D12MTL_DUMP_CDIV_IR");
  if (!ok && do_cdiv) {
    // Safety fallback: if an unexpected IR pattern fails assembly with opt, retry MUL-03 const-div alone.
    std::string fallback_err;
    int r = 0;
    if (dxil_fix_const_div(code, size, out, &r, fallback_err)) {
      if (opt_replaced) *opt_replaced = 0;
      if (cdiv_replaced) *cdiv_replaced = r;
      return true;
    }
  }
  if (opt_replaced) *opt_replaced = tl_opt_n;
  if (cdiv_replaced) *cdiv_replaced = tl_cdiv_n;
  return ok;
}

// ---- Pass-through triangle geometry shader collapse ----
// Many engines (e.g. UE4's WriteToSliceMainGS for volumetric fog and translucency lighting volumes)
// attach a trivial GS solely to promote a VS output (such as TEXCOORD1) to SV_RenderTargetArrayIndex
// or SV_ViewportArrayIndex because D3D12 did not guarantee VS RT/VP array index everywhere.
// On Apple Silicon (Metal 2.0+), VS outputs [[render_target_array_index]] / [[viewport_array_index]]
// natively, avoiding MSC's expensive object+mesh GS emulation.
namespace {

bool ci_eq(const std::string &a, const std::string &b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); i++)
    if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
  return true;
}

std::string trim_ws(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_md_fields(const std::string &inner) {
  std::vector<std::string> out;
  int depth = 0;
  bool in_str = false;
  size_t start = 0;
  for (size_t i = 0; i < inner.size(); i++) {
    char c = inner[i];
    if (in_str) {
      if (c == '\\' && i + 1 < inner.size()) i++;
      else if (c == '"') in_str = false;
      continue;
    }
    if (c == '"') in_str = true;
    else if (c == '{' || c == '(' || c == '[') depth++;
    else if (c == '}' || c == ')' || c == ']') depth--;
    else if (c == ',' && depth == 0) {
      out.push_back(trim_ws(inner.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= inner.size()) {
    std::string tail = trim_ws(inner.substr(start));
    if (!tail.empty() || !out.empty()) out.push_back(std::move(tail));
  }
  return out;
}

bool parse_md_ref(const std::string &tok, int *id) {
  if (tok.size() < 2 || tok[0] != '!') return false;
  for (size_t i = 1; i < tok.size(); i++)
    if (!isdigit((unsigned char)tok[i])) return false;
  *id = atoi(tok.c_str() + 1);
  return true;
}

bool parse_md_int(const std::string &tok, const char *ty, int64_t *val) {
  size_t n = strlen(ty);
  if (tok.size() <= n + 1 || tok.compare(0, n, ty) != 0 || tok[n] != ' ') return false;
  char *end = nullptr;
  long long v = strtoll(tok.c_str() + n + 1, &end, 10);
  if (!end || *end != '\0') return false;
  *val = (int64_t)v;
  return true;
}

bool parse_md_str(const std::string &tok, std::string *out) {
  if (tok.size() < 3 || tok[0] != '!' || tok[1] != '"' || tok.back() != '"') return false;
  *out = tok.substr(2, tok.size() - 3);
  return true;
}

struct MdTable {
  std::map<std::string, std::string> named;
  std::map<int, std::string> nodes;
  std::map<int, size_t> node_line;
  int max_id = -1;
};

MdTable parse_md_table(const std::vector<std::string> &lines) {
  MdTable t;
  for (size_t li = 0; li < lines.size(); li++) {
    std::string l = trim_ws(lines[li]);
    if (l.size() < 6 || l[0] != '!') continue;
    size_t eq = l.find(" = !{");
    if (eq == std::string::npos || l.back() != '}') continue;
    std::string lhs = l.substr(1, eq - 1);
    std::string inner = l.substr(eq + 5, l.size() - (eq + 5) - 1);
    bool all_digits = !lhs.empty();
    for (char c : lhs) if (!isdigit((unsigned char)c)) { all_digits = false; break; }
    if (all_digits) {
      int id = atoi(lhs.c_str());
      t.nodes[id] = inner;
      t.node_line[id] = li;
      if (id > t.max_id) t.max_id = id;
    } else {
      t.named[lhs] = inner;
    }
  }
  return t;
}

struct DxilSigElem {
  int md_id = -1;
  int sig_id = -1;
  std::string name;
  int comp_type = 0;
  int sem_kind = 0;
  int idx_md_id = -1;
  std::vector<int> sem_indices;
  int interp = 0;
  int rows = 0;
  int cols = 0;
  int start_row = 0;
  int start_col = 0;
  std::string ext_field;
};

bool parse_sig_list(const MdTable &md, int list_id, std::vector<DxilSigElem> *out) {
  auto it = md.nodes.find(list_id);
  if (it == md.nodes.end()) return false;
  auto refs = split_md_fields(it->second);
  for (const std::string &r : refs) {
    int eid = -1;
    if (!parse_md_ref(r, &eid)) return false;
    auto eit = md.nodes.find(eid);
    if (eit == md.nodes.end()) return false;
    auto f = split_md_fields(eit->second);
    if (f.size() != 11) return false;
    DxilSigElem e;
    e.md_id = eid;
    int64_t sig_id = 0, ct = 0, sk = 0, interp = 0, rows = 0, cols = 0, srow = 0, scol = 0;
    if (!parse_md_int(f[0], "i32", &sig_id) || !parse_md_str(f[1], &e.name) ||
        !parse_md_int(f[2], "i8", &ct) || !parse_md_int(f[3], "i8", &sk) ||
        !parse_md_ref(f[4], &e.idx_md_id) || !parse_md_int(f[5], "i8", &interp) ||
        !parse_md_int(f[6], "i32", &rows) || !parse_md_int(f[7], "i8", &cols) ||
        !parse_md_int(f[8], "i32", &srow) || !parse_md_int(f[9], "i8", &scol))
      return false;
    auto iit = md.nodes.find(e.idx_md_id);
    if (iit == md.nodes.end()) return false;
    for (const std::string &itok : split_md_fields(iit->second)) {
      int64_t idx = 0;
      if (!parse_md_int(itok, "i32", &idx)) return false;
      e.sem_indices.push_back((int)idx);
    }
    if (e.sem_indices.empty()) return false;
    e.sig_id = (int)sig_id;
    e.comp_type = (int)ct;
    e.sem_kind = (int)sk;
    e.interp = (int)interp;
    e.rows = (int)rows;
    e.cols = (int)cols;
    e.start_row = (int)srow;
    e.start_col = (int)scol;
    e.ext_field = f[10];
    out->push_back(std::move(e));
  }
  return true;
}

struct GsPromo {
  std::string in_name;
  int in_sem_index = 0;
  int out_sem_kind = 0; // 4 = SV_RenderTargetArrayIndex, 5 = SV_ViewportArrayIndex
  const char *out_name = "";
  int out_interp = 1;
  int comp_type = 0;
  int start_row = 0;
  int start_col = 0;
};

struct GsPassthroughPlan {
  std::vector<DxilSigElem> gs_in;
  std::vector<GsPromo> promos;
};

bool analyze_passthrough_gs(const std::string &ir, GsPassthroughPlan *plan, std::string *why = nullptr) {
  auto fail = [&](const std::string &reason) -> bool { if (why) *why = reason; return false; };
  auto lines = split_lines(ir);
  MdTable md = parse_md_table(lines);

  // 1. Must be a geometry shader with no resources.
  auto sm_it = md.named.find("dx.shaderModel");
  if (sm_it == md.named.end()) return fail("no_shaderModel");
  auto sm_refs = split_md_fields(sm_it->second);
  int sm_id = -1;
  if (sm_refs.size() != 1 || !parse_md_ref(sm_refs[0], &sm_id) || !md.nodes.count(sm_id)) return fail("bad_shaderModel");
  auto sm_f = split_md_fields(md.nodes[sm_id]);
  std::string stage;
  if (sm_f.empty() || !parse_md_str(sm_f[0], &stage) || stage != "gs") return fail("not_gs");

  if (auto res_it = md.named.find("dx.resources"); res_it != md.named.end()) {
    auto rrefs = split_md_fields(res_it->second);
    for (const std::string &rr : rrefs) {
      int rid = -1;
      if (rr == "null") continue;
      if (!parse_md_ref(rr, &rid) || !md.nodes.count(rid)) return fail("bad_res_node");
      for (const std::string &slot : split_md_fields(md.nodes[rid]))
        if (slot != "null") return fail("has_resources");
    }
  }

  // 2. Single entry point, no resources, triangle->trianglestrip max 3 verts, stream 0, 1 instance.
  auto ep_it = md.named.find("dx.entryPoints");
  if (ep_it == md.named.end()) return fail("no_entryPoints");
  auto ep_refs = split_md_fields(ep_it->second);
  int ep_id = -1;
  if (ep_refs.size() != 1 || !parse_md_ref(ep_refs[0], &ep_id) || !md.nodes.count(ep_id)) return fail("bad_entryPoint");
  auto ep = split_md_fields(md.nodes[ep_id]);
  if (ep.size() != 5 || ep[3] != "null") return fail("ep_has_res_or_bad");
  int sigs_id = -1, props_id = -1;
  if (!parse_md_ref(ep[2], &sigs_id) || !parse_md_ref(ep[4], &props_id)) return fail("bad_sigs_or_props_ref");
  if (!md.nodes.count(sigs_id) || !md.nodes.count(props_id)) return fail("missing_sigs_or_props");

  auto props = split_md_fields(md.nodes[props_id]);
  if (props.size() < 2 || (props.size() & 1)) return fail("bad_props");
  bool found_gs_state = false;
  for (size_t i = 0; i < props.size(); i += 2) {
    int64_t tag = -1;
    if (!parse_md_int(props[i], "i32", &tag)) return fail("bad_prop_tag");
    if (tag == 0 || tag == 5) continue; // kDxilShaderFlags, kDxilAutoBindingSpace
    if (tag == 1) {         // kDxilGSState
      int gsid = -1;
      if (!parse_md_ref(props[i + 1], &gsid) || !md.nodes.count(gsid)) return fail("bad_gs_state_ref");
      auto gs = split_md_fields(md.nodes[gsid]);
      if (gs.size() != 5) return fail("gs_state_len");
      int64_t v[5] = {};
      for (int k = 0; k < 5; k++) if (!parse_md_int(gs[k], "i32", &v[k])) return fail("gs_state_int");
      // InputPrimitive=3 (Triangle), MaxVertexCount=3, ActiveStreamMask=1, OutputTopology=5 (TriangleStrip), InstanceCount=1
      if (v[0] != 3 || v[1] != 3 || v[2] != 1 || v[3] != 5 || v[4] != 1)
        return fail("gs_state(" + std::to_string(v[0]) + "," + std::to_string(v[1]) + "," +
                    std::to_string(v[2]) + "," + std::to_string(v[3]) + "," + std::to_string(v[4]) + ")");
      found_gs_state = true;
    } else {
      return fail("unknown_prop_tag:" + std::to_string(tag));
    }
  }
  if (!found_gs_state) return fail("no_gs_state");

  // 3. Input/output signatures must match 1-to-1 except optional Arbitrary -> SV_RenderTargetArrayIndex / SV_ViewportArrayIndex.
  auto sigs = split_md_fields(md.nodes[sigs_id]);
  if (sigs.size() != 3 || sigs[2] != "null") return fail("bad_sigs_tuple");
  int in_id = -1, out_id = -1;
  if (!parse_md_ref(sigs[0], &in_id) || !parse_md_ref(sigs[1], &out_id)) return fail("bad_in_out_ref");
  std::vector<DxilSigElem> gs_in, gs_out;
  if (!parse_sig_list(md, in_id, &gs_in) || !parse_sig_list(md, out_id, &gs_out)) return fail("parse_sig_list");
  if (gs_in.empty() || gs_in.size() != gs_out.size())
    return fail("sig_size(" + std::to_string(gs_in.size()) + "!=" + std::to_string(gs_out.size()) + ")");

  std::map<int, const DxilSigElem *> in_by_id, out_by_id;
  for (const auto &e : gs_in) { if (!in_by_id.emplace(e.sig_id, &e).second) return fail("dup_in_sid"); }
  for (const auto &e : gs_out) { if (!out_by_id.emplace(e.sig_id, &e).second) return fail("dup_out_sid"); }
  if (in_by_id.size() != out_by_id.size()) return fail("sid_count_mismatch");

  std::set<int> promoted_ids;
  std::vector<GsPromo> promos;
  for (const auto &[sid, in_e] : in_by_id) {
    auto oit = out_by_id.find(sid);
    if (oit == out_by_id.end()) return fail("missing_out_sid:" + std::to_string(sid));
    const DxilSigElem *out_e = oit->second;
    if (in_e->comp_type != out_e->comp_type || in_e->rows != out_e->rows || in_e->cols != out_e->cols ||
        in_e->start_row != out_e->start_row || in_e->start_col != out_e->start_col)
      return fail("sig_layout_mismatch:" + in_e->name + "->" + out_e->name + " row " +
                  std::to_string(in_e->start_row) + "->" + std::to_string(out_e->start_row) + " col " +
                  std::to_string(in_e->start_col) + "->" + std::to_string(out_e->start_col));
    if (in_e->sem_kind == out_e->sem_kind && ci_eq(in_e->name, out_e->name) &&
        in_e->sem_indices == out_e->sem_indices && in_e->interp == out_e->interp) {
      continue;
    }
    if (in_e->sem_kind == 0 && (out_e->sem_kind == 4 || out_e->sem_kind == 5) &&
        out_e->rows == 1 && out_e->cols == 1 && (out_e->interp == 0 || out_e->interp == 1) &&
        out_e->sem_indices.size() == 1 && out_e->sem_indices[0] == 0 &&
        (in_e->comp_type == 4 || in_e->comp_type == 5) && in_e->sem_indices.size() == 1) {
      promoted_ids.insert(sid);
      promos.push_back({in_e->name, in_e->sem_indices[0], out_e->sem_kind,
                        out_e->sem_kind == 4 ? "SV_RenderTargetArrayIndex" : "SV_ViewportArrayIndex",
                        out_e->interp, in_e->comp_type, in_e->start_row, in_e->start_col});
      continue;
    }
    return fail("sig_sem_mismatch:" + in_e->name + "(k" + std::to_string(in_e->sem_kind) + ",i" + std::to_string(in_e->interp) +
                ")->" + out_e->name + "(k" + std::to_string(out_e->sem_kind) + ",i" + std::to_string(out_e->interp) + ")");
  }

  // 4. Function body must be a single basic block strictly copying vertices 0, 1, 2 identically.
  size_t def_line = std::string::npos, end_line = std::string::npos;
  int def_count = 0;
  for (size_t i = 0; i < lines.size(); i++) {
    std::string l = trim_ws(lines[i]);
    if (l.rfind("define ", 0) == 0) {
      def_count++;
      if (l.rfind("define void @", 0) != 0 || l.back() != '{') return fail("bad_def:" + l.substr(0, 60));
      def_line = i;
    } else if (def_line != std::string::npos && end_line == std::string::npos && l == "}") {
      end_line = i;
    }
  }
  if (def_count != 1 || def_line == std::string::npos || end_line == std::string::npos) return fail("def_count");

  struct LoadInfo { std::string ty; int sig_id, row, col, vtx; };
  std::map<std::string, LoadInfo> loads;
  std::set<std::tuple<int, int, int>> stores[3];
  int emit_idx = 0;
  bool cut_seen = false, saw_ret = false;

  static const std::regex load_re(
      R"(^(%[\w.]+) = call ([a-z0-9]+) @dx\.op\.loadInput\.[a-z0-9]+\(i32 4, i32 (\d+), i32 (\d+), i8 (\d+), i32 (\d+)\)$)");
  static const std::regex store_re(
      R"(^call void @dx\.op\.storeOutput\.[a-z0-9]+\(i32 5, i32 (\d+), i32 (\d+), i8 (\d+), ([a-z0-9]+) (%[\w.]+)\)$)");

  for (size_t i = def_line + 1; i < end_line; i++) {
    std::string l = lines[i];
    if (size_t semi = l.find(';'); semi != std::string::npos) l.resize(semi);
    l = trim_ws(l);
    if (l.empty()) continue;
    if (loads.empty() && emit_idx == 0 && l.back() == ':') continue; // optional entry: basic-block label (dxbc2dxil)
    if (saw_ret) return fail("after_ret");

    std::smatch m;
    if (std::regex_match(l, m, load_re)) {
      int sid = atoi(m[3].str().c_str()), row = atoi(m[4].str().c_str()),
          col = atoi(m[5].str().c_str()), vtx = atoi(m[6].str().c_str());
      auto it = in_by_id.find(sid);
      if (it == in_by_id.end() || vtx < 0 || vtx > 2 || row < 0 || row >= it->second->rows ||
          col < 0 || col >= it->second->cols)
        return fail("bad_load_bounds");
      if (!loads.emplace(m[1].str(), LoadInfo{m[2].str(), sid, row, col, vtx}).second) return fail("dup_load");
    } else if (std::regex_match(l, m, store_re)) {
      if (emit_idx >= 3 || cut_seen) return fail("store_after_emit");
      int sid = atoi(m[1].str().c_str()), row = atoi(m[2].str().c_str()), col = atoi(m[3].str().c_str());
      auto lit = loads.find(m[5].str());
      if (lit == loads.end()) return fail("store_unknown_val:" + m[5].str());
      const LoadInfo &L = lit->second;
      if (L.ty != m[4].str() || L.sig_id != sid || L.row != row || L.col != col) return fail("store_mismatch");
      if (L.vtx != emit_idx && !(promoted_ids.count(sid) && L.vtx == 0)) return fail("store_vtx_mismatch");
      if (!stores[emit_idx].emplace(sid, row, col).second) return fail("dup_store");
    } else if (l == "call void @dx.op.emitStream(i32 97, i8 0)") {
      if (emit_idx >= 3 || cut_seen) return fail("emit_overflow");
      emit_idx++;
    } else if (l == "call void @dx.op.emitThenCutStream(i32 98, i8 0)") {
      if (emit_idx != 2 || cut_seen) return fail("emit_then_cut_bad");
      emit_idx++;
      cut_seen = true;
    } else if (l == "call void @dx.op.cutStream(i32 96, i8 0)") {
      if (emit_idx != 3 || cut_seen) return fail("cut_bad");
      cut_seen = true;
    } else if (l == "ret void") {
      if (emit_idx != 3) return fail("ret_emit_idx:" + std::to_string(emit_idx));
      saw_ret = true;
    } else {
      return fail("body_line:" + l.substr(0, 90));
    }
  }
  if (!saw_ret || emit_idx != 3 || stores[0].empty()) return fail("missing_ret_or_stores");
  if (stores[0] != stores[1] || stores[0] != stores[2]) return fail("stores_asym");
  for (int sid : promoted_ids)
    if (!stores[0].count({sid, 0, 0})) return fail("promo_not_stored");
  for (const auto &e : gs_out) {
    bool any = false;
    for (const auto &st : stores[0]) if (std::get<0>(st) == e.sig_id) { any = true; break; }
    if (!any) return fail("out_not_stored:" + e.name);
  }

  plan->gs_in = std::move(gs_in);
  plan->promos = std::move(promos);
  return true;
}

thread_local const GsPassthroughPlan *g_gs_plan = nullptr;
thread_local bool g_gs_vs_matched = false;
thread_local std::string g_gs_vs_why;

int rewrite_vs_for_passthrough_gs(std::string &ir, std::string &) {
  g_gs_vs_matched = false;
  g_gs_vs_why.clear();
  auto vfail = [&](const std::string &r) -> int { g_gs_vs_why = r; return 0; };
  const GsPassthroughPlan *plan = g_gs_plan;
  if (!plan) return vfail("no_plan");
  auto lines = split_lines(ir);
  MdTable md = parse_md_table(lines);

  auto sm_it = md.named.find("dx.shaderModel");
  if (sm_it == md.named.end()) return vfail("vs_no_sm");
  auto sm_refs = split_md_fields(sm_it->second);
  int sm_id = -1;
  if (sm_refs.size() != 1 || !parse_md_ref(sm_refs[0], &sm_id) || !md.nodes.count(sm_id)) return vfail("vs_bad_sm");
  auto sm_f = split_md_fields(md.nodes[sm_id]);
  std::string stage;
  if (sm_f.empty() || !parse_md_str(sm_f[0], &stage) || stage != "vs") return vfail("vs_not_vs");

  auto ep_it = md.named.find("dx.entryPoints");
  if (ep_it == md.named.end()) return vfail("vs_no_ep");
  auto ep_refs = split_md_fields(ep_it->second);
  int ep_id = -1;
  if (ep_refs.size() != 1 || !parse_md_ref(ep_refs[0], &ep_id) || !md.nodes.count(ep_id)) return vfail("vs_bad_ep");
  auto ep = split_md_fields(md.nodes[ep_id]);
  if (ep.size() != 5) return vfail("vs_ep_len");
  int sigs_id = -1;
  if (!parse_md_ref(ep[2], &sigs_id) || !md.nodes.count(sigs_id)) return vfail("vs_bad_sigs");
  auto sigs = split_md_fields(md.nodes[sigs_id]);
  if (sigs.size() != 3 || sigs[1] == "null") return vfail("vs_no_out_sig");
  int out_id = -1;
  if (!parse_md_ref(sigs[1], &out_id)) return vfail("vs_bad_out_ref");

  std::vector<DxilSigElem> vs_out;
  if (!parse_sig_list(md, out_id, &vs_out)) return vfail("vs_parse_out");

  // Reject if VS already writes the promoted system value.
  for (const auto &p : plan->promos)
    for (const auto &v : vs_out)
      if (v.sem_kind == p.out_sem_kind) return vfail("vs_already_has_sv");

  // Every GS input element must match a VS output with identical layout/register so PS linkage matches.
  std::map<size_t, const GsPromo *> vs_promo_at;
  for (const auto &g : plan->gs_in) {
    const GsPromo *promo = nullptr;
    for (const auto &p : plan->promos)
      if (ci_eq(p.in_name, g.name) && g.sem_indices.size() == 1 && p.in_sem_index == g.sem_indices[0] && g.sem_kind == 0)
        promo = &p;
    size_t match = vs_out.size();
    for (size_t vi = 0; vi < vs_out.size(); vi++) {
      const auto &v = vs_out[vi];
      if (v.sem_kind == g.sem_kind && ci_eq(v.name, g.name) && v.sem_indices == g.sem_indices) {
        match = vi;
        break;
      }
    }
    if (match == vs_out.size()) return vfail("vs_missing:" + g.name);
    const auto &v = vs_out[match];
    if (v.comp_type != g.comp_type || v.rows != g.rows || v.cols != g.cols ||
        v.start_row != g.start_row || v.start_col != g.start_col)
      return vfail("vs_layout:" + g.name);
    if (!promo && v.interp != g.interp) return vfail("vs_interp:" + g.name);
    if (promo) vs_promo_at[match] = promo;
  }
  if (vs_promo_at.size() != plan->promos.size()) return vfail("vs_promo_count");

  g_gs_vs_matched = true;
  if (plan->promos.empty()) return 0; // pure identity GS: VS DXIL needs no edits

  // Allocate fresh metadata nodes so we never mutate nodes shared with the input signature.
  int next_id = md.max_id + 1;
  std::vector<std::string> extra;
  int zero_idx_md = -1;
  for (const auto &[id, content] : md.nodes)
    if (trim_ws(content) == "i32 0") { zero_idx_md = id; break; }
  if (zero_idx_md < 0) {
    zero_idx_md = next_id++;
    extra.push_back("!" + std::to_string(zero_idx_md) + " = !{i32 0}");
  }

  std::string new_out_elems;
  for (size_t vi = 0; vi < vs_out.size(); vi++) {
    if (vi) new_out_elems += ", ";
    auto pit = vs_promo_at.find(vi);
    if (pit == vs_promo_at.end()) {
      new_out_elems += "!" + std::to_string(vs_out[vi].md_id);
    } else {
      const auto &v = vs_out[vi];
      const GsPromo *p = pit->second;
      int new_elem = next_id++;
      extra.push_back("!" + std::to_string(new_elem) + " = !{i32 " + std::to_string(v.sig_id) + ", !\"" +
                      p->out_name + "\", i8 " + std::to_string(v.comp_type) + ", i8 " + std::to_string(p->out_sem_kind) +
                      ", !" + std::to_string(zero_idx_md) + ", i8 " + std::to_string(p->out_interp) +
                      ", i32 1, i8 1, i32 " + std::to_string(v.start_row) + ", i8 " + std::to_string(v.start_col) +
                      ", " + v.ext_field + "}");
      new_out_elems += "!" + std::to_string(new_elem);
    }
  }
  int new_out_list = next_id++;
  extra.push_back("!" + std::to_string(new_out_list) + " = !{" + new_out_elems + "}");
  int new_sigs = next_id++;
  extra.push_back("!" + std::to_string(new_sigs) + " = !{" + sigs[0] + ", !" + std::to_string(new_out_list) + ", " + sigs[2] + "}");

  // Set SFI0 bit 0x200 (512: VPAndRTArrayIndexFromAnyShaderFeedingRasterizer) in kDxilShaderFlags (tag 0).
  constexpr int64_t kFlagVpRtArrayIdx = 512;
  int new_props = next_id++;
  if (ep[4] == "null") {
    extra.push_back("!" + std::to_string(new_props) + " = !{i32 0, i64 512}");
  } else {
    int old_props_id = -1;
    if (!parse_md_ref(ep[4], &old_props_id) || !md.nodes.count(old_props_id)) { g_gs_vs_matched = false; return 0; }
    auto pf = split_md_fields(md.nodes[old_props_id]);
    if (pf.size() & 1) { g_gs_vs_matched = false; return 0; }
    bool patched_flags = false;
    for (size_t i = 0; i < pf.size(); i += 2) {
      int64_t tag = -1, fl = 0;
      if (parse_md_int(pf[i], "i32", &tag) && tag == 0 && parse_md_int(pf[i + 1], "i64", &fl)) {
        pf[i + 1] = "i64 " + std::to_string(fl | kFlagVpRtArrayIdx);
        patched_flags = true;
        break;
      }
    }
    if (!patched_flags) pf.insert(pf.begin(), {"i32 0", "i64 512"});
    std::string joined;
    for (size_t i = 0; i < pf.size(); i++) { if (i) joined += ", "; joined += pf[i]; }
    extra.push_back("!" + std::to_string(new_props) + " = !{" + joined + "}");
  }

  lines[md.node_line[ep_id]] = "!" + std::to_string(ep_id) + " = !{" + ep[0] + ", " + ep[1] + ", !" +
                               std::to_string(new_sigs) + ", " + ep[3] + ", !" + std::to_string(new_props) + "}";
  std::string out_ir;
  out_ir.reserve(ir.size() + 512);
  for (size_t i = 0; i < lines.size(); i++) {
    out_ir += lines[i];
    if (i + 1 < lines.size()) out_ir += '\n';
  }
  if (!out_ir.empty() && out_ir.back() != '\n') out_ir += '\n';
  for (const std::string &e : extra) { out_ir += e; out_ir += '\n'; }
  ir = std::move(out_ir);
  return (int)plan->promos.size();
}

// ---- 6-face cubemap projection GS -> 6x instanced native VS collapse ----
// Recognises single-pass cubemap shadow geometry shaders (e.g. UE4 OnePassPointShadowProjection):
// Triangle -> TriangleStrip(maxvertexcount=18), single CB holding 6 consecutive 4x4 projection
// matrices, optional conservative frustum culling per face, emitting SV_Position +
// SV_RenderTargetArrayIndex = 0..5 plus verbatim pass-through attributes.
struct GsCubemapPlan {
  uint32_t cb_range_id = 0;
  uint32_t cb_reg = 0;
  uint32_t cb_space = 0;
  uint32_t cb_size = 0;
  uint32_t base_reg = 0;
  uint32_t face_count = 6;
  bool row_vec = true; // true: pos * M (reg_k = base + 4*f + k, lane = c); false: M * pos (reg_c = base + 4*f + c, lane = k)
  DxilSigElem pos_in;
  DxilSigElem svpos_out;
  DxilSigElem rtidx_out;
  std::vector<std::pair<DxilSigElem, DxilSigElem>> passthrough; // (gs_in, gs_out) where src != pos_in
  std::vector<DxilSigElem> pos_copies; // gs_out elements copied verbatim from pos_in[0..cols-1] (e.g. UE4 TEXCOORD7 <- TEXCOORD6.xyz)
};

bool analyze_cubemap_gs(const std::string &ir, GsCubemapPlan *plan, std::string *why = nullptr) {
  auto fail = [&](const std::string &r) -> bool { if (why) *why = r; return false; };
  auto lines = split_lines(ir);
  MdTable md = parse_md_table(lines);

  // 1. Must be a geometry shader with triangle -> trianglestrip max 18 verts, stream 0, 1 instance.
  auto sm_it = md.named.find("dx.shaderModel");
  if (sm_it == md.named.end()) return fail("cm_no_sm");
  auto sm_refs = split_md_fields(sm_it->second);
  int sm_id = -1;
  if (sm_refs.size() != 1 || !parse_md_ref(sm_refs[0], &sm_id) || !md.nodes.count(sm_id)) return fail("cm_bad_sm");
  auto sm_f = split_md_fields(md.nodes[sm_id]);
  std::string stage;
  if (sm_f.empty() || !parse_md_str(sm_f[0], &stage) || stage != "gs") return fail("cm_not_gs");

  auto ep_it = md.named.find("dx.entryPoints");
  if (ep_it == md.named.end()) return fail("cm_no_ep");
  auto ep_refs = split_md_fields(ep_it->second);
  int ep_id = -1;
  if (ep_refs.size() != 1 || !parse_md_ref(ep_refs[0], &ep_id) || !md.nodes.count(ep_id)) return fail("cm_bad_ep");
  auto ep = split_md_fields(md.nodes[ep_id]);
  if (ep.size() != 5 || ep[3] == "null") return fail("cm_ep_bad_res");
  int sigs_id = -1, res_id = -1, props_id = -1;
  if (!parse_md_ref(ep[2], &sigs_id) || !parse_md_ref(ep[3], &res_id) || !parse_md_ref(ep[4], &props_id))
    return fail("cm_ep_refs");
  if (!md.nodes.count(sigs_id) || !md.nodes.count(res_id) || !md.nodes.count(props_id)) return fail("cm_ep_nodes");

  auto props = split_md_fields(md.nodes[props_id]);
  if (props.size() < 2 || (props.size() & 1)) return fail("cm_bad_props");
  bool found_gs_state = false;
  for (size_t i = 0; i < props.size(); i += 2) {
    int64_t tag = -1;
    if (!parse_md_int(props[i], "i32", &tag)) return fail("cm_prop_tag");
    if (tag == 0 || tag == 5) continue;
    if (tag == 1) {
      int gsid = -1;
      if (!parse_md_ref(props[i + 1], &gsid) || !md.nodes.count(gsid)) return fail("cm_gs_ref");
      auto gs = split_md_fields(md.nodes[gsid]);
      if (gs.size() != 5) return fail("cm_gs_len");
      int64_t v[5] = {};
      for (int k = 0; k < 5; k++) if (!parse_md_int(gs[k], "i32", &v[k])) return fail("cm_gs_int");
      if (v[0] != 3 || v[1] != 18 || v[2] != 1 || v[3] != 5 || v[4] != 1) return fail("cm_gs_state");
      found_gs_state = true;
    } else {
      return fail("cm_prop_unknown");
    }
  }
  if (!found_gs_state) return fail("cm_no_gs_state");

  // 2. Resources: NO SRVs, UAVs, or samplers; exactly ONE CBV.
  auto res = split_md_fields(md.nodes[res_id]);
  if (res.size() != 4 || res[0] != "null" || res[1] != "null" || res[2] == "null" || res[3] != "null")
    return fail("cm_res_shape");
  int cb_list_id = -1;
  if (!parse_md_ref(res[2], &cb_list_id) || !md.nodes.count(cb_list_id)) return fail("cm_cb_list_ref");
  auto cbs = split_md_fields(md.nodes[cb_list_id]);
  if (cbs.size() != 1) return fail("cm_cb_count");
  int cb_node_id = -1;
  if (!parse_md_ref(cbs[0], &cb_node_id) || !md.nodes.count(cb_node_id)) return fail("cm_cb_node_ref");
  auto cbf = split_md_fields(md.nodes[cb_node_id]);
  if (cbf.size() < 7) return fail("cm_cb_fields");
  int64_t cb_rid = -1, cb_sp = -1, cb_rg = -1, cb_cnt = -1, cb_sz = -1;
  if (!parse_md_int(cbf[0], "i32", &cb_rid) || !parse_md_int(cbf[3], "i32", &cb_sp) ||
      !parse_md_int(cbf[4], "i32", &cb_rg) || !parse_md_int(cbf[5], "i32", &cb_cnt) ||
      !parse_md_int(cbf[6], "i32", &cb_sz) || cb_cnt != 1 || cb_sz < 6 * 64)
    return fail("cm_cb_meta");

  // 3. Signatures: SV_Position + SV_RenderTargetArrayIndex + pass-through outputs matching GS inputs.
  auto sigs = split_md_fields(md.nodes[sigs_id]);
  if (sigs.size() != 3 || sigs[2] != "null") return fail("cm_sigs_tuple");
  int in_id = -1, out_id = -1;
  if (!parse_md_ref(sigs[0], &in_id) || !parse_md_ref(sigs[1], &out_id)) return fail("cm_sigs_ref");
  std::vector<DxilSigElem> gs_in, gs_out;
  if (!parse_sig_list(md, in_id, &gs_in) || !parse_sig_list(md, out_id, &gs_out)) return fail("cm_parse_sigs");

  std::map<int, const DxilSigElem *> in_by_id, out_by_id;
  for (const auto &e : gs_in) if (!in_by_id.emplace(e.sig_id, &e).second) return fail("cm_dup_in");
  for (const auto &e : gs_out) if (!out_by_id.emplace(e.sig_id, &e).second) return fail("cm_dup_out");

  const DxilSigElem *svpos_out = nullptr, *rtidx_out = nullptr;
  for (const auto &o : gs_out) {
    if (o.sem_kind == 3) { // SV_Position
      if (svpos_out || o.comp_type != 9 || o.rows != 1 || o.cols != 4) return fail("cm_bad_svpos");
      svpos_out = &o;
    } else if (o.sem_kind == 4) { // SV_RenderTargetArrayIndex
      if (rtidx_out || (o.comp_type != 4 && o.comp_type != 5) || o.rows != 1 || o.cols != 1) return fail("cm_bad_rtidx");
      rtidx_out = &o;
    }
  }
  if (!svpos_out || !rtidx_out) return fail("cm_missing_svpos_or_rtidx");
  std::map<int, int> out_src_in_sid; // dynamically derived from storeOutput <- loadInput in GS body

  // 4. Parse single function body, tracking SSA linear forms and verifying all 6 face emits.
  size_t def_line = std::string::npos, end_line = std::string::npos;
  int def_count = 0;
  for (size_t i = 0; i < lines.size(); i++) {
    std::string l = trim_ws(lines[i]);
    if (l.rfind("define ", 0) == 0) {
      def_count++;
      if (l.rfind("define void @", 0) != 0 || l.back() != '{') return fail("cm_bad_def");
      def_line = i;
    } else if (def_line != std::string::npos && end_line == std::string::npos && l == "}") {
      end_line = i;
    }
  }
  if (def_count != 1 || def_line == std::string::npos || end_line == std::string::npos) return fail("cm_def_count");

  struct LoadIn { std::string ty; int sid, row, col, vtx; };
  struct CbScalar { uint32_t reg; int lane; };
  struct LinTerm { int sid, col, vtx; uint32_t reg; int lane; };
  struct LinSum { std::vector<LinTerm> terms; };
  // For frustum-cull branch verification: track clip-space derived values per face.
  enum class CullTag { None, ClipCoord, NegW, PlaneDiff, SatPlane, SatProd, CmpBool, MaskInt };
  struct CullVal { CullTag tag = CullTag::None; int face = -1; int vtx = -1; int comp = -1; };

  std::string cb_handle;
  std::map<std::string, LoadIn> loads;
  std::map<std::string, uint32_t> cb_vecs;
  std::map<std::string, CbScalar> cb_scalars;
  std::map<std::string, LinSum> lin_sums;
  std::map<std::string, CullVal> cull_vals;
  std::set<std::string> seen_labels;

  static const std::regex re_handle(
      R"(^(%[\w.]+) = call %dx\.types\.Handle @dx\.op\.createHandle\(i32 57, i8 2, i32 (\d+), i32 (\d+), i1 false\)$)");
  static const std::regex re_cbload(
      R"(^(%[\w.]+) = call %dx\.types\.CBufRet\.f32 @dx\.op\.cbufferLoadLegacy\.f32\(i32 59, %dx\.types\.Handle (%[\w.]+), i32 (\d+)\)$)");
  static const std::regex re_extract(
      R"(^(%[\w.]+) = extractvalue %dx\.types\.CBufRet\.f32 (%[\w.]+), (\d+)$)");
  static const std::regex re_load(
      R"(^(%[\w.]+) = call ([a-z0-9]+) @dx\.op\.loadInput\.[a-z0-9]+\(i32 4, i32 (\d+), i32 (\d+), i8 (\d+), i32 (\d+)\)$)");
  static const std::regex re_fmul(
      R"(^(%[\w.]+) = fmul (?:fast )?float (%[\w.]+), (%[\w.]+)$)");
  static const std::regex re_fadd(
      R"(^(%[\w.]+) = fadd (?:fast )?float (%[\w.]+), (%[\w.]+)$)");
  static const std::regex re_fmad(
      R"(^(%[\w.]+) = call float @dx\.op\.tertiary\.f32\(i32 46, float (%[\w.]+), float (%[\w.]+|-?[0-9.eE+-]+), float (%[\w.]+)\)$)");
  static const std::regex re_dot4(
      R"(^(%[\w.]+) = call float @dx\.op\.dot4\.f32\(i32 56, float (%[\w.]+), float (%[\w.]+), float (%[\w.]+), float (%[\w.]+), float (%[\w.]+), float (%[\w.]+), float (%[\w.]+), float (%[\w.]+)\)$)");
  static const std::regex re_fsub_neg(
      R"(^(%[\w.]+) = fsub (?:fast )?float -0\.000000e\+00, (%[\w.]+)$)");
  static const std::regex re_sat(
      R"(^(%[\w.]+) = call float @dx\.op\.unary\.f32\(i32 7, float (%[\w.]+)\)$)");
  static const std::regex re_fcmp_zero(
      R"(^(%[\w.]+) = fcmp (?:fast )?[a-z]+ float (%[\w.]+), (?:0\.000000e\+00|-0\.000000e\+00)$)");
  static const std::regex re_fcmp_vals(
      R"(^(%[\w.]+) = fcmp (?:fast )?[a-z]+ float (%[\w.]+), (%[\w.]+)$)");
  static const std::regex re_sext(
      R"(^(%[\w.]+) = [sz]ext i1 (%[\w.]+) to i32$)");
  static const std::regex re_bitop(
      R"(^(%[\w.]+) = (?:or|and|xor) (i1|i32) (%[\w.]+), (%[\w.]+)$)");
  static const std::regex re_icmp_zero(
      R"(^(%[\w.]+) = icmp (?:eq|ne) i32 (%[\w.]+), 0$)");
  static const std::regex re_phi_i1(
      R"(^(%[\w.]+) = phi i1 (\[.*\])$)");
  static const std::regex re_br_cond(
      R"(^br i1 (%[\w.]+), label %([\w.]+), label %([\w.]+)$)");
  static const std::regex re_br_uncond(
      R"(^br label %([\w.]+)$)");
  static const std::regex re_anon_label(
      R"(^; <label>:(\d+)(?:\s*;.*)?$)");
  static const std::regex re_store_val(
      R"(^call void @dx\.op\.storeOutput\.[a-z0-9]+\(i32 5, i32 (\d+), i32 (\d+), i8 (\d+), ([a-z0-9]+) (%[\w.]+)\)$)");
  static const std::regex re_store_imm(
      R"(^call void @dx\.op\.storeOutput\.i32\(i32 5, i32 (\d+), i32 (\d+), i8 (\d+), i32 (\d+)\)$)");

  struct FaceEmit {
    bool seen = false;
    int emit_verts = 0;
    bool cut = false;
    int pos_sid = -1;
    uint32_t mat_regs[4] = {}; // for row_vec: reg for col 0..3; for col_vec: reg for out c=0..3
    bool row_vec = true;
    bool mat_set = false;
    std::set<std::tuple<int, int, int>> pt_stores[3];
    bool svpos_stored[3][4] = {};
    bool rtidx_stored[3] = {};
  };
  FaceEmit faces[6];
  int cur_face = 0;
  bool saw_ret = false;
  int total_emits = 0, total_cuts = 0;

  auto try_make_term = [&](const std::string &a, const std::string &b, LinTerm *out) -> bool {
    auto la = loads.find(a), lb = loads.find(b);
    auto ca = cb_scalars.find(a), cb = cb_scalars.find(b);
    if (la != loads.end() && cb != cb_scalars.end() && la->second.ty == "float" && la->second.row == 0) {
      *out = {la->second.sid, la->second.col, la->second.vtx, cb->second.reg, cb->second.lane};
      return true;
    }
    if (lb != loads.end() && ca != cb_scalars.end() && lb->second.ty == "float" && lb->second.row == 0) {
      *out = {lb->second.sid, lb->second.col, lb->second.vtx, ca->second.reg, ca->second.lane};
      return true;
    }
    return false;
  };

  auto check_and_tag_clip = [&](const std::string &dst, const LinSum &sum) {
    if (sum.terms.size() != 4) return;
    int sid = sum.terms[0].sid, vtx = sum.terms[0].vtx;
    bool col_seen[4] = {};
    bool same_lane = true;
    int lane0 = sum.terms[0].lane;
    bool same_reg = true;
    uint32_t reg0 = sum.terms[0].reg;
    uint32_t min_reg = UINT32_MAX;
    for (const auto &t : sum.terms) {
      if (t.sid != sid || t.vtx != vtx || t.col < 0 || t.col > 3 || col_seen[t.col]) return;
      col_seen[t.col] = true;
      if (t.lane != lane0) same_lane = false;
      if (t.reg != reg0) same_reg = false;
      if (t.reg < min_reg) min_reg = t.reg;
    }
    if (same_lane) {
      cull_vals[dst] = {CullTag::ClipCoord, cur_face, vtx, lane0};
    } else if (same_reg) {
      // Column-vector: comp is (reg0 - base) % 4; track comp = -2 (valid clip coord)
      cull_vals[dst] = {CullTag::ClipCoord, cur_face, vtx, (int)(reg0 & 3u)};
    }
  };

  auto check_emit_vert_complete = [&](FaceEmit &fe, int v) -> bool {
    if (v < 0 || v >= 3) return false;
    for (int c = 0; c < 4; c++) if (!fe.svpos_stored[v][c]) return false;
    if (!fe.rtidx_stored[v]) return false;
    if (v > 0 && fe.pt_stores[v] != fe.pt_stores[0]) return false;
    return true;
  };

  for (size_t i = def_line + 1; i < end_line; i++) {
    std::string raw = trim_ws(lines[i]);
    std::smatch lm;
    if (std::regex_match(raw, lm, re_anon_label)) {
      if (saw_ret) return fail("cm_after_ret");
      if (!seen_labels.insert(lm[1].str()).second) return fail("cm_dup_label");
      continue;
    }
    std::string l = lines[i];
    if (size_t semi = l.find(';'); semi != std::string::npos) l.resize(semi);
    l = trim_ws(l);
    if (l.empty()) continue;
    if (saw_ret) return fail("cm_after_ret");

    if (l.back() == ':') {
      std::string lbl = l.substr(0, l.size() - 1);
      if (!seen_labels.insert(lbl).second) return fail("cm_dup_label");
      continue;
    }

    std::smatch m;
    if (std::regex_match(l, m, re_handle)) {
      if ((uint32_t)atoi(m[2].str().c_str()) != (uint32_t)cb_rid ||
          (uint32_t)atoi(m[3].str().c_str()) != (uint32_t)cb_rg)
        return fail("cm_bad_handle");
      cb_handle = m[1].str();
    } else if (std::regex_match(l, m, re_cbload)) {
      if (m[2].str() != cb_handle) return fail("cm_cbload_handle");
      cb_vecs[m[1].str()] = (uint32_t)strtoul(m[3].str().c_str(), nullptr, 10);
    } else if (std::regex_match(l, m, re_extract)) {
      auto it = cb_vecs.find(m[2].str());
      if (it == cb_vecs.end()) return fail("cm_extract_src");
      int lane = atoi(m[3].str().c_str());
      if (lane < 0 || lane > 3) return fail("cm_extract_lane");
      cb_scalars[m[1].str()] = {it->second, lane};
    } else if (std::regex_match(l, m, re_load)) {
      int sid = atoi(m[3].str().c_str()), row = atoi(m[4].str().c_str()),
          col = atoi(m[5].str().c_str()), vtx = atoi(m[6].str().c_str());
      auto it = in_by_id.find(sid);
      if (it == in_by_id.end() || vtx < 0 || vtx > 2 || row < 0 || row >= it->second->rows ||
          col < 0 || col >= it->second->cols)
        return fail("cm_load_bounds");
      loads[m[1].str()] = {m[2].str(), sid, row, col, vtx};
    } else if (std::regex_match(l, m, re_fmul)) {
      LinTerm t;
      if (try_make_term(m[2].str(), m[3].str(), &t)) {
        lin_sums[m[1].str()] = {{t}};
      } else {
        auto ca = cull_vals.find(m[2].str()), cb = cull_vals.find(m[3].str());
        if (ca != cull_vals.end() && cb != cull_vals.end() &&
            (ca->second.tag == CullTag::SatPlane || ca->second.tag == CullTag::SatProd) &&
            (cb->second.tag == CullTag::SatPlane || cb->second.tag == CullTag::SatProd) &&
            ca->second.face == cur_face && cb->second.face == cur_face) {
          cull_vals[m[1].str()] = {CullTag::SatProd, cur_face, -1, -1};
        } else {
          return fail("cm_fmul_unknown");
        }
      }
    } else if (std::regex_match(l, m, re_fadd)) {
      auto sa = lin_sums.find(m[2].str()), sb = lin_sums.find(m[3].str());
      if (sa == lin_sums.end() || sb == lin_sums.end()) return fail("cm_fadd_unknown");
      LinSum s = sa->second;
      s.terms.insert(s.terms.end(), sb->second.terms.begin(), sb->second.terms.end());
      check_and_tag_clip(m[1].str(), s);
      lin_sums[m[1].str()] = std::move(s);
    } else if (std::regex_match(l, m, re_fmad)) {
      std::string a = m[2].str(), b = m[3].str(), c = m[4].str();
      LinTerm t;
      auto sc = lin_sums.find(c);
      if (sc != lin_sums.end() && try_make_term(a, b, &t)) {
        LinSum s = sc->second;
        s.terms.push_back(t);
        check_and_tag_clip(m[1].str(), s);
        lin_sums[m[1].str()] = std::move(s);
      } else if ((b == "-1.000000e+00" || b == "1.000000e+00") &&
                 cull_vals.count(a) && cull_vals[a].tag == CullTag::ClipCoord && cull_vals[a].face == cur_face &&
                 cull_vals.count(c) && cull_vals[c].tag == CullTag::NegW && cull_vals[c].face == cur_face) {
        cull_vals[m[1].str()] = {CullTag::PlaneDiff, cur_face, cull_vals[a].vtx, cull_vals[a].comp};
      } else {
        return fail("cm_fmad_unknown");
      }
    } else if (std::regex_match(l, m, re_dot4)) {
      LinSum s;
      bool ok = true;
      for (int k = 0; k < 4; k++) {
        LinTerm t;
        if (!try_make_term(m[2 + k].str(), m[6 + k].str(), &t)) { ok = false; break; }
        s.terms.push_back(t);
      }
      if (!ok) return fail("cm_dot4_unknown");
      check_and_tag_clip(m[1].str(), s);
      lin_sums[m[1].str()] = std::move(s);
    } else if (std::regex_match(l, m, re_fsub_neg)) {
      auto it = cull_vals.find(m[2].str());
      if (it == cull_vals.end() || it->second.tag != CullTag::ClipCoord || it->second.face != cur_face)
        return fail("cm_fsub_unknown");
      cull_vals[m[1].str()] = {CullTag::NegW, cur_face, it->second.vtx, it->second.comp};
    } else if (std::regex_match(l, m, re_sat)) {
      auto it = cull_vals.find(m[2].str());
      if (it == cull_vals.end() || it->second.tag != CullTag::PlaneDiff || it->second.face != cur_face)
        return fail("cm_sat_unknown");
      cull_vals[m[1].str()] = {CullTag::SatPlane, cur_face, it->second.vtx, it->second.comp};
    } else if (std::regex_match(l, m, re_fcmp_zero)) {
      auto it = cull_vals.find(m[2].str());
      if (it == cull_vals.end() || it->second.tag != CullTag::SatProd || it->second.face != cur_face)
        return fail("cm_fcmp0_unknown");
      cull_vals[m[1].str()] = {CullTag::CmpBool, cur_face, -1, -1};
    } else if (std::regex_match(l, m, re_fcmp_vals)) {
      auto ca = cull_vals.find(m[2].str()), cb = cull_vals.find(m[3].str());
      if (ca == cull_vals.end() || cb == cull_vals.end() ||
          ca->second.face != cur_face || cb->second.face != cur_face ||
          !(ca->second.tag == CullTag::ClipCoord || ca->second.tag == CullTag::NegW) ||
          !(cb->second.tag == CullTag::ClipCoord || cb->second.tag == CullTag::NegW))
        return fail("cm_fcmpv_unknown");
      cull_vals[m[1].str()] = {CullTag::CmpBool, cur_face, -1, -1};
    } else if (std::regex_match(l, m, re_sext)) {
      auto it = cull_vals.find(m[2].str());
      if (it == cull_vals.end() || it->second.tag != CullTag::CmpBool || it->second.face != cur_face)
        return fail("cm_sext_unknown");
      cull_vals[m[1].str()] = {CullTag::MaskInt, cur_face, -1, -1};
    } else if (std::regex_match(l, m, re_bitop)) {
      auto ca = cull_vals.find(m[3].str()), cb = cull_vals.find(m[4].str());
      if (ca == cull_vals.end() || cb == cull_vals.end() ||
          ca->second.face != cur_face || cb->second.face != cur_face)
        return fail("cm_bitop_unknown");
      CullTag want_t = (m[2].str() == "i1") ? CullTag::CmpBool : CullTag::MaskInt;
      if (ca->second.tag != want_t || cb->second.tag != want_t) return fail("cm_bitop_tag");
      cull_vals[m[1].str()] = {want_t, cur_face, -1, -1};
    } else if (std::regex_match(l, m, re_icmp_zero)) {
      auto it = cull_vals.find(m[2].str());
      if (it == cull_vals.end() || it->second.tag != CullTag::MaskInt || it->second.face != cur_face)
        return fail("cm_icmp_unknown");
      cull_vals[m[1].str()] = {CullTag::CmpBool, cur_face, -1, -1};
    } else if (std::regex_match(l, m, re_phi_i1)) {
      // Short-circuit boolean merge (e.g. DXC `&&` in frustum cull): all non-constant incoming values must be CmpBool of cur_face.
      static const std::regex re_phi_in(R"(\[\s*([^,\]]+),\s*%[\w.]+\s*\])");
      std::string body = m[2].str();
      bool any_cmp = false;
      for (auto pit = std::sregex_iterator(body.begin(), body.end(), re_phi_in); pit != std::sregex_iterator(); ++pit) {
        std::string v = trim_ws((*pit)[1].str());
        if (v == "true" || v == "false") continue;
        auto cit = cull_vals.find(v);
        if (cit == cull_vals.end() || cit->second.tag != CullTag::CmpBool || cit->second.face != cur_face)
          return fail("cm_phi_unknown");
        any_cmp = true;
      }
      if (!any_cmp) return fail("cm_phi_empty");
      cull_vals[m[1].str()] = {CullTag::CmpBool, cur_face, -1, -1};
    } else if (std::regex_match(l, m, re_br_cond)) {
      if (cur_face >= 6 || faces[cur_face].emit_verts != 0) return fail("cm_br_state");
      auto it = cull_vals.find(m[1].str());
      if (it == cull_vals.end() || it->second.tag != CullTag::CmpBool || it->second.face != cur_face)
        return fail("cm_br_cond_unknown");
      if (seen_labels.count(m[2].str()) || seen_labels.count(m[3].str())) return fail("cm_br_backedge");
    } else if (std::regex_match(l, m, re_br_uncond)) {
      if (seen_labels.count(m[1].str())) return fail("cm_br_backedge");
      if (cur_face < 6 && faces[cur_face].emit_verts != 0 && !faces[cur_face].cut) return fail("cm_face_incomplete");
    } else if (std::regex_match(l, m, re_store_imm)) {
      if (cur_face >= 6) return fail("cm_store_imm_face");
      int sid = atoi(m[1].str().c_str()), row = atoi(m[2].str().c_str()),
          col = atoi(m[3].str().c_str()), val = atoi(m[4].str().c_str());
      if (sid != rtidx_out->sig_id || row != 0 || col != 0 || val != cur_face) return fail("cm_rtidx_val");
      FaceEmit &fe = faces[cur_face];
      if (fe.emit_verts >= 3 || fe.cut) return fail("cm_rtidx_vtx");
      fe.rtidx_stored[fe.emit_verts] = true;
    } else if (std::regex_match(l, m, re_store_val)) {
      if (cur_face >= 6) return fail("cm_store_val_face");
      int sid = atoi(m[1].str().c_str()), row = atoi(m[2].str().c_str()), col = atoi(m[3].str().c_str());
      FaceEmit &fe = faces[cur_face];
      if (fe.emit_verts >= 3 || fe.cut) return fail("cm_store_vtx");
      int v = fe.emit_verts;
      if (sid == svpos_out->sig_id) {
        if (m[4].str() != "float" || row != 0 || col < 0 || col > 3) return fail("cm_svpos_slot");
        auto sit = lin_sums.find(m[5].str());
        if (sit == lin_sums.end() || sit->second.terms.size() != 4) return fail("cm_svpos_not_lin");
        int psid = sit->second.terms[0].sid;
        const DxilSigElem *pin = in_by_id[psid];
        if (!pin || pin->comp_type != 9 || pin->rows != 1 || pin->cols != 4) return fail("cm_pos_in_type");
        if (fe.pos_sid >= 0 && fe.pos_sid != psid) return fail("cm_pos_sid_mismatch");
        fe.pos_sid = psid;
        // Classify row-vector vs col-vector linear form for component `col`:
        bool col_seen[4] = {};
        uint32_t regs_by_incol[4] = {};
        bool all_lane_eq_out = true, all_reg_eq = true, all_lane_eq_incol = true;
        uint32_t r0 = sit->second.terms[0].reg;
        for (const auto &t : sit->second.terms) {
          if (t.sid != psid || t.vtx != v || t.col < 0 || t.col > 3 || col_seen[t.col]) return fail("cm_svpos_terms");
          col_seen[t.col] = true;
          regs_by_incol[t.col] = t.reg;
          if (t.lane != col) all_lane_eq_out = false;
          if (t.reg != r0) all_reg_eq = false;
          if (t.lane != t.col) all_lane_eq_incol = false;
        }
        if (all_lane_eq_out) {
          if (!fe.mat_set) {
            fe.row_vec = true;
            for (int k = 0; k < 4; k++) fe.mat_regs[k] = regs_by_incol[k];
            fe.mat_set = true;
          } else {
            if (!fe.row_vec) return fail("cm_mat_kind_mix");
            for (int k = 0; k < 4; k++) if (fe.mat_regs[k] != regs_by_incol[k]) return fail("cm_mat_reg_mix");
          }
        } else if (all_reg_eq && all_lane_eq_incol) {
          if (!fe.mat_set) {
            fe.row_vec = false;
            for (int k = 0; k < 4; k++) fe.mat_regs[k] = UINT32_MAX;
            fe.mat_set = true;
          } else if (fe.row_vec) {
            return fail("cm_mat_kind_mix");
          }
          if (fe.mat_regs[col] != UINT32_MAX && fe.mat_regs[col] != r0) return fail("cm_mat_reg_col");
          fe.mat_regs[col] = r0;
        } else {
          return fail("cm_mat_layout");
        }
        fe.svpos_stored[v][col] = true;
      } else {
        auto oit = out_by_id.find(sid);
        if (oit == out_by_id.end() || sid == rtidx_out->sig_id) return fail("cm_store_unknown_sid");
        auto lit = loads.find(m[5].str());
        if (lit == loads.end()) return fail("cm_pt_not_load");
        const LoadIn &L = lit->second;
        if (L.ty != m[4].str() || L.row != row || L.col != col || L.vtx != v) return fail("cm_pt_mismatch");
        auto iit = in_by_id.find(L.sid);
        if (iit == in_by_id.end() || iit->second->comp_type != oit->second->comp_type ||
            iit->second->rows < oit->second->rows || iit->second->cols < oit->second->cols)
          return fail("cm_pt_in_compat");
        auto [sit_src, inserted] = out_src_in_sid.emplace(sid, L.sid);
        if (!inserted && sit_src->second != L.sid) return fail("cm_pt_src_change");
        if (!fe.pt_stores[v].emplace(sid, row, col).second) return fail("cm_pt_dup");
      }
    } else if (l == "call void @dx.op.emitStream(i32 97, i8 0)") {
      if (cur_face >= 6) return fail("cm_emit_face");
      FaceEmit &fe = faces[cur_face];
      if (!check_emit_vert_complete(fe, fe.emit_verts)) return fail("cm_emit_incomplete");
      fe.emit_verts++;
      total_emits++;
    } else if (l == "call void @dx.op.cutStream(i32 98, i8 0)") {
      if (cur_face >= 6) return fail("cm_cut_face");
      FaceEmit &fe = faces[cur_face];
      if (fe.emit_verts != 3 || fe.cut) return fail("cm_cut_bad");
      fe.cut = true;
      fe.seen = true;
      total_cuts++;
      cur_face++;
    } else if (l == "call void @dx.op.emitThenCutStream(i32 99, i8 0)") {
      if (cur_face >= 6) return fail("cm_emitcut_face");
      FaceEmit &fe = faces[cur_face];
      if (fe.emit_verts != 2 || fe.cut || !check_emit_vert_complete(fe, 2)) return fail("cm_emitcut_bad");
      fe.emit_verts = 3;
      fe.cut = true;
      fe.seen = true;
      total_emits++;
      total_cuts++;
      cur_face++;
    } else if (l == "ret void") {
      if (cur_face != 6) return fail("cm_ret_face");
      saw_ret = true;
    } else {
      return fail("cm_body_line:" + l.substr(0, 80));
    }
  }

  if (!saw_ret || cur_face != 6 || total_emits != 18 || total_cuts != 6) return fail("cm_counts");
  int pos_sid = faces[0].pos_sid;
  bool row_vec = faces[0].row_vec;
  uint32_t base_reg = faces[0].mat_regs[0];
  if (pos_sid < 0 || !faces[0].mat_set) return fail("cm_no_pos");
  if ((uint64_t)(base_reg + 24) * 16ull > (uint64_t)cb_sz) return fail("cm_cb_bounds");
  for (int f = 0; f < 6; f++) {
    const FaceEmit &fe = faces[f];
    if (!fe.seen || fe.emit_verts != 3 || !fe.cut || fe.pos_sid != pos_sid || fe.row_vec != row_vec)
      return fail("cm_face_mismatch");
    for (int k = 0; k < 4; k++)
      if (fe.mat_regs[k] != base_reg + (uint32_t)f * 4u + (uint32_t)k) return fail("cm_mat_stride");
    if (f > 0 && fe.pt_stores[0] != faces[0].pt_stores[0]) return fail("cm_pt_asym");
  }
  plan->passthrough.clear();
  plan->pos_copies.clear();
  for (const auto &o : gs_out) {
    if (o.sig_id == svpos_out->sig_id || o.sig_id == rtidx_out->sig_id) continue;
    auto sit_src = out_src_in_sid.find(o.sig_id);
    if (sit_src == out_src_in_sid.end()) return fail("cm_pt_unwritten");
    bool any = false;
    for (const auto &st : faces[0].pt_stores[0]) if (std::get<0>(st) == o.sig_id) { any = true; break; }
    if (!any) return fail("cm_pt_unwritten");
    if (sit_src->second == pos_sid) {
      if (o.comp_type != 9 || o.rows != 1 || o.cols < 1 || o.cols > 4) return fail("cm_pos_copy_shape");
      // Verify every component 0..cols-1 of this pos_copy output was stored.
      for (int c = 0; c < o.cols; c++)
        if (!faces[0].pt_stores[0].count({o.sig_id, 0, c})) return fail("cm_pos_copy_partial");
      plan->pos_copies.push_back(o);
    } else {
      const DxilSigElem *in_e = in_by_id[sit_src->second];
      if (!in_e || in_e->rows != o.rows || in_e->cols != o.cols || in_e->comp_type != o.comp_type)
        return fail("cm_pt_shape_mismatch");
      plan->passthrough.emplace_back(*in_e, o);
    }
  }

  plan->cb_range_id = (uint32_t)cb_rid;
  plan->cb_reg = (uint32_t)cb_rg;
  plan->cb_space = (uint32_t)cb_sp;
  plan->cb_size = (uint32_t)cb_sz;
  plan->base_reg = base_reg;
  plan->face_count = 6;
  plan->row_vec = row_vec;
  plan->pos_in = *in_by_id[pos_sid];
  plan->svpos_out = *svpos_out;
  plan->rtidx_out = *rtidx_out;
  return true;
}

thread_local const GsCubemapPlan *g_cm_plan = nullptr;
thread_local uint32_t g_cm_alt_space = 0;
thread_local bool g_cm_vs_matched = false;
thread_local std::string g_cm_vs_why;

int rewrite_vs_for_cubemap_gs(std::string &ir, std::string &) {
  g_cm_vs_matched = false;
  g_cm_vs_why.clear();
  auto vfail = [&](const std::string &r) -> int { g_cm_vs_why = r; return 0; };
  const GsCubemapPlan *plan = g_cm_plan;
  if (!plan) return vfail("cm_no_plan");
  auto lines = split_lines(ir);
  MdTable md = parse_md_table(lines);

  auto sm_it = md.named.find("dx.shaderModel");
  if (sm_it == md.named.end()) return vfail("cm_vs_no_sm");
  auto sm_refs = split_md_fields(sm_it->second);
  int sm_id = -1;
  if (sm_refs.size() != 1 || !parse_md_ref(sm_refs[0], &sm_id) || !md.nodes.count(sm_id)) return vfail("cm_vs_bad_sm");
  auto sm_f = split_md_fields(md.nodes[sm_id]);
  std::string stage;
  if (sm_f.empty() || !parse_md_str(sm_f[0], &stage) || stage != "vs") return vfail("cm_vs_not_vs");

  auto ep_it = md.named.find("dx.entryPoints");
  if (ep_it == md.named.end()) return vfail("cm_vs_no_ep");
  auto ep_refs = split_md_fields(ep_it->second);
  int ep_id = -1;
  if (ep_refs.size() != 1 || !parse_md_ref(ep_refs[0], &ep_id) || !md.nodes.count(ep_id)) return vfail("cm_vs_bad_ep");
  auto ep = split_md_fields(md.nodes[ep_id]);
  if (ep.size() != 5) return vfail("cm_vs_ep_len");
  int sigs_id = -1;
  if (!parse_md_ref(ep[2], &sigs_id) || !md.nodes.count(sigs_id)) return vfail("cm_vs_bad_sigs");
  auto sigs = split_md_fields(md.nodes[sigs_id]);
  if (sigs.size() != 3 || sigs[1] == "null") return vfail("cm_vs_no_out");
  int in_id = -1, out_id = -1;
  std::vector<DxilSigElem> vs_in, vs_out;
  if (sigs[0] != "null") {
    if (!parse_md_ref(sigs[0], &in_id) || !parse_sig_list(md, in_id, &vs_in)) return vfail("cm_vs_parse_in");
  }
  if (!parse_md_ref(sigs[1], &out_id) || !parse_sig_list(md, out_id, &vs_out)) return vfail("cm_vs_parse_out");

  // Record existing SV_InstanceID (if any, rewritten via udiv 6); reject if VS already writes SV_Position/SV_RenderTargetArrayIndex.
  int max_in_sid = -1, max_in_row = -1, existing_inst_sid = -1;
  for (const auto &v : vs_in) {
    if (v.sem_kind == 2) {
      if (existing_inst_sid >= 0) return vfail("cm_vs_dup_instid");
      existing_inst_sid = v.sig_id;
    }
    if (v.sig_id > max_in_sid) max_in_sid = v.sig_id;
    if (v.start_row >= 0 && v.start_row + v.rows - 1 > max_in_row) max_in_row = v.start_row + v.rows - 1;
  }
  for (const auto &v : vs_out) {
    if (v.sem_kind == 3 || v.sem_kind == 4) return vfail("cm_vs_has_svpos_or_rtidx");
  }

  // Match pos_in and every pass-through element in VS output signature.
  auto find_vs_out = [&](const DxilSigElem &g) -> int {
    for (size_t i = 0; i < vs_out.size(); i++) {
      const auto &v = vs_out[i];
      if (v.sem_kind == g.sem_kind && ci_eq(v.name, g.name) && v.sem_indices == g.sem_indices &&
          v.comp_type == g.comp_type && v.rows == g.rows && v.cols == g.cols)
        return (int)i;
    }
    return -1;
  };
  int vs_pos_idx = find_vs_out(plan->pos_in);
  if (vs_pos_idx < 0) return vfail("cm_vs_missing_pos");
  const int vs_pos_sid = vs_out[vs_pos_idx].sig_id;

  std::map<int, const DxilSigElem *> vs_pt_gs_out; // vs_out index -> gs_out elem
  for (const auto &[gin, gout] : plan->passthrough) {
    int vi = find_vs_out(gin);
    if (vi < 0) return vfail("cm_vs_missing_pt:" + gin.name);
    vs_pt_gs_out[vi] = &gout;
  }
  std::set<int> dropped_sids;
  for (size_t i = 0; i < vs_out.size(); i++) {
    if ((int)i != vs_pos_idx && !vs_pt_gs_out.count((int)i)) dropped_sids.insert(vs_out[i].sig_id);
  }
  // Renumber kept VS output elements densely 0..K-1, then pos_copies, then SV_RenderTargetArrayIndex.
  std::map<int, int> out_sid_remap;
  int next_out_sid = 0;
  for (size_t i = 0; i < vs_out.size(); i++) {
    if (!dropped_sids.count(vs_out[i].sig_id)) out_sid_remap[vs_out[i].sig_id] = next_out_sid++;
  }
  const int new_pos_sid = out_sid_remap[vs_pos_sid];
  std::vector<int> pos_copy_sids;
  pos_copy_sids.reserve(plan->pos_copies.size());
  for (size_t k = 0; k < plan->pos_copies.size(); k++) pos_copy_sids.push_back(next_out_sid++);
  const int rtidx_sid = next_out_sid;

  // Locate single function body and single `ret void`, plus all 4 pos_in stores in the ret basic block.
  size_t def_line = std::string::npos, end_line = std::string::npos, ret_line = std::string::npos;
  int def_count = 0, ret_count = 0;
  for (size_t i = 0; i < lines.size(); i++) {
    std::string l = trim_ws(lines[i]);
    if (l.rfind("define ", 0) == 0) {
      def_count++;
      def_line = i;
    } else if (def_line != std::string::npos && end_line == std::string::npos && l == "}") {
      end_line = i;
    } else if (def_line != std::string::npos && end_line == std::string::npos && l == "ret void") {
      ret_count++;
      ret_line = i;
    }
  }
  if (def_count != 1 || ret_count != 1 || ret_line == std::string::npos) return vfail("cm_vs_ret_count");

  size_t bb_start = ret_line;
  while (bb_start > def_line + 1) {
    std::string t = trim_ws(lines[bb_start - 1]);
    if (size_t semi = t.find(';'); semi != std::string::npos) t = trim_ws(t.substr(0, semi));
    if (!t.empty() && t.back() == ':') break;
    bb_start--;
  }

  static const std::regex re_vs_store_any(
      R"(^call void @dx\.op\.storeOutput\.([a-z0-9]+)\(i32 5, i32 (\d+), i32 (\d+), i8 (\d+), ([a-z0-9]+) ([^)]+)\)$)");
  static const std::regex re_vs_load_inst(
      R"(^(%[\w.]+) = call i32 @dx\.op\.loadInput\.i32\(i32 4, i32 (\d+), i32 0, i8 0, i32 undef\)$)");
  std::string pos_val[4];
  bool pos_seen[4] = {};
  std::set<size_t> remove_lines;
  std::map<size_t, std::string> rewrite_lines;
  for (size_t i = def_line + 1; i < end_line; i++) {
    std::string l = lines[i];
    if (size_t semi = l.find(';'); semi != std::string::npos) l.resize(semi);
    l = trim_ws(l);
    std::smatch m;
    if (existing_inst_sid >= 0 && std::regex_match(l, m, re_vs_load_inst) &&
        atoi(m[2].str().c_str()) == existing_inst_sid) {
      std::string raw_var = "%d3dmtl_cm_raw_" + std::to_string(i);
      rewrite_lines[i] = "  " + raw_var + " = call i32 @dx.op.loadInput.i32(i32 4, i32 " +
                         std::to_string(existing_inst_sid) + ", i32 0, i8 0, i32 undef)\n  " +
                         m[1].str() + " = udiv i32 " + raw_var + ", 6";
      continue;
    }
    if (!std::regex_match(l, m, re_vs_store_any)) continue;
    int sid = atoi(m[2].str().c_str()), row = atoi(m[3].str().c_str()), col = atoi(m[4].str().c_str());
    if (sid == vs_pos_sid) {
      if (i < bb_start || i > ret_line || row != 0 || col < 0 || col > 3 || m[5].str() != "float" || pos_seen[col])
        return vfail("cm_vs_pos_store");
      pos_seen[col] = true;
      pos_val[col] = trim_ws(m[6].str());
      remove_lines.insert(i);
    } else if (dropped_sids.count(sid)) {
      remove_lines.insert(i);
    } else if (auto rit = out_sid_remap.find(sid); rit != out_sid_remap.end() && rit->second != sid) {
      rewrite_lines[i] = "  call void @dx.op.storeOutput." + m[1].str() + "(i32 5, i32 " +
                         std::to_string(rit->second) + ", i32 " + m[3].str() + ", i8 " + m[4].str() +
                         ", " + m[5].str() + " " + trim_ws(m[6].str()) + ")";
    }
  }
  for (int c = 0; c < 4; c++) if (!pos_seen[c]) return vfail("cm_vs_pos_missing_col");

  // Find or allocate CBV range_id for (plan->cb_reg, g_cm_alt_space).
  int existing_res_id = -1;
  std::string srv_slot = "null", uav_slot = "null", cbv_slot = "null", smp_slot = "null";
  std::vector<std::string> existing_cb_refs;
  int max_cb_rid = -1;
  int reuse_cb_rid = -1;
  if (ep[3] != "null") {
    if (!parse_md_ref(ep[3], &existing_res_id) || !md.nodes.count(existing_res_id)) return vfail("cm_vs_bad_res");
    auto rf = split_md_fields(md.nodes[existing_res_id]);
    if (rf.size() != 4) return vfail("cm_vs_res_len");
    srv_slot = rf[0]; uav_slot = rf[1]; cbv_slot = rf[2]; smp_slot = rf[3];
    if (cbv_slot != "null") {
      int cbl_id = -1;
      if (!parse_md_ref(cbv_slot, &cbl_id) || !md.nodes.count(cbl_id)) return vfail("cm_vs_cbl_ref");
      existing_cb_refs = split_md_fields(md.nodes[cbl_id]);
      for (const std::string &cr : existing_cb_refs) {
        int cid = -1;
        if (!parse_md_ref(cr, &cid) || !md.nodes.count(cid)) return vfail("cm_vs_cb_ref");
        auto cf = split_md_fields(md.nodes[cid]);
        if (cf.size() < 7) return vfail("cm_vs_cb_fields");
        int64_t rid = -1, sp = -1, rg = -1, cnt = -1, sz = -1;
        if (!parse_md_int(cf[0], "i32", &rid) || !parse_md_int(cf[3], "i32", &sp) ||
            !parse_md_int(cf[4], "i32", &rg) || !parse_md_int(cf[5], "i32", &cnt) ||
            !parse_md_int(cf[6], "i32", &sz))
          return vfail("cm_vs_cb_ints");
        if (rid > max_cb_rid) max_cb_rid = (int)rid;
        if ((uint32_t)sp == g_cm_alt_space && plan->cb_reg >= (uint32_t)rg &&
            (uint64_t)(plan->cb_reg - (uint32_t)rg) < (uint64_t)cnt) {
          if ((uint32_t)sz < plan->cb_size) return vfail("cm_vs_cb_too_small");
          reuse_cb_rid = (int)rid;
        }
      }
    }
  }
  const int use_cb_rid = (reuse_cb_rid >= 0) ? reuse_cb_rid : (max_cb_rid + 1);
  const int inst_sid = (existing_inst_sid >= 0) ? existing_inst_sid : (max_in_sid + 1);
  const int inst_row = max_in_row + 1;

  // Build fresh metadata nodes.
  int next_id = md.max_id + 1;
  std::vector<std::string> extra;
  auto get_idx_md = [&](const std::vector<int> &indices) -> int {
    std::string want;
    for (size_t k = 0; k < indices.size(); k++) {
      if (k) want += ", ";
      want += "i32 " + std::to_string(indices[k]);
    }
    for (const auto &[id, content] : md.nodes)
      if (trim_ws(content) == want) return id;
    int id = next_id++;
    extra.push_back("!" + std::to_string(id) + " = !{" + want + "}");
    md.nodes[id] = want;
    return id;
  };
  const int zero_idx_md = get_idx_md({0});

  // Input signature: reuse as-is if SV_InstanceID already exists, else append SV_InstanceID.
  std::string new_in_ref = sigs[0];
  if (existing_inst_sid < 0) {
    int inst_elem_md = next_id++;
    extra.push_back("!" + std::to_string(inst_elem_md) + " = !{i32 " + std::to_string(inst_sid) +
                    ", !\"SV_InstanceID\", i8 5, i8 2, !" + std::to_string(zero_idx_md) +
                    ", i8 0, i32 1, i8 1, i32 " + std::to_string(inst_row) + ", i8 0, null}");
    std::string new_in_elems;
    for (size_t i = 0; i < vs_in.size(); i++) {
      if (i) new_in_elems += ", ";
      new_in_elems += "!" + std::to_string(vs_in[i].md_id);
    }
    if (!new_in_elems.empty()) new_in_elems += ", ";
    new_in_elems += "!" + std::to_string(inst_elem_md);
    int new_in_list = next_id++;
    extra.push_back("!" + std::to_string(new_in_list) + " = !{" + new_in_elems + "}");
    new_in_ref = "!" + std::to_string(new_in_list);
  }

  // Output signature: pass-through outputs (using GS output rows/cols) + SV_Position + pos_copies + SV_RenderTargetArrayIndex.
  std::string new_out_elems;
  auto append_out = [&](int md_id) {
    if (!new_out_elems.empty()) new_out_elems += ", ";
    new_out_elems += "!" + std::to_string(md_id);
  };
  for (size_t vi = 0; vi < vs_out.size(); vi++) {
    const auto &v = vs_out[vi];
    if ((int)vi == vs_pos_idx) {
      int pos_md = next_id++;
      extra.push_back("!" + std::to_string(pos_md) + " = !{i32 " + std::to_string(new_pos_sid) +
                      ", !\"SV_Position\", i8 9, i8 3, !" + std::to_string(zero_idx_md) +
                      ", i8 " + std::to_string(plan->svpos_out.interp) + ", i32 1, i8 4, i32 " +
                      std::to_string(plan->svpos_out.start_row) + ", i8 " +
                      std::to_string(plan->svpos_out.start_col) + ", null}");
      append_out(pos_md);
    } else if (auto pit = vs_pt_gs_out.find((int)vi); pit != vs_pt_gs_out.end()) {
      const DxilSigElem *go = pit->second;
      const int nsid = out_sid_remap[v.sig_id];
      if (nsid == v.sig_id && ci_eq(v.name, go->name) && v.sem_indices == go->sem_indices &&
          v.start_row == go->start_row && v.start_col == go->start_col && v.interp == go->interp) {
        append_out(v.md_id);
      } else {
        int idx_md = (v.sem_indices == go->sem_indices) ? v.idx_md_id : get_idx_md(go->sem_indices);
        int pt_md = next_id++;
        extra.push_back("!" + std::to_string(pt_md) + " = !{i32 " + std::to_string(nsid) + ", !\"" + go->name +
                        "\", i8 " + std::to_string(go->comp_type) + ", i8 " + std::to_string(go->sem_kind) +
                        ", !" + std::to_string(idx_md) + ", i8 " + std::to_string(go->interp) +
                        ", i32 " + std::to_string(go->rows) + ", i8 " + std::to_string(go->cols) +
                        ", i32 " + std::to_string(go->start_row) + ", i8 " + std::to_string(go->start_col) +
                        ", " + v.ext_field + "}");
        append_out(pt_md);
      }
    }
  }
  for (size_t k = 0; k < plan->pos_copies.size(); k++) {
    const DxilSigElem &pc = plan->pos_copies[k];
    int idx_md = get_idx_md(pc.sem_indices);
    int pc_md = next_id++;
    extra.push_back("!" + std::to_string(pc_md) + " = !{i32 " + std::to_string(pos_copy_sids[k]) + ", !\"" + pc.name +
                    "\", i8 9, i8 " + std::to_string(pc.sem_kind) + ", !" + std::to_string(idx_md) +
                    ", i8 " + std::to_string(pc.interp) + ", i32 1, i8 " + std::to_string(pc.cols) +
                    ", i32 " + std::to_string(pc.start_row) + ", i8 " + std::to_string(pc.start_col) + ", null}");
    append_out(pc_md);
  }
  int rtidx_md = next_id++;
  extra.push_back("!" + std::to_string(rtidx_md) + " = !{i32 " + std::to_string(rtidx_sid) +
                  ", !\"SV_RenderTargetArrayIndex\", i8 " + std::to_string(plan->rtidx_out.comp_type) +
                  ", i8 4, !" + std::to_string(zero_idx_md) + ", i8 " + std::to_string(plan->rtidx_out.interp) +
                  ", i32 1, i8 1, i32 " + std::to_string(plan->rtidx_out.start_row) + ", i8 " +
                  std::to_string(plan->rtidx_out.start_col) + ", null}");
  append_out(rtidx_md);

  int new_out_list = next_id++;
  extra.push_back("!" + std::to_string(new_out_list) + " = !{" + new_out_elems + "}");
  int new_sigs = next_id++;
  extra.push_back("!" + std::to_string(new_sigs) + " = !{" + new_in_ref + ", !" +
                  std::to_string(new_out_list) + ", " + sigs[2] + "}");

  // Resources metadata: append GS CB if not already present.
  std::string new_res_ref = ep[3];
  std::string cb_ty_name = "%dx.types.d3dmtl_cb_" + std::to_string(plan->cb_size);
  const bool use_addrspace2 = ir.find("addrspace(2)* undef") != std::string::npos;
  const std::string cb_ptr_suffix = use_addrspace2 ? " addrspace(2)* undef" : "* undef";
  bool need_cb_type = false;
  if (reuse_cb_rid < 0) {
    need_cb_type = true;
    int new_cb_md = next_id++;
    extra.push_back("!" + std::to_string(new_cb_md) + " = !{i32 " + std::to_string(use_cb_rid) + ", " +
                    cb_ty_name + cb_ptr_suffix + ", !\"D3DMTL_GS_CB\", i32 " + std::to_string(g_cm_alt_space) +
                    ", i32 " + std::to_string(plan->cb_reg) + ", i32 1, i32 " + std::to_string(plan->cb_size) +
                    ", null}");
    std::string cbl_joined;
    for (const std::string &cr : existing_cb_refs) {
      if (!cbl_joined.empty()) cbl_joined += ", ";
      cbl_joined += cr;
    }
    if (!cbl_joined.empty()) cbl_joined += ", ";
    cbl_joined += "!" + std::to_string(new_cb_md);
    int new_cbl = next_id++;
    extra.push_back("!" + std::to_string(new_cbl) + " = !{" + cbl_joined + "}");
    int new_res_id = next_id++;
    extra.push_back("!" + std::to_string(new_res_id) + " = !{" + srv_slot + ", " + uav_slot + ", !" +
                    std::to_string(new_cbl) + ", " + smp_slot + "}");
    new_res_ref = "!" + std::to_string(new_res_id);
  }

  // Set SFI0 bit 0x200 (512: VPAndRTArrayIndexFromAnyShaderFeedingRasterizer).
  constexpr int64_t kFlagVpRtArrayIdx = 512;
  int new_props = next_id++;
  if (ep[4] == "null") {
    extra.push_back("!" + std::to_string(new_props) + " = !{i32 0, i64 512}");
  } else {
    int old_props_id = -1;
    if (!parse_md_ref(ep[4], &old_props_id) || !md.nodes.count(old_props_id)) return vfail("cm_vs_bad_props");
    auto pf = split_md_fields(md.nodes[old_props_id]);
    if (pf.size() & 1) return vfail("cm_vs_props_odd");
    bool patched = false;
    for (size_t i = 0; i < pf.size(); i += 2) {
      int64_t tag = -1, fl = 0;
      if (parse_md_int(pf[i], "i32", &tag) && tag == 0 && parse_md_int(pf[i + 1], "i64", &fl)) {
        pf[i + 1] = "i64 " + std::to_string(fl | kFlagVpRtArrayIdx);
        patched = true;
        break;
      }
    }
    if (!patched) pf.insert(pf.begin(), {"i32 0", "i64 512"});
    std::string joined;
    for (size_t i = 0; i < pf.size(); i++) { if (i) joined += ", "; joined += pf[i]; }
    extra.push_back("!" + std::to_string(new_props) + " = !{" + joined + "}");
  }

  // Generate projection epilogue right before `ret void`.
  std::string epi;
  epi += "  %d3dmtl_cm_iid = call i32 @dx.op.loadInput.i32(i32 4, i32 " + std::to_string(inst_sid) + ", i32 0, i8 0, i32 undef)\n";
  epi += "  %d3dmtl_cm_face = urem i32 %d3dmtl_cm_iid, 6\n";
  epi += "  %d3dmtl_cm_f4 = shl i32 %d3dmtl_cm_face, 2\n";
  for (int k = 0; k < 4; k++)
    epi += "  %d3dmtl_cm_r" + std::to_string(k) + " = add i32 %d3dmtl_cm_f4, " + std::to_string(plan->base_reg + (uint32_t)k) + "\n";
  epi += "  %d3dmtl_cm_cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " + std::to_string(use_cb_rid) +
         ", i32 " + std::to_string(plan->cb_reg) + ", i1 false)\n";
  for (int k = 0; k < 4; k++) {
    epi += "  %d3dmtl_cm_m" + std::to_string(k) + " = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle %d3dmtl_cm_cb, i32 %d3dmtl_cm_r" + std::to_string(k) + ")\n";
    for (int l = 0; l < 4; l++)
      epi += "  %d3dmtl_cm_m" + std::to_string(k) + "_" + std::to_string(l) + " = extractvalue %dx.types.CBufRet.f32 %d3dmtl_cm_m" + std::to_string(k) + ", " + std::to_string(l) + "\n";
  }
  for (int c = 0; c < 4; c++) {
    // Match GS FMA order: ((py * m1) + px * m0) + pz * m2 + pw * m3
    auto mref = [&](int row_k, int col_c) -> std::string {
      return plan->row_vec ? ("%d3dmtl_cm_m" + std::to_string(row_k) + "_" + std::to_string(col_c))
                           : ("%d3dmtl_cm_m" + std::to_string(col_c) + "_" + std::to_string(row_k));
    };
    std::string cs = std::to_string(c);
    epi += "  %d3dmtl_cm_t0_" + cs + " = fmul fast float " + mref(1, c) + ", " + pos_val[1] + "\n";
    epi += "  %d3dmtl_cm_t1_" + cs + " = call float @dx.op.tertiary.f32(i32 46, float " + pos_val[0] + ", float " + mref(0, c) + ", float %d3dmtl_cm_t0_" + cs + ")\n";
    epi += "  %d3dmtl_cm_t2_" + cs + " = call float @dx.op.tertiary.f32(i32 46, float " + pos_val[2] + ", float " + mref(2, c) + ", float %d3dmtl_cm_t1_" + cs + ")\n";
    epi += "  %d3dmtl_cm_o" + cs + " = call float @dx.op.tertiary.f32(i32 46, float " + pos_val[3] + ", float " + mref(3, c) + ", float %d3dmtl_cm_t2_" + cs + ")\n";
    epi += "  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(new_pos_sid) + ", i32 0, i8 " + cs + ", float %d3dmtl_cm_o" + cs + ")\n";
  }
  for (size_t k = 0; k < plan->pos_copies.size(); k++) {
    for (int c = 0; c < plan->pos_copies[k].cols; c++) {
      epi += "  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_copy_sids[k]) +
             ", i32 0, i8 " + std::to_string(c) + ", float " + pos_val[c] + ")\n";
    }
  }
  epi += "  call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(rtidx_sid) + ", i32 0, i8 0, i32 %d3dmtl_cm_face)\n";

  // Patch !dx.entryPoints and !dx.resources lines.
  lines[md.node_line[ep_id]] = "!" + std::to_string(ep_id) + " = !{" + ep[0] + ", " + ep[1] + ", !" +
                               std::to_string(new_sigs) + ", " + new_res_ref + ", !" + std::to_string(new_props) + "}";
  bool updated_dx_res = false;
  if (reuse_cb_rid < 0) {
    for (std::string &ln : lines) {
      if (trim_ws(ln).rfind("!dx.resources = !{", 0) == 0) {
        ln = "!dx.resources = !{" + new_res_ref + "}";
        updated_dx_res = true;
        break;
      }
    }
  }

  std::string text;
  text.reserve(ir.size() + epi.size() + 1024);
  for (size_t i = 0; i < lines.size(); i++) {
    if (remove_lines.count(i)) continue;
    // Drop stale !dx.viewIdState since input/output signature counts changed (optional in DXIL 1.0).
    if (trim_ws(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    if (i == ret_line) text += epi;
    if (auto rw = rewrite_lines.find(i); rw != rewrite_lines.end()) text += rw->second;
    else text += lines[i];
    if (i + 1 < lines.size()) text += '\n';
  }
  if (!text.empty() && text.back() != '\n') text += '\n';
  if (reuse_cb_rid < 0 && !updated_dx_res) {
    size_t ep_pos = text.find("!dx.entryPoints = ");
    if (ep_pos != std::string::npos) text.insert(ep_pos, "!dx.resources = !{" + new_res_ref + "}\n");
    else text += "!dx.resources = !{" + new_res_ref + "}\n";
  }
  for (const std::string &e : extra) { text += e; text += '\n'; }

  // Ensure needed DXIL struct types are declared before `define `.
  auto ensure_type = [&](const std::string &name, const std::string &decl) {
    if (text.find(name + " = type ") != std::string::npos) return;
    size_t at = text.find("\ndefine ");
    if (at == std::string::npos) at = text.find("define ");
    if (at != std::string::npos) text.insert(at == 0 ? 0 : at + 1, decl + "\n");
  };
  ensure_type("%dx.types.Handle", "%dx.types.Handle = type { i8* }");
  ensure_type("%dx.types.CBufRet.f32", "%dx.types.CBufRet.f32 = type { float, float, float, float }");
  if (need_cb_type) ensure_type(cb_ty_name, cb_ty_name + " = type { [" + std::to_string(plan->cb_size) + " x i8] }");

  // Ensure needed @dx.op.* declarations + attributes are present.
  int max_attr = 10;
  static const std::regex attr_re(R"(attributes #(\d+) =)");
  for (auto it = std::sregex_iterator(text.begin(), text.end(), attr_re); it != std::sregex_iterator(); ++it)
    max_attr = std::max(max_attr, std::stoi((*it)[1]));
  const std::string a_rw = "#" + std::to_string(max_attr + 1);
  const std::string a_ro = "#" + std::to_string(max_attr + 2);
  const std::string a_rn = "#" + std::to_string(max_attr + 3);
  bool need_rw = false, need_ro = false, need_rn = false;
  std::string decls;
  auto ensure_decl = [&](const char *needle, const std::string &line, bool &flag, const std::string &attr) {
    if (text.find(needle) == std::string::npos) { decls += line + " " + attr + "\n"; flag = true; }
  };
  ensure_decl("declare i32 @dx.op.loadInput.i32(", "declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32)", need_rn, a_rn);
  ensure_decl("declare %dx.types.Handle @dx.op.createHandle(", "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1)", need_ro, a_ro);
  ensure_decl("declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(", "declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32)", need_ro, a_ro);
  ensure_decl("declare float @dx.op.tertiary.f32(", "declare float @dx.op.tertiary.f32(i32, float, float, float)", need_rn, a_rn);
  ensure_decl("declare void @dx.op.storeOutput.f32(", "declare void @dx.op.storeOutput.f32(i32, i32, i32, i8, float)", need_rw, a_rw);
  ensure_decl("declare void @dx.op.storeOutput.i32(", "declare void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32)", need_rw, a_rw);
  if (!decls.empty()) {
    std::string attrs;
    if (need_rw) attrs += "attributes " + a_rw + " = { nounwind }\n";
    if (need_ro) attrs += "attributes " + a_ro + " = { nounwind readonly }\n";
    if (need_rn) attrs += "attributes " + a_rn + " = { nounwind readnone }\n";
    size_t at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at == std::string::npos) return vfail("cm_vs_no_attr_pos");
    text.insert(at + 1, decls + attrs);
  }

  g_cm_vs_matched = true;
  ir = std::move(text);
  return 6;
}

} // namespace

bool dxil_disassemble(const void *code, size_t size, std::string *out);

// D3D12MTL_GS_COLLAPSE=0 turns it off; needs libdxcompiler.dylib.
bool gs_passthrough_collapse_enabled() {
  static const bool on = env_flag_on("D3D12MTL_GS_COLLAPSE") && dxc().library;
  return on;
}

// D3D12MTL_GS_CUBEMAP_COLLAPSE=0 turns it off; requires gs_passthrough_collapse_enabled().
bool gs_cubemap_collapse_enabled() {
  static const bool on = env_flag_on("D3D12MTL_GS_CUBEMAP_COLLAPSE") && gs_passthrough_collapse_enabled();
  return on;
}

bool dxil_peek_cubemap_gs_cb(const void *gs_code, size_t gs_size, uint32_t *cb_reg, uint32_t *cb_space, uint32_t *face_count) {
  if (!gs_code || !gs_size) return false;
  std::string gs_ir;
  if (!dxil_disassemble(gs_code, gs_size, &gs_ir)) return false;
  while (!gs_ir.empty() && gs_ir.back() == 0) gs_ir.pop_back();
  GsCubemapPlan plan;
  if (!analyze_cubemap_gs(gs_ir, &plan, nullptr)) return false;
  if (cb_reg) *cb_reg = plan.cb_reg;
  if (cb_space) *cb_space = plan.cb_space;
  if (face_count) *face_count = plan.face_count;
  return true;
}

bool dxil_collapse_cubemap_gs(const void *vs_code, size_t vs_size, const void *gs_code, size_t gs_size,
                              uint32_t alt_cb_space, std::vector<uint8_t> *out_vs, uint32_t *out_inst_mult, std::string &err) {
  err.clear();
  if (!vs_code || !vs_size || !gs_code || !gs_size || !out_vs) return false;
  std::string gs_ir;
  if (!dxil_disassemble(gs_code, gs_size, &gs_ir)) { err = "cm_gs_disasm"; return false; }
  while (!gs_ir.empty() && gs_ir.back() == 0) gs_ir.pop_back();
  GsCubemapPlan plan;
  std::string gs_why;
  if (!analyze_cubemap_gs(gs_ir, &plan, &gs_why)) { err = gs_why; return false; }
  g_cm_plan = &plan;
  g_cm_alt_space = alt_cb_space;
  g_cm_vs_matched = false;
  g_cm_vs_why.clear();
  int replaced = 0;
  std::string xerr;
  bool ok = transform(vs_code, vs_size, out_vs, &replaced, xerr, rewrite_vs_for_cubemap_gs, "D3D12MTL_DUMP_GS_CM_IR");
  bool matched = g_cm_vs_matched;
  std::string vs_why = g_cm_vs_why;
  g_cm_plan = nullptr;
  g_cm_vs_matched = false;
  g_cm_vs_why.clear();
  if (!matched) { err = "cm_vs:" + vs_why; return false; }
  if (!ok || replaced <= 0) { err = "cm_xform:" + xerr; return false; }
  if (out_inst_mult) *out_inst_mult = plan.face_count;
  return true;
}

bool dxil_collapse_passthrough_gs(const void *vs_code, size_t vs_size, const void *gs_code, size_t gs_size,
                                  std::vector<uint8_t> *out_vs, std::string &err) {
  err.clear();
  if (!vs_code || !vs_size || !gs_code || !gs_size || !out_vs) return false;
  std::string gs_ir;
  if (!dxil_disassemble(gs_code, gs_size, &gs_ir)) return false;
  GsPassthroughPlan plan;
  if (!analyze_passthrough_gs(gs_ir, &plan, nullptr)) return false;
  g_gs_plan = &plan;
  g_gs_vs_matched = false;
  g_gs_vs_why.clear();
  int replaced = 0;
  std::string xerr;
  bool ok = transform(vs_code, vs_size, out_vs, &replaced, xerr, rewrite_vs_for_passthrough_gs, "D3D12MTL_DUMP_GS_COLLAPSE_IR");
  bool matched = g_gs_vs_matched;
  g_gs_plan = nullptr;
  g_gs_vs_matched = false;
  g_gs_vs_why.clear();
  if (!matched) return false;
  if (!ok) { err = xerr; return false; }
  if (replaced == 0) out_vs->assign((const uint8_t *)vs_code, (const uint8_t *)vs_code + vs_size);
  return true;
}

// D3D12MTL_PS_RETURN_DISCARD=0 turns it off; it needs libdxcompiler.dylib.
bool ps_return_fix() {
  static const bool on = !(getenv("D3D12MTL_PS_RETURN_DISCARD") && *getenv("D3D12MTL_PS_RETURN_DISCARD") == '0') && dxc().library;
  return on;
}

bool dxil_ps_returns_to_discards(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err) {
  return transform(code, size, out, replaced, err, rewrite_ps_returns, "D3D12MTL_DUMP_RET_IR");
}

// D3D12MTL_VSM_EARLYZ=0 turns it off (default on); needs libdxcompiler.dylib.
bool vsm_earlyz_enabled() {
  static const bool on = env_flag_on("D3D12MTL_VSM_EARLYZ") && dxc().library;
  return on;
}

bool dxil_vsm_earlyz(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err) {
  return transform(code, size, out, replaced, err, rewrite_vsm_earlyz, "D3D12MTL_DUMP_VEZ_IR");
}

// Fast PSV0 pre-filter: true only when the DXIL container declares a Texture2D (kind 2) or
// Texture2DArray (kind 7) UAV (type 6 = UAVTyped), avoiding disassembly on ~99% of shaders.
bool dxil_uses_tex_uav(const void *code, size_t size) {
  return dxil_rs_uses_tex_uav(code, size);
}

struct SoPatchArgs {
  const d3dmtl_so_entry *entries = nullptr;
  uint32_t num_entries = 0;
  const uint32_t *strides = nullptr;
  bool no_raster = true;
  uint32_t *out_strides = nullptr;
  uint32_t *out_max_verts = nullptr;
};
thread_local const SoPatchArgs *g_so_args = nullptr;

// Returns true when `gs_code` is a trivial 1-to-1 point passthrough GS (typical of D3D11
// CreateGeometryShaderWithStreamOutput / FXC ConstructGSWithSO): point input, maxvertexcount(1),
// single basic block copying vtx=0 inputs straight to identical-semantic outputs with 1 emitStream(0).
bool dxil_is_passthrough_point_gs(const void *vs_code, size_t vs_size, const void *gs_code, size_t gs_size) {
  if (!vs_code || !vs_size || !gs_code || !gs_size) return false;
  std::string gs_ir, vs_ir;
  if (!dxil_disassemble(gs_code, gs_size, &gs_ir) || !dxil_disassemble(vs_code, vs_size, &vs_ir)) return false;
  while (!gs_ir.empty() && gs_ir.back() == 0) gs_ir.pop_back();
  while (!vs_ir.empty() && vs_ir.back() == 0) vs_ir.pop_back();

  auto glines = split_lines(gs_ir);
  MdTable gmd = parse_md_table(glines);
  auto sm_it = gmd.named.find("dx.shaderModel");
  if (sm_it == gmd.named.end()) return false;
  auto sm_refs = split_md_fields(sm_it->second);
  int sm_id = -1;
  if (sm_refs.size() != 1 || !parse_md_ref(sm_refs[0], &sm_id) || !gmd.nodes.count(sm_id)) return false;
  auto sm_f = split_md_fields(gmd.nodes[sm_id]);
  std::string stage;
  if (sm_f.empty() || !parse_md_str(sm_f[0], &stage) || stage != "gs") return false;

  auto ep_it = gmd.named.find("dx.entryPoints");
  if (ep_it == gmd.named.end()) return false;
  auto ep_refs = split_md_fields(ep_it->second);
  int ep_id = -1;
  if (ep_refs.size() != 1 || !parse_md_ref(ep_refs[0], &ep_id) || !gmd.nodes.count(ep_id)) return false;
  auto ep = split_md_fields(gmd.nodes[ep_id]);
  if (ep.size() != 5 || ep[3] != "null") return false; // GS must not access resources to collapse
  // Check GSState (tag 1 in properties): inputPrim == 1 (Point), maxVertexCount == 1, instanceCount == 1.
  int props_id = -1;
  if (!parse_md_ref(ep[4], &props_id) || !gmd.nodes.count(props_id)) return false;
  auto pf = split_md_fields(gmd.nodes[props_id]);
  int64_t gs_in_prim = 0, gs_max_v = 0, gs_inst = 1;
  for (size_t i = 0; i + 1 < pf.size(); i += 2) {
    int64_t tag = -1;
    if (parse_md_int(pf[i], "i32", &tag) && tag == 1) {
      int gsid = -1;
      if (!parse_md_ref(pf[i + 1], &gsid) || !gmd.nodes.count(gsid)) return false;
      auto gf = split_md_fields(gmd.nodes[gsid]);
      if (gf.size() < 5) return false;
      parse_md_int(gf[0], "i32", &gs_in_prim);
      parse_md_int(gf[1], "i32", &gs_max_v);
      parse_md_int(gf[4], "i32", &gs_inst);
    }
  }
  if (gs_in_prim != 1 || gs_max_v != 1 || gs_inst != 1) return false;

  int sigs_id = -1;
  if (!parse_md_ref(ep[2], &sigs_id) || !gmd.nodes.count(sigs_id)) return false;
  auto sigs = split_md_fields(gmd.nodes[sigs_id]);
  if (sigs.size() != 3 || sigs[0] == "null" || sigs[1] == "null") return false;
  int in_id = -1, out_id = -1;
  std::vector<DxilSigElem> gs_in, gs_out;
  if (!parse_md_ref(sigs[0], &in_id) || !parse_sig_list(gmd, in_id, &gs_in)) return false;
  if (!parse_md_ref(sigs[1], &out_id) || !parse_sig_list(gmd, out_id, &gs_out)) return false;
  std::map<int, const DxilSigElem *> in_by_id, out_by_id;
  for (const auto &e : gs_in) in_by_id[e.sig_id] = &e;
  for (const auto &e : gs_out) out_by_id[e.sig_id] = &e;

  // Verify VS outputs cover every GS output semantic/index.
  auto vlines = split_lines(vs_ir);
  MdTable vmd = parse_md_table(vlines);
  auto vep_it = vmd.named.find("dx.entryPoints");
  if (vep_it == vmd.named.end()) return false;
  auto vep_refs = split_md_fields(vep_it->second);
  int vep_id = -1;
  if (vep_refs.size() != 1 || !parse_md_ref(vep_refs[0], &vep_id) || !vmd.nodes.count(vep_id)) return false;
  auto vep = split_md_fields(vmd.nodes[vep_id]);
  if (vep.size() != 5) return false;
  int vsigs_id = -1, vout_id = -1;
  if (!parse_md_ref(vep[2], &vsigs_id) || !vmd.nodes.count(vsigs_id)) return false;
  auto vsigs = split_md_fields(vmd.nodes[vsigs_id]);
  std::vector<DxilSigElem> vs_out;
  if (vsigs.size() != 3 || !parse_md_ref(vsigs[1], &vout_id) || !parse_sig_list(vmd, vout_id, &vs_out)) return false;
  for (const auto &go : gs_out) {
    bool found = false;
    for (const auto &vo : vs_out)
      if (ci_eq(vo.name, go.name) && vo.sem_indices == go.sem_indices) { found = true; break; }
    if (!found) return false;
  }

  // Body check: 1 function, only loadInput(vtx=0) -> matching-semantic storeOutput + 1 emitStream(0) + ret void.
  size_t def_line = std::string::npos, end_line = std::string::npos;
  for (size_t i = 0; i < glines.size(); i++) {
    std::string tl = trim_ws(glines[i]);
    if (tl.rfind("define void @", 0) == 0 && tl.back() == '{') { if (def_line != std::string::npos) return false; def_line = i; }
    else if (def_line != std::string::npos && end_line == std::string::npos && tl == "}") end_line = i;
  }
  if (def_line == std::string::npos || end_line == std::string::npos) return false;
  struct L { std::string ty; int sid, row, col; };
  std::map<std::string, L> loads;
  static const std::regex load_re(
      R"(^(%[\w.]+) = call ([a-z0-9]+) @dx\.op\.loadInput\.[a-z0-9]+\(i32 4, i32 (\d+), i32 (\d+), i8 (\d+), i32 0\)$)");
  static const std::regex store_re(
      R"(^call void @dx\.op\.storeOutput\.[a-z0-9]+\(i32 5, i32 (\d+), i32 (\d+), i8 (\d+), ([a-z0-9]+) (%[\w.]+)\)$)");
  int emits = 0;
  bool saw_ret = false;
  for (size_t i = def_line + 1; i < end_line; i++) {
    std::string l = glines[i];
    if (size_t semi = l.find(';'); semi != std::string::npos) l.resize(semi);
    l = trim_ws(l);
    if (l.empty()) continue;
    if (loads.empty() && emits == 0 && l.back() == ':') continue;
    if (saw_ret) return false;
    std::smatch m;
    if (std::regex_match(l, m, load_re)) {
      loads[m[1]] = {m[2], std::stoi(m[3]), std::stoi(m[4]), std::stoi(m[5])};
    } else if (std::regex_match(l, m, store_re)) {
      if (emits > 0) return false;
      auto lit = loads.find(m[5]);
      if (lit == loads.end() || lit->second.ty != m[4].str()) return false;
      int osid = std::stoi(m[1]), orow = std::stoi(m[2]), ocol = std::stoi(m[3]);
      auto iit = in_by_id.find(lit->second.sid), oit = out_by_id.find(osid);
      if (iit == in_by_id.end() || oit == out_by_id.end()) return false;
      if (!ci_eq(iit->second->name, oit->second->name) || iit->second->sem_indices != oit->second->sem_indices ||
          lit->second.row != orow || lit->second.col != ocol)
        return false;
    } else if (l == "call void @dx.op.emitStream(i32 97, i8 0)" ||
               l == "call void @dx.op.emitThenCutStream(i32 98, i8 0)" ||
               l == "call void @dx.op.cutStream(i32 96, i8 0)") {
      if (l.find("emit") != std::string::npos) emits++;
    } else if (l == "ret void") {
      saw_ret = true;
    } else {
      return false;
    }
  }
  return saw_ret && emits == 1 && !loads.empty();
}

int rewrite_stream_out(std::string &ir, std::string &err) {
  const SoPatchArgs *args = g_so_args;
  if (!args || !args->entries || !args->num_entries) return 0;
  auto fail = [&](const std::string &why) -> int { err = "stream output: " + why; return -1; };

  auto lines = split_lines(ir);
  MdTable md = parse_md_table(lines);

  auto sm_it = md.named.find("dx.shaderModel");
  if (sm_it == md.named.end()) return fail("no dx.shaderModel");
  auto sm_refs = split_md_fields(sm_it->second);
  int sm_id = -1;
  if (sm_refs.size() != 1 || !parse_md_ref(sm_refs[0], &sm_id) || !md.nodes.count(sm_id)) return fail("bad dx.shaderModel");
  auto sm_f = split_md_fields(md.nodes[sm_id]);
  std::string stage;
  int64_t sm_maj = 6, sm_min = 0;
  if (sm_f.size() < 3 || !parse_md_str(sm_f[0], &stage) || (stage != "vs" && stage != "gs"))
    return fail("unsupported stage for stream output: " + stage);
  const bool is_gs = (stage == "gs");
  parse_md_int(sm_f[1], "i32", &sm_maj);
  parse_md_int(sm_f[2], "i32", &sm_min);
  const bool sm66 = (sm_maj > 6) || (sm_maj == 6 && sm_min >= 6);

  auto ep_it = md.named.find("dx.entryPoints");
  if (ep_it == md.named.end()) return fail("no dx.entryPoints");
  auto ep_refs = split_md_fields(ep_it->second);
  int ep_id = -1;
  if (ep_refs.size() != 1 || !parse_md_ref(ep_refs[0], &ep_id) || !md.nodes.count(ep_id)) return fail("bad entry point");
  auto ep = split_md_fields(md.nodes[ep_id]);
  if (ep.size() != 5) return fail("unexpected entry point fields");
  int sigs_id = -1;
  if (!parse_md_ref(ep[2], &sigs_id) || !md.nodes.count(sigs_id)) return fail("bad signatures");
  auto sigs = split_md_fields(md.nodes[sigs_id]);
  if (sigs.size() != 3 || sigs[1] == "null") return fail("no output signature");

  // For GS, read maxVertexCount from GSState (property tag 1).
  uint32_t gs_max_verts = 1;
  if (is_gs && ep[4] != "null") {
    int props_id = -1;
    if (parse_md_ref(ep[4], &props_id) && md.nodes.count(props_id)) {
      auto pf = split_md_fields(md.nodes[props_id]);
      for (size_t i = 0; i + 1 < pf.size(); i += 2) {
        int64_t tag = -1;
        if (parse_md_int(pf[i], "i32", &tag) && tag == 1) {
          int gsid = -1;
          if (parse_md_ref(pf[i + 1], &gsid) && md.nodes.count(gsid)) {
            auto gf = split_md_fields(md.nodes[gsid]);
            int64_t mv = 1;
            if (gf.size() >= 2 && parse_md_int(gf[1], "i32", &mv) && mv > 0) gs_max_verts = (uint32_t)mv;
          }
        }
      }
    }
  }
  if (args->out_max_verts) *args->out_max_verts = gs_max_verts;

  std::vector<DxilSigElem> vs_in, vs_out;
  if (sigs[0] != "null") {
    int in_id = -1;
    if (!parse_md_ref(sigs[0], &in_id) || !parse_sig_list(md, in_id, &vs_in)) return fail("bad input signature");
  }
  int out_id = -1;
  if (!parse_md_ref(sigs[1], &out_id) || !parse_sig_list(md, out_id, &vs_out)) return fail("bad output signature");

  struct SoDst { uint32_t slot, byte_off; };
  std::map<std::tuple<int, int, int>, std::vector<SoDst>> so_map; // (sig_id, row, col) -> destinations
  uint32_t slot_off[D3DMTL_MAX_SO_SLOTS] = {};
  bool slot_active[D3DMTL_MAX_SO_SLOTS] = {};
  for (uint32_t i = 0; i < args->num_entries; i++) {
    const d3dmtl_so_entry &se = args->entries[i];
    if (se.stream != 0 || se.output_slot >= D3DMTL_MAX_SO_SLOTS || se.component_count == 0) continue;
    const uint32_t base_off = slot_off[se.output_slot];
    slot_off[se.output_slot] += (uint32_t)se.component_count * 4u;
    if (se.semantic[0] == '\0') continue; // NULL SemanticName: padding gap
    bool matched = false;
    for (const auto &v : vs_out) {
      if (!ci_eq(v.name, se.semantic)) continue;
      for (size_t r = 0; r < v.sem_indices.size(); r++) {
        if ((uint32_t)v.sem_indices[r] != se.semantic_index) continue;
        for (uint32_t k = 0; k < se.component_count; k++) {
          int col = (int)se.start_component + (int)k;
          so_map[{v.sig_id, (int)r, col}].push_back({se.output_slot, base_off + k * 4u});
        }
        slot_active[se.output_slot] = true;
        matched = true;
        break;
      }
      if (matched) break;
    }
    if (!matched) {
      if (ci_eq(se.semantic, "position") && se.semantic_index == 0) {
        for (const auto &v : vs_out) {
          if (v.sem_kind == 3) {
            for (uint32_t k = 0; k < se.component_count; k++) {
              int col = (int)se.start_component + (int)k;
              so_map[{v.sig_id, 0, col}].push_back({se.output_slot, base_off + k * 4u});
            }
            slot_active[se.output_slot] = true;
            break;
          }
        }
      }
    }
  }
  for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++)
    args->out_strides[s] = (args->strides && args->strides[s]) ? args->strides[s] : slot_off[s];

  // Ensure system inputs exist in input signature:
  // VS: SV_VertexID (kind 1) and SV_InstanceID (kind 2); GS: SV_PrimitiveID (kind 10).
  int existing_vid_sid = -1, existing_iid_sid = -1, existing_pid_sid = -1;
  int max_in_sid = -1, max_in_row = -1;
  for (const auto &e : vs_in) {
    if (e.sig_id > max_in_sid) max_in_sid = e.sig_id;
    if (e.start_row >= 0 && e.start_row + e.rows - 1 > max_in_row) max_in_row = e.start_row + e.rows - 1;
    if (e.sem_kind == 1) existing_vid_sid = e.sig_id;
    if (e.sem_kind == 2) existing_iid_sid = e.sig_id;
    if (e.sem_kind == 10) existing_pid_sid = e.sig_id;
  }
  const int vid_sid = (!is_gs && existing_vid_sid >= 0) ? existing_vid_sid : (!is_gs ? ++max_in_sid : -1);
  const int iid_sid = (!is_gs && existing_iid_sid >= 0) ? existing_iid_sid : (!is_gs ? ++max_in_sid : -1);
  const int pid_sid = (is_gs && existing_pid_sid >= 0) ? existing_pid_sid : (is_gs ? ++max_in_sid : -1);

  // Parse existing !dx.resources.
  std::string srv_slot = "null", uav_slot = "null", cbv_slot = "null", smp_slot = "null";
  std::vector<std::string> existing_uav_refs, existing_cb_refs;
  int max_uav_rid = -1, max_cb_rid = -1;
  if (ep[3] != "null") {
    int res_id = -1;
    if (!parse_md_ref(ep[3], &res_id) || !md.nodes.count(res_id)) return fail("bad resources node");
    auto rf = split_md_fields(md.nodes[res_id]);
    if (rf.size() != 4) return fail("bad resources fields");
    srv_slot = rf[0]; uav_slot = rf[1]; cbv_slot = rf[2]; smp_slot = rf[3];
    auto parse_rids = [&](const std::string &slot_ref, std::vector<std::string> &refs, int &max_rid) -> bool {
      if (slot_ref == "null") return true;
      int lid = -1;
      if (!parse_md_ref(slot_ref, &lid) || !md.nodes.count(lid)) return false;
      refs = split_md_fields(md.nodes[lid]);
      for (const std::string &r : refs) {
        int rid_node = -1;
        if (!parse_md_ref(r, &rid_node) || !md.nodes.count(rid_node)) return false;
        auto f = split_md_fields(md.nodes[rid_node]);
        int64_t rid = -1;
        if (f.empty() || !parse_md_int(f[0], "i32", &rid)) return false;
        if ((int)rid > max_rid) max_rid = (int)rid;
      }
      return true;
    };
    if (!parse_rids(uav_slot, existing_uav_refs, max_uav_rid) ||
        !parse_rids(cbv_slot, existing_cb_refs, max_cb_rid))
      return fail("bad resource list");
  }
  const int so_cb_rid = max_cb_rid + 1;
  int so_uav_rid[D3DMTL_MAX_SO_SLOTS];
  for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++) so_uav_rid[s] = max_uav_rid + 1 + (int)s;

  int next_id = md.max_id + 1;
  std::vector<std::string> extra;
  auto get_zero_idx = [&]() -> int {
    for (const auto &[id, content] : md.nodes)
      if (trim_ws(content) == "i32 0") return id;
    int id = next_id++;
    extra.push_back("!" + std::to_string(id) + " = !{i32 0}");
    md.nodes[id] = "i32 0";
    return id;
  };
  const int zero_idx_md = get_zero_idx();

  // Build updated input signature list if system inputs were added.
  std::string new_in_ref = sigs[0];
  const bool add_in = is_gs ? (existing_pid_sid < 0) : (existing_vid_sid < 0 || existing_iid_sid < 0);
  if (add_in) {
    std::string elems;
    for (const auto &e : vs_in) {
      if (!elems.empty()) elems += ", ";
      elems += "!" + std::to_string(e.md_id);
    }
    if (is_gs) {
      int m_id = next_id++;
      extra.push_back("!" + std::to_string(m_id) + " = !{i32 " + std::to_string(pid_sid) +
                      ", !\"SV_PrimitiveID\", i8 5, i8 10, !" + std::to_string(zero_idx_md) +
                      ", i8 0, i32 1, i8 1, i32 -1, i8 -1, null}");
      if (!elems.empty()) elems += ", ";
      elems += "!" + std::to_string(m_id);
    } else {
      if (existing_vid_sid < 0) {
        int m_id = next_id++;
        int row = ++max_in_row;
        extra.push_back("!" + std::to_string(m_id) + " = !{i32 " + std::to_string(vid_sid) +
                        ", !\"SV_VertexID\", i8 5, i8 1, !" + std::to_string(zero_idx_md) +
                        ", i8 0, i32 1, i8 1, i32 " + std::to_string(row) + ", i8 0, null}");
        if (!elems.empty()) elems += ", ";
        elems += "!" + std::to_string(m_id);
      }
      if (existing_iid_sid < 0) {
        int m_id = next_id++;
        int row = ++max_in_row;
        extra.push_back("!" + std::to_string(m_id) + " = !{i32 " + std::to_string(iid_sid) +
                        ", !\"SV_InstanceID\", i8 5, i8 2, !" + std::to_string(zero_idx_md) +
                        ", i8 0, i32 1, i8 1, i32 " + std::to_string(row) + ", i8 0, null}");
        if (!elems.empty()) elems += ", ";
        elems += "!" + std::to_string(m_id);
      }
    }
    int list_id = next_id++;
    extra.push_back("!" + std::to_string(list_id) + " = !{" + elems + "}");
    new_in_ref = "!" + std::to_string(list_id);
  }
  const bool drop_outputs = !is_gs && args->no_raster;
  const std::string new_out_ref = drop_outputs ? "null" : sigs[1];
  int new_sigs_id = next_id++;
  extra.push_back("!" + std::to_string(new_sigs_id) + " = !{" + new_in_ref + ", " + new_out_ref + ", " + sigs[2] + "}");

  // Build updated !dx.resources (for SM < 6.6).
  std::string new_res_ref = ep[3];
  const std::string cb_ty_name = "%dx.types.d3dmtl_so_cb";
  const std::string uav_ty_name = "%\"struct.RWByteAddressBuffer\"";
  const bool use_addrspace2 = ir.find("addrspace(2)* undef") != std::string::npos;
  const std::string cb_ptr_suffix = use_addrspace2 ? " addrspace(2)* undef" : "* undef";
  bool added_res = false;
  if (!sm66) {
    added_res = true;
    int cb_md = next_id++;
    extra.push_back("!" + std::to_string(cb_md) + " = !{i32 " + std::to_string(so_cb_rid) + ", " +
                    cb_ty_name + cb_ptr_suffix + ", !\"D3DMTL_SO_CB\", i32 " + std::to_string(kStreamOutSpace) +
                    ", i32 0, i32 1, i32 64, null}");
    std::string cbl;
    for (const std::string &r : existing_cb_refs) { if (!cbl.empty()) cbl += ", "; cbl += r; }
    if (!cbl.empty()) cbl += ", ";
    cbl += "!" + std::to_string(cb_md);
    int new_cbl = next_id++;
    extra.push_back("!" + std::to_string(new_cbl) + " = !{" + cbl + "}");

    std::string uavl;
    for (const std::string &r : existing_uav_refs) { if (!uavl.empty()) uavl += ", "; uavl += r; }
    for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++) {
      if (!slot_active[s]) continue;
      int u_md = next_id++;
      extra.push_back("!" + std::to_string(u_md) + " = !{i32 " + std::to_string(so_uav_rid[s]) + ", " +
                      uav_ty_name + "* undef, !\"D3DMTL_SO_U" + std::to_string(s) + "\", i32 " +
                      std::to_string(kStreamOutSpace) + ", i32 " + std::to_string(s) +
                      ", i32 1, i32 11, i1 false, i1 false, i1 false, null}");
      if (!uavl.empty()) uavl += ", ";
      uavl += "!" + std::to_string(u_md);
    }
    std::string new_uav_ref = uav_slot;
    if (!uavl.empty()) {
      int new_uavl = next_id++;
      extra.push_back("!" + std::to_string(new_uavl) + " = !{" + uavl + "}");
      new_uav_ref = "!" + std::to_string(new_uavl);
    }
    int new_res_id = next_id++;
    extra.push_back("!" + std::to_string(new_res_id) + " = !{" + srv_slot + ", " + new_uav_ref + ", !" +
                    std::to_string(new_cbl) + ", " + smp_slot + "}");
    new_res_ref = "!" + std::to_string(new_res_id);
  }

  // Set ShaderFlags: EnableRawAndStructuredBuffers (0x10) | UAVsAtEveryStage (0x10000).
  constexpr int64_t kSoFlags = 0x10010ll;
  int new_props = next_id++;
  if (ep[4] == "null") {
    extra.push_back("!" + std::to_string(new_props) + " = !{i32 0, i64 " + std::to_string(kSoFlags) + "}");
  } else {
    int old_props_id = -1;
    if (!parse_md_ref(ep[4], &old_props_id) || !md.nodes.count(old_props_id)) return fail("bad entry properties");
    auto pf = split_md_fields(md.nodes[old_props_id]);
    bool patched = false;
    for (size_t i = 0; i + 1 < pf.size(); i += 2) {
      int64_t tag = -1, fl = 0;
      if (parse_md_int(pf[i], "i32", &tag) && tag == 0 && parse_md_int(pf[i + 1], "i64", &fl)) {
        pf[i + 1] = "i64 " + std::to_string(fl | kSoFlags);
        patched = true;
        break;
      }
    }
    if (!patched) pf.insert(pf.begin(), {"i32 0", "i64 " + std::to_string(kSoFlags)});
    std::string joined;
    for (size_t i = 0; i < pf.size(); i++) { if (i) joined += ", "; joined += pf[i]; }
    extra.push_back("!" + std::to_string(new_props) + " = !{" + joined + "}");
  }

  lines[md.node_line[ep_id]] = "!" + std::to_string(ep_id) + " = !{" + ep[0] + ", " + ep[1] + ", !" +
                               std::to_string(new_sigs_id) + ", " + new_res_ref + ", !" + std::to_string(new_props) + "}";
  bool updated_dx_res = false;
  if (added_res) {
    for (std::string &ln : lines) {
      if (trim_ws(ln).rfind("!dx.resources = !{", 0) == 0) {
        ln = "!dx.resources = !{" + new_res_ref + "}";
        updated_dx_res = true;
        break;
      }
    }
  }

  // Find function body and insertion point (right after leading allocas in the entry block).
  size_t def_line = std::string::npos, end_line = std::string::npos;
  for (size_t i = 0; i < lines.size(); i++) {
    std::string tl = trim_ws(lines[i]);
    if (tl.rfind("define void @", 0) == 0 && tl.back() == '{') { def_line = i; break; }
  }
  if (def_line == std::string::npos) return fail("no entry function definition");
  for (size_t i = def_line + 1; i < lines.size(); i++)
    if (trim_ws(lines[i]) == "}") { end_line = i; break; }
  if (end_line == std::string::npos) return fail("unterminated entry function");

  size_t pro_line = def_line + 1;
  while (pro_line < end_line) {
    std::string tl = trim_ws(lines[pro_line]);
    if (tl.empty() || tl[0] == ';' || tl.back() == ':' || tl.find(" = alloca ") != std::string::npos) {
      pro_line++;
      continue;
    }
    break;
  }

  const bool gs_multi_emit = is_gs && gs_max_verts > 1;
  std::vector<std::string> pro;
  if (gs_multi_emit) {
    pro.push_back("  %d3dmtl_so_ec = alloca i32");
    pro.push_back("  store i32 0, i32* %d3dmtl_so_ec");
  }
  if (is_gs) {
    pro.push_back("  %d3dmtl_so_pid = call i32 @dx.op.primitiveID.i32(i32 108)");
  } else {
    pro.push_back("  %d3dmtl_so_vid = call i32 @dx.op.loadInput.i32(i32 4, i32 " + std::to_string(vid_sid) + ", i32 0, i8 0, i32 undef)");
    pro.push_back("  %d3dmtl_so_iid = call i32 @dx.op.loadInput.i32(i32 4, i32 " + std::to_string(iid_sid) + ", i32 0, i8 0, i32 undef)");
  }
  if (sm66) {
    pro.push_back("  %d3dmtl_so_cb0 = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                  std::to_string(kStreamOutSpace) + ", i8 2 }, i32 0, i1 false)");
    pro.push_back("  %d3dmtl_so_cb = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %d3dmtl_so_cb0, %dx.types.ResourceProperties { i32 13, i32 0 })");
  } else {
    pro.push_back("  %d3dmtl_so_cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " +
                  std::to_string(so_cb_rid) + ", i32 0, i1 false)");
  }
  pro.push_back("  %d3dmtl_so_r0 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %d3dmtl_so_cb, i32 0)");
  pro.push_back("  %d3dmtl_so_r1 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %d3dmtl_so_cb, i32 1)");
  pro.push_back("  %d3dmtl_so_r2 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %d3dmtl_so_cb, i32 2)");
  pro.push_back("  %d3dmtl_so_r3 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %d3dmtl_so_cb, i32 3)");
  if (is_gs) {
    if (gs_multi_emit)
      pro.push_back("  %d3dmtl_so_idx = mul i32 %d3dmtl_so_pid, " + std::to_string(gs_max_verts));
    else
      pro.push_back("  %d3dmtl_so_idx = add i32 %d3dmtl_so_pid, 0");
  } else {
    pro.push_back("  %d3dmtl_so_vc = extractvalue %dx.types.CBufRet.i32 %d3dmtl_so_r3, 0");
    pro.push_back("  %d3dmtl_so_idx0 = mul i32 %d3dmtl_so_iid, %d3dmtl_so_vc");
    pro.push_back("  %d3dmtl_so_idx = add i32 %d3dmtl_so_idx0, %d3dmtl_so_vid");
  }
  for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++) {
    if (!slot_active[s]) continue;
    std::string ss = std::to_string(s);
    pro.push_back("  %d3dmtl_so_sz_" + ss + " = extractvalue %dx.types.CBufRet.i32 %d3dmtl_so_r0, " + ss);
    pro.push_back("  %d3dmtl_so_st_" + ss + " = extractvalue %dx.types.CBufRet.i32 %d3dmtl_so_r1, " + ss);
    pro.push_back("  %d3dmtl_so_bb_" + ss + " = extractvalue %dx.types.CBufRet.i32 %d3dmtl_so_r2, " + ss);
    pro.push_back("  %d3dmtl_so_off_" + ss + " = mul i32 %d3dmtl_so_idx, %d3dmtl_so_st_" + ss);
    pro.push_back("  %d3dmtl_so_base_" + ss + " = add i32 %d3dmtl_so_bb_" + ss + ", %d3dmtl_so_off_" + ss);
    if (sm66) {
      pro.push_back("  %d3dmtl_so_u0_" + ss + " = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 " +
                    ss + ", i32 " + ss + ", i32 " + std::to_string(kStreamOutSpace) + ", i8 1 }, i32 " + ss + ", i1 false)");
      pro.push_back("  %d3dmtl_so_u_" + ss + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %d3dmtl_so_u0_" +
                    ss + ", %dx.types.ResourceProperties { i32 4107, i32 0 })");
    } else {
      pro.push_back("  %d3dmtl_so_u_" + ss + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 " +
                    std::to_string(so_uav_rid[s]) + ", i32 " + ss + ", i1 false)");
    }
  }

  static const std::regex store_re(
      R"(^\s*call void @dx\.op\.storeOutput\.(f32|i32)\(i32 5, i32 (\d+), i32 (\d+), i8 (\d+), (float|i32) ([^)]+)\))");
  static const std::regex store_any_re(R"(^\s*call void @dx\.op\.storeOutput\.)");
  static const std::regex emit_re(R"(^\s*call void @dx\.op\.(?:emitStream|emitThenCutStream)\(i32 (?:97|98), i8 0\))");
  static const std::regex label_re(R"(^; <label>:(\d+).*)");
  static const std::regex named_label_re(R"(^([A-Za-z0-9_.$]+):(?:\s*;.*)?$)");

  std::vector<std::string> out;
  out.reserve(lines.size() + pro.size() + 128);
  std::string cur_orig = "0";
  std::map<std::string, std::string> last_block;
  int n_stores = 0, n_emits = 0;
  for (size_t i = 0; i < lines.size(); i++) {
    if (trim_ws(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    if (i == pro_line) {
      for (const std::string &pl : pro) out.push_back(pl);
    }
    const std::string &l = lines[i];
    if (i >= def_line && i < end_line) {
      std::smatch lm;
      if (i == def_line) cur_orig = "0";
      else if (l.compare(0, 10, "; <label>:") == 0 && std::regex_match(l, lm, label_re)) cur_orig = lm[1];
      else if (!l.empty() && l[0] != ' ' && l[0] != ';' && l[0] != '!' && l[0] != '}' && std::regex_match(l, lm, named_label_re))
        cur_orig = lm[1];

      std::smatch sm;
      if (std::regex_search(l, sm, store_re)) {
        int sid = std::stoi(sm[2]), row = std::stoi(sm[3]), col = std::stoi(sm[4]);
        auto it = so_map.find({sid, row, col});
        if (it != so_map.end()) {
          std::string ival = trim_ws(sm[6]);
          if (sm[5] == "float") {
            std::string bv = "%d3dmtl_so_b" + std::to_string(n_stores);
            out.push_back("  " + bv + " = bitcast float " + ival + " to i32");
            ival = bv;
          }
          for (const SoDst &d : it->second) {
            std::string id = std::to_string(n_stores++);
            std::string ss = std::to_string(d.slot);
            std::string base_var = "%d3dmtl_so_base_" + ss;
            if (gs_multi_emit) {
              out.push_back("  %d3dmtl_so_el" + id + " = load i32, i32* %d3dmtl_so_ec");
              out.push_back("  %d3dmtl_so_eb" + id + " = mul i32 %d3dmtl_so_el" + id + ", %d3dmtl_so_st_" + ss);
              out.push_back("  %d3dmtl_so_ba" + id + " = add i32 " + base_var + ", %d3dmtl_so_eb" + id);
              base_var = "%d3dmtl_so_ba" + id;
            }
            out.push_back("  %d3dmtl_so_o" + id + " = add i32 " + base_var + ", " + std::to_string(d.byte_off));
            out.push_back("  %d3dmtl_so_e" + id + " = add i32 %d3dmtl_so_o" + id + ", 4");
            out.push_back("  %d3dmtl_so_ok" + id + " = icmp ule i32 %d3dmtl_so_e" + id + ", %d3dmtl_so_sz_" + ss);
            out.push_back("  br i1 %d3dmtl_so_ok" + id + ", label %d3dmtl_so_w" + id + ", label %d3dmtl_so_n" + id);
            out.push_back("d3dmtl_so_w" + id + ":");
            out.push_back("  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %d3dmtl_so_u_" + ss +
                          ", i32 %d3dmtl_so_o" + id + ", i32 undef, i32 " + ival + ", i32 undef, i32 undef, i32 undef, i8 1)");
            out.push_back("  br label %d3dmtl_so_n" + id);
            out.push_back("d3dmtl_so_n" + id + ":");
            last_block[cur_orig] = "d3dmtl_so_n" + id;
          }
        }
        if (drop_outputs) continue;
      } else if (drop_outputs && std::regex_search(l, store_any_re)) {
        continue;
      } else if (gs_multi_emit && std::regex_search(l, emit_re)) {
        out.push_back(l);
        std::string eid = std::to_string(n_emits++);
        out.push_back("  %d3dmtl_so_ec0_" + eid + " = load i32, i32* %d3dmtl_so_ec");
        out.push_back("  %d3dmtl_so_ec1_" + eid + " = add i32 %d3dmtl_so_ec0_" + eid + ", 1");
        out.push_back("  store i32 %d3dmtl_so_ec1_" + eid + ", i32* %d3dmtl_so_ec");
        continue;
      }
    }
    out.push_back(l);
  }
  if (!last_block.empty()) {
    for (std::string &l : out) {
      if (l.find(" = phi ") == std::string::npos) continue;
      for (auto &[orig, last] : last_block) {
        std::string f1 = ", %" + orig + " ]", t1 = ", %" + last + " ]";
        for (size_t at = 0; (at = l.find(f1, at)) != std::string::npos; at += t1.size()) l.replace(at, f1.size(), t1);
        std::string f2 = ", %" + orig + "]", t2 = ", %" + last + "]";
        for (size_t at = 0; (at = l.find(f2, at)) != std::string::npos; at += t2.size()) l.replace(at, f2.size(), t2);
      }
    }
  }

  std::string text;
  text.reserve(ir.size() + 4096);
  for (const std::string &l : out) { text += l; text += '\n'; }
  if (added_res && !updated_dx_res) {
    size_t ep_pos = text.find("!dx.entryPoints = ");
    if (ep_pos != std::string::npos) text.insert(ep_pos, "!dx.resources = !{" + new_res_ref + "}\n");
    else text += "!dx.resources = !{" + new_res_ref + "}\n";
  }
  for (const std::string &e : extra) { text += e; text += '\n'; }

  auto ensure_type = [&](const std::string &name, const std::string &decl) {
    if (text.find(name + " = type ") != std::string::npos) return;
    size_t at = text.find("\ndefine ");
    if (at == std::string::npos) at = text.find("define ");
    if (at != std::string::npos) text.insert(at == 0 ? 0 : at + 1, decl + "\n");
  };
  ensure_type("%dx.types.Handle", "%dx.types.Handle = type { i8* }");
  ensure_type("%dx.types.CBufRet.i32", "%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }");
  if (!sm66) {
    ensure_type(cb_ty_name, cb_ty_name + " = type { [64 x i8] }");
    ensure_type(uav_ty_name, uav_ty_name + " = type { i32 }");
  } else {
    ensure_type("%dx.types.ResBind", "%dx.types.ResBind = type { i32, i32, i32, i8 }");
    ensure_type("%dx.types.ResourceProperties", "%dx.types.ResourceProperties = type { i32, i32 }");
  }

  int max_attr = 10;
  static const std::regex attr_re(R"(attributes #(\d+) =)");
  for (auto it = std::sregex_iterator(text.begin(), text.end(), attr_re); it != std::sregex_iterator(); ++it)
    max_attr = std::max(max_attr, std::stoi((*it)[1]));
  const std::string a_rw = "#" + std::to_string(max_attr + 1);
  const std::string a_ro = "#" + std::to_string(max_attr + 2);
  const std::string a_rn = "#" + std::to_string(max_attr + 3);
  bool need_rw = false, need_ro = false, need_rn = false;
  std::string decls;
  auto ensure_decl = [&](const char *needle, const std::string &line, bool &flag, const std::string &attr) {
    if (text.find(needle) == std::string::npos) { decls += line + " " + attr + "\n"; flag = true; }
  };
  if (is_gs)
    ensure_decl("declare i32 @dx.op.primitiveID.i32(", "declare i32 @dx.op.primitiveID.i32(i32)", need_rn, a_rn);
  else
    ensure_decl("declare i32 @dx.op.loadInput.i32(", "declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32)", need_rn, a_rn);
  ensure_decl("declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(", "declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32)", need_ro, a_ro);
  ensure_decl("declare void @dx.op.bufferStore.i32(", "declare void @dx.op.bufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8)", need_rw, a_rw);
  if (sm66) {
    ensure_decl("declare %dx.types.Handle @dx.op.createHandleFromBinding(", "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1)", need_rn, a_rn);
    ensure_decl("declare %dx.types.Handle @dx.op.annotateHandle(", "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties)", need_rn, a_rn);
  } else {
    ensure_decl("declare %dx.types.Handle @dx.op.createHandle(", "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1)", need_ro, a_ro);
  }
  if (!decls.empty()) {
    std::string attrs;
    if (need_rw) attrs += "attributes " + a_rw + " = { nounwind }\n";
    if (need_ro) attrs += "attributes " + a_ro + " = { nounwind readonly }\n";
    if (need_rn) attrs += "attributes " + a_rn + " = { nounwind readnone }\n";
    size_t at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at == std::string::npos) return fail("no place for declarations");
    text.insert(at + 1, decls + attrs);
  }
  ir.swap(text);
  return std::max(1, n_stores);
}

bool dxil_emulate_stream_out(const void *code, size_t size, const d3dmtl_so_entry *entries, uint32_t num_entries,
                             const uint32_t strides[D3DMTL_MAX_SO_SLOTS], bool no_raster,
                             uint32_t out_strides[D3DMTL_MAX_SO_SLOTS], std::vector<uint8_t> *out, std::string &err,
                             uint32_t *out_max_verts) {
  SoPatchArgs a{entries, num_entries, strides, no_raster, out_strides, out_max_verts};
  g_so_args = &a;
  int replaced = 0;
  bool ok = transform(code, size, out, &replaced, err, rewrite_stream_out, "D3D12MTL_DUMP_SO_IR");
  g_so_args = nullptr;
  return ok && replaced > 0;
}

bool logic_op_emulation() {
  static const bool on = !(getenv("D3D12MTL_LOGIC_OPS") && *getenv("D3D12MTL_LOGIC_OPS") == '0') && dxc().library;
  return on;
}

// D3D12MTL_TYPED_OFFSET=0 turns the fix off; it also needs libdxcompiler.dylib (without it the
// shaders cannot be rewritten, and the shader cache must not record them as rewritten).
bool typed_offset_fix() {
  static const bool on = !(getenv("D3D12MTL_TYPED_OFFSET") && *getenv("D3D12MTL_TYPED_OFFSET") == '0') && dxc().library;
  return on;
}

// True when the container may access a typed buffer (PSV0 resource kinds; conservative when the
// container does not record kinds, and for SM 5.x bytecode).
bool dxil_uses_typed_buffers(const void *code, size_t size) {
  return dxil_rs_uses_typed_buffers(code, size);
}

static bool transform(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                      int (*rw)(std::string &, std::string &), const char *dump_env) {
  *replaced = 0;
  Dxc &d = dxc();
  if (!d.library) { err = d.error; return false; }
  void *src = nullptr, *text = nullptr, *src_text = nullptr, *result = nullptr, *container = nullptr;
  bool ok = false;
  do {
    // CreateBlobWithEncodingFromPinned(pText, size, codePage, IDxcBlobEncoding**)
    if (slot<int32_t (*)(void *, const void *, uint32_t, uint32_t, void **)>(d.library, 6)(d.library, code, (uint32_t)size, 0, &src) < 0) {
      err = "blob";
      break;
    }
    // IDxcCompiler::Disassemble(IDxcBlob*, IDxcBlobEncoding**)
    if (slot<int32_t (*)(void *, void *, void **)>(d.compiler, 5)(d.compiler, src, &text) < 0 || !text) {
      err = "disassembly failed";
      break;
    }
    std::string ir((const char *)blob_ptr(text), blob_size(text));
    while (!ir.empty() && ir.back() == 0) ir.pop_back();
    int n = -1;
    try {
      n = rw(ir, err);
    } catch (const std::exception &e) {
      err = std::string("rewrite exception: ") + e.what();
      n = -1;
    }
    if (n < 0) break;
    if (n == 0) { ok = true; break; }
    if (const char *dump = getenv(dump_env)) { // debugging: the rewritten IR text
      if (FILE *f = fopen(dump, "w")) { fwrite(ir.data(), 1, ir.size(), f); fclose(f); }
    }
    if (slot<int32_t (*)(void *, const void *, uint32_t, uint32_t, void **)>(d.library, 6)(d.library, ir.data(), (uint32_t)ir.size(), 65001, &src_text) < 0) {
      err = "blob";
      break;
    }
    // IDxcAssembler::AssembleToContainer(IDxcBlob*, IDxcOperationResult**)
    if (slot<int32_t (*)(void *, void *, void **)>(d.assembler, 3)(d.assembler, src_text, &result) < 0 || !result) {
      err = "assembler call failed";
      break;
    }
    int32_t status = -1;
    slot<int32_t (*)(void *, int32_t *)>(result, 3)(result, &status);
    if (status < 0) {
      void *eb = nullptr;
      slot<int32_t (*)(void *, void **)>(result, 5)(result, &eb);
      err = "assembly failed: " + (eb ? std::string((const char *)blob_ptr(eb), blob_size(eb)).substr(0, 300) : std::string("?"));
      release(eb);
      break;
    }
    slot<int32_t (*)(void *, void **)>(result, 4)(result, &container);
    if (!container) { err = "no container"; break; }
    out->assign(blob_ptr(container), blob_ptr(container) + blob_size(container));
    *replaced = n;
    ok = true;
  } while (false);
  release(container);
  release(result);
  release(src_text);
  release(text);
  release(src);
  return ok;
}

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env) {
  return transform(code, size, out, replaced, err, rw, dump_env);
}

// D3D12MTL_ATOMIC64_EMU=1 (default off).
// DXIL -> its disassembly text (used to recognise passes by their resource names).
bool dxil_disassemble(const void *code, size_t size, std::string *out) {
  Dxc &d = dxc();
  if (!d.library) return false;
  void *src = nullptr, *text = nullptr;
  bool ok = false;
  if (slot<int32_t (*)(void *, const void *, uint32_t, uint32_t, void **)>(d.library, 6)(d.library, code, (uint32_t)size, 0, &src) >= 0 &&
      slot<int32_t (*)(void *, void *, void **)>(d.compiler, 5)(d.compiler, src, &text) >= 0 && text) {
    out->assign((const char *)blob_ptr(text), blob_size(text));
    ok = true;
  }
  release(text);
  release(src);
  return ok;
}

uint32_t a64_pitch() { return 1u << pitch_shift(); }
uint32_t a64_compact_pitch(uint32_t width) {
  uint32_t row = (width * 8u + 255u) & ~255u;
  if ((row & 1023u) == 0) row += 256u;
  return row;
}
bool a64_rov() {
  static const bool on = env_flag_opt_in("D3D12MTL_A64_ROV");
  return on;
}
bool a64_v2() {
  static const bool on = env_flag_on("D3D12MTL_A64_V2");
  return on;
}
bool a64_sw_xchg() {
  static const bool on = env_flag_on("D3D12MTL_A64_SW_XCHG");
  return on;
}
bool a64_compact() {
  static const bool on = !getenv("D3D12MTL_A64_PITCH") && env_flag_on("D3D12MTL_A64_COMPACT");
  return on;
}
bool a64_hsr() {
  static const bool on = env_flag_on("D3D12MTL_A64_HSR");
  return on;
}
bool a64_hsr_masked() {
  static const bool on = env_flag_on("D3D12MTL_A64_HSR_MASKED");
  return on;
}
bool a64_fbf() {
  static const bool on = env_flag_on("D3D12MTL_A64_FBF");
  return on;
}
bool atomic64_emulation() {
  static const bool on = [] {
    const char *v = getenv("D3D12MTL_ATOMIC64_EMU");
    return v && (*v == '1' || *v == '2');
  }();
  return on;
}

} // namespace d3d12mtl::backend
