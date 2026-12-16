#pragma once
#include "frontend.hpp"
#include "dxil_rdat.hpp"
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace d3d12mtl {

struct RsRef {
  RootSignature *p = nullptr;
  RsRef() = default;
  explicit RsRef(RootSignature *r) : p(r) {
    if (p) p->internal_addref();
  }
  RsRef(const RsRef &o) : p(o.p) {
    if (p) p->internal_addref();
  }
  RsRef(RsRef &&o) noexcept : p(o.p) { o.p = nullptr; }
  ~RsRef() { reset(); }
  RsRef &operator=(const RsRef &o) {
    if (this != &o) {
      if (o.p) o.p->internal_addref();
      reset();
      p = o.p;
    }
    return *this;
  }
  RsRef &operator=(RsRef &&o) noexcept {
    if (this != &o) {
      reset();
      p = o.p;
      o.p = nullptr;
    }
    return *this;
  }
  void reset() {
    if (p) {
      p->internal_release();
      p = nullptr;
    }
  }
  explicit operator bool() const { return p != nullptr; }
};

struct RtShaderCfg {
  bool valid = false;
  uint32_t max_payload = 0;
  uint32_t max_attr = 0;
  bool operator==(const RtShaderCfg &o) const {
    return valid == o.valid && max_payload == o.max_payload && max_attr == o.max_attr;
  }
  bool operator!=(const RtShaderCfg &o) const { return !(*this == o); }
};

struct RtPipelineCfg {
  bool valid = false;
  uint32_t max_depth = 0;
  uint32_t flags = 0;
  bool operator==(const RtPipelineCfg &o) const {
    return valid == o.valid && max_depth == o.max_depth && flags == o.flags;
  }
  bool operator!=(const RtPipelineCfg &o) const { return !(*this == o); }
};

template <class T> struct RtAssocSlot {
  bool has = false;
  bool locked = false;
  bool from_direct_lib = false;
  T val{};
};

struct RtCompiledExport {
  std::array<uint8_t, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES> identifier{};
  d3dmtl_handle backend_export = 0;
  RsRef global_rs;
  RsRef local_rs;
};

struct RtExportRecord {
  std::string export_name;
  uint32_t kind = 0;
  std::shared_ptr<ParsedDxilLibrary> lib;
  RdatFunction fn;
  uint32_t hg_type = 0;
  std::string ch_name;
  std::string ah_name;
  std::string is_name;
  RtAssocSlot<RtShaderCfg> shader_cfg;
  RtAssocSlot<RtPipelineCfg> pipeline_cfg;
  RtAssocSlot<RsRef> global_rs;
  RtAssocSlot<RsRef> local_rs;
  bool resolved = false;
  std::shared_ptr<RtCompiledExport> compiled;
};

struct RtHelperFunc {
  std::string mangled_name;
  std::string unmangled_name;
  std::shared_ptr<ParsedDxilLibrary> lib;
  RdatFunction fn;
};

struct RtNamedSubobject {
  uint32_t kind = 0xffffffffu;
  RtShaderCfg shader_cfg;
  RtPipelineCfg pipeline_cfg;
  RsRef rs;
  uint32_t state_flags = 0;
};

struct RtUnresolvedAssoc {
  std::string subobject_name;
  std::string export_name;
};

class StateObject;

class StateObjectPropertiesTearoff final : public ID3D12StateObjectProperties {
public:
  explicit StateObjectPropertiesTearoff(StateObject *owner) : owner_(owner) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override;
  ULONG STDMETHODCALLTYPE AddRef() override;
  ULONG STDMETHODCALLTYPE Release() override;
  void *STDMETHODCALLTYPE GetShaderIdentifier(LPCWSTR pExportName) override;
  UINT64 STDMETHODCALLTYPE GetShaderStackSize(LPCWSTR pExportName) override;
  UINT64 STDMETHODCALLTYPE GetPipelineStackSize() override;
  void STDMETHODCALLTYPE SetPipelineStackSize(UINT64 PipelineStackSizeInBytes) override;

private:
  StateObject *owner_;
};

class StateObject final
    : public ComObject<DeviceChildBase<ObjectBase<ID3D12StateObject>>, ID3D12StateObject, ID3D12DeviceChild,
                       ID3D12Object> {
public:
  StateObject(Device *device, D3D12_STATE_OBJECT_TYPE type);
  ~StateObject() override;

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override;

  HRESULT init_create(const D3D12_STATE_OBJECT_DESC *desc);
  HRESULT init_add(const D3D12_STATE_OBJECT_DESC *addition, StateObject *parent);

  d3dmtl_handle backend_handle() const { return backend_handle_; }
  D3D12_STATE_OBJECT_TYPE type() const { return type_; }
  uint32_t state_flags() const { return state_flags_; }

  void *get_shader_identifier(LPCWSTR name) const;
  UINT64 get_shader_stack_size(LPCWSTR name) const;
  UINT64 get_pipeline_stack_size() const { return pipeline_stack_size_; }
  void set_pipeline_stack_size(UINT64 v) { pipeline_stack_size_ = v; }

private:
  friend class StateObjectPropertiesTearoff;
  HRESULT build_impl(const D3D12_STATE_OBJECT_DESC *desc, StateObject *parent);

  D3D12_STATE_OBJECT_TYPE type_ = D3D12_STATE_OBJECT_TYPE_COLLECTION;
  uint32_t state_flags_ = 0;
  RtShaderCfg pipeline_shader_cfg_{};
  RtPipelineCfg pipeline_cfg_{};
  UINT64 pipeline_stack_size_ = 0;
  d3dmtl_handle backend_handle_ = 0;

  std::vector<RtExportRecord> exports_;
  std::unordered_map<std::string, size_t> export_map_;
  std::vector<RtHelperFunc> helpers_;
  std::unordered_map<std::string, RtNamedSubobject> named_subobjects_;
  std::vector<RtUnresolvedAssoc> unresolved_assocs_;
  std::vector<RsRef> retained_roots_;
  std::vector<std::shared_ptr<RtCompiledExport>> kept_compiled_;
  std::vector<StateObject *> kept_parents_;
  StateObjectPropertiesTearoff props_tearoff_{this};
};

}
