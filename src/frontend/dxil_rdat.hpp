#pragma once
#include "frontend.hpp"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl {

struct RdatResource {
  uint32_t cls = 4;
  uint32_t kind = 0;
  uint32_t id = 0;
  uint32_t space = 0;
  uint32_t lower_bound = 0;
  uint32_t upper_bound = 0;
  std::string name;
  uint32_t flags = 0;
};

struct RdatFunction {
  std::string name;
  std::string unmangled_name;
  std::vector<RdatResource> resources;
  std::vector<std::string> function_deps;
  uint32_t shader_kind = 16;
  uint32_t payload_bytes = 0;
  uint32_t attr_bytes = 0;
  uint32_t feature1 = 0;
  uint32_t feature2 = 0;
  uint32_t min_target = 0;
};

struct RdatSubobject {
  uint32_t kind = 0xffffffffu;
  std::string name;
  uint32_t u32_a = 0;
  uint32_t u32_b = 0;
  std::vector<uint8_t> rs_blob;
  std::string assoc_subobject;
  std::vector<std::string> assoc_exports;
  std::string hg_anyhit;
  std::string hg_closesthit;
  std::string hg_intersection;
};

struct ParsedDxilLibrary {
  std::vector<uint8_t> bytecode;
  std::vector<RdatFunction> functions;
  std::vector<RdatSubobject> subobjects;
};

std::string dxr_wstr_to_utf8(const wchar_t *w);
std::wstring dxr_utf8_to_wstr(const std::string &s);
bool parse_dxil_library_rdat(const void *ptr, size_t size, bool allow_preview, ParsedDxilLibrary &out);
bool rootsig_content_equals(const RootSignature *a, const RootSignature *b);
bool rootsig_covers_resource(const RootSignature *rs, const RdatResource &res);

}
