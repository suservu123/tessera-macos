#include "state_object.hpp"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <unordered_set>

namespace d3d12mtl {

namespace {

constexpr uint32_t kKindRayGen = 0;
constexpr uint32_t kKindMiss = 1;
constexpr uint32_t kKindCallable = 2;
constexpr uint32_t kKindTriHitGroup = 3;
constexpr uint32_t kKindProcHitGroup = 4;
constexpr uint32_t kKindUngroupedCH = 5;
constexpr uint32_t kKindUngroupedAH = 6;
constexpr uint32_t kKindUngroupedIS = 7;

constexpr UINT64 kDefaultShaderStack = 256ull;

bool is_hit_component_kind(uint32_t k) {
  return k == kKindUngroupedCH || k == kKindUngroupedAH || k == kKindUngroupedIS;
}

bool is_identifiable_kind(uint32_t k) {
  return k == kKindRayGen || k == kKindMiss || k == kKindCallable || k == kKindTriHitGroup || k == kKindProcHitGroup;
}

bool same_rs(const RsRef &a, const RsRef &b) { return rootsig_content_equals(a.p, b.p); }

template <class T, class Eq>
bool apply_explicit_assoc(RtAssocSlot<T> &slot, const T &val, bool from_direct_lib, Eq eq) {
  if (slot.has && slot.locked) {
    if (from_direct_lib) return true;
    return eq(slot.val, val);
  }
  if (slot.has && slot.from_direct_lib) {
    if (!from_direct_lib) {
      slot.val = val;
      slot.locked = true;
      slot.from_direct_lib = false;
      return true;
    }
    return eq(slot.val, val);
  }
  slot.has = true;
  slot.val = val;
  slot.locked = !from_direct_lib;
  slot.from_direct_lib = from_direct_lib;
  return true;
}

template <class T, class Eq>
void apply_default_assoc(RtAssocSlot<T> &slot, const T &val, bool from_top_level, Eq) {
  if (slot.has && slot.locked) return;
  if (from_top_level) {
    slot.has = true;
    slot.val = val;
    slot.locked = false;
    slot.from_direct_lib = false;
  } else if (!slot.has) {
    slot.has = true;
    slot.val = val;
    slot.locked = false;
    slot.from_direct_lib = false;
  }
}

template <class T, class Eq> struct DefaultCand {
  bool has_explicit_default = false;
  bool explicit_conflict = false;
  T explicit_val{};
  bool has_implicit = false;
  bool implicit_conflict = false;
  T implicit_val{};
  Eq eq;

  explicit DefaultCand(Eq e) : eq(e) {}

  void add_explicit(const T &v) {
    if (!has_explicit_default) {
      has_explicit_default = true;
      explicit_val = v;
    } else if (!eq(explicit_val, v)) {
      explicit_conflict = true;
    }
  }
  void add_implicit(const T &v) {
    if (!has_implicit) {
      has_implicit = true;
      implicit_val = v;
    } else if (!eq(implicit_val, v)) {
      implicit_conflict = true;
    }
  }
  bool resolve(T &out) const {
    if (has_explicit_default) {
      if (explicit_conflict) return false;
      out = explicit_val;
      return true;
    }
    if (has_implicit && !implicit_conflict) {
      out = implicit_val;
      return true;
    }
    return false;
  }
};

std::string to_lower_ascii(std::string s) {
  for (char &c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

bool rdat_shader_kind_to_rt(uint32_t sk, uint32_t &out_kind) {
  switch (sk) {
  case 7: out_kind = kKindRayGen; return true;
  case 8: out_kind = kKindUngroupedIS; return true;
  case 9: out_kind = kKindUngroupedAH; return true;
  case 10: out_kind = kKindUngroupedCH; return true;
  case 11: out_kind = kKindMiss; return true;
  case 12: out_kind = kKindCallable; return true;
  default: return false;
  }
}

RsRef make_embedded_rs(Device *dev, const std::vector<uint8_t> &blob) {
  if (blob.empty()) return {};
  const bool is_dxbc = blob.size() >= 4 && memcmp(blob.data(), "DXBC", 4) == 0;
  RootSignature *rs = new RootSignature(dev, blob.data(), blob.size(), !is_dxbc);
  if (FAILED(rs->init())) {
    rs->Release();
    return {};
  }
  RsRef ref(rs);
  rs->Release();
  return ref;
}

bool is_intrinsic_dep(const std::string &n) {
  return n.rfind("dx.op.", 0) == 0 || n.rfind("llvm.", 0) == 0;
}

}

HRESULT STDMETHODCALLTYPE StateObjectPropertiesTearoff::QueryInterface(REFIID riid, void **ppv) {
  return owner_->QueryInterface(riid, ppv);
}
ULONG STDMETHODCALLTYPE StateObjectPropertiesTearoff::AddRef() { return owner_->AddRef(); }
ULONG STDMETHODCALLTYPE StateObjectPropertiesTearoff::Release() { return owner_->Release(); }
void *STDMETHODCALLTYPE StateObjectPropertiesTearoff::GetShaderIdentifier(LPCWSTR pExportName) {
  return owner_->get_shader_identifier(pExportName);
}
UINT64 STDMETHODCALLTYPE StateObjectPropertiesTearoff::GetShaderStackSize(LPCWSTR pExportName) {
  return owner_->get_shader_stack_size(pExportName);
}
UINT64 STDMETHODCALLTYPE StateObjectPropertiesTearoff::GetPipelineStackSize() {
  return owner_->get_pipeline_stack_size();
}
void STDMETHODCALLTYPE StateObjectPropertiesTearoff::SetPipelineStackSize(UINT64 PipelineStackSizeInBytes) {
  owner_->set_pipeline_stack_size(PipelineStackSizeInBytes);
}

StateObject::StateObject(Device *device, D3D12_STATE_OBJECT_TYPE type) : ComObject(device), type_(type) {}

StateObject::~StateObject() {
  if (backend_handle_) {
    d3dmtl_rt_pso_destroy a = {};
    a.device = device()->handle();
    a.rt_pso = backend_handle_;
    backend_call(D3DMTL_CALL_RT_PSO_DESTROY, &a);
    backend_handle_ = 0;
  }
  for (StateObject *p : kept_parents_) p->Release();
  kept_parents_.clear();
  kept_compiled_.clear();
  exports_.clear();
  named_subobjects_.clear();
  retained_roots_.clear();
}

HRESULT STDMETHODCALLTYPE StateObject::QueryInterface(REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  if (riid == __uuidof(ID3D12StateObjectProperties)) {
    AddRef();
    *ppv = static_cast<ID3D12StateObjectProperties *>(&props_tearoff_);
    return S_OK;
  }
  return ComObject::QueryInterface(riid, ppv);
}

void *StateObject::get_shader_identifier(LPCWSTR name) const {
  if (!name) return nullptr;
  std::string key = dxr_wstr_to_utf8(name);
  auto it = export_map_.find(key);
  if (it == export_map_.end()) return nullptr;
  const RtExportRecord &rec = exports_[it->second];
  if (!rec.resolved || !rec.compiled || !is_identifiable_kind(rec.kind)) return nullptr;
  return const_cast<uint8_t *>(rec.compiled->identifier.data());
}

UINT64 StateObject::get_shader_stack_size(LPCWSTR name) const {
  if (!name) return 0xffffffffull;
  std::string key = dxr_wstr_to_utf8(name);
  size_t sep = key.find("::");
  if (sep != std::string::npos) {
    std::string hg_name = key.substr(0, sep);
    std::string stage = to_lower_ascii(key.substr(sep + 2));
    auto it = export_map_.find(hg_name);
    if (it == export_map_.end()) return 0xffffffffull;
    const RtExportRecord &rec = exports_[it->second];
    if (rec.kind != kKindTriHitGroup && rec.kind != kKindProcHitGroup) return 0xffffffffull;
    if (stage == "closesthit" && !rec.ch_name.empty()) return kDefaultShaderStack;
    if (stage == "anyhit" && !rec.ah_name.empty()) return kDefaultShaderStack;
    if (stage == "intersection" && !rec.is_name.empty()) return kDefaultShaderStack;
    return 0xffffffffull;
  }
  auto it = export_map_.find(key);
  if (it == export_map_.end()) return 0xffffffffull;
  const RtExportRecord &rec = exports_[it->second];
  if (rec.kind == kKindRayGen || rec.kind == kKindMiss || rec.kind == kKindCallable) return kDefaultShaderStack;
  return 0xffffffffull;
}

HRESULT StateObject::init_create(const D3D12_STATE_OBJECT_DESC *desc) {
  if (!desc) return E_INVALIDARG;
  if (desc->Type != D3D12_STATE_OBJECT_TYPE_COLLECTION && desc->Type != D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE)
    return E_INVALIDARG;
  if (desc->NumSubobjects && !desc->pSubobjects) return E_INVALIDARG;
  return build_impl(desc, nullptr);
}

HRESULT StateObject::init_add(const D3D12_STATE_OBJECT_DESC *addition, StateObject *parent) {
  if (!addition || !parent) return E_INVALIDARG;
  if (addition->Type != D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE ||
      parent->type_ != D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE)
    return E_INVALIDARG;
  if (!(parent->state_flags_ & D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS)) return E_INVALIDARG;
  if (addition->NumSubobjects && !addition->pSubobjects) return E_INVALIDARG;
  return build_impl(addition, parent);
}

HRESULT StateObject::build_impl(const D3D12_STATE_OBJECT_DESC *desc, StateObject *parent) {
  const bool is_collection = (type_ == D3D12_STATE_OBJECT_TYPE_COLLECTION);
  const bool allow_preview = device()->experimental_shader_models();

  struct TopSub {
    D3D12_STATE_SUBOBJECT_TYPE type;
    const void *ptr;
    const D3D12_STATE_SUBOBJECT *raw;
    RtShaderCfg shader_cfg;
    RtPipelineCfg pipeline_cfg;
    RsRef rs;
    uint32_t state_flags = 0;
  };
  std::vector<TopSub> top_subs(desc->NumSubobjects);
  std::unordered_map<const D3D12_STATE_SUBOBJECT *, size_t> ptr_to_top;

  for (UINT i = 0; i < desc->NumSubobjects; i++) {
    const D3D12_STATE_SUBOBJECT &so = desc->pSubobjects[i];
    if (!so.pDesc) return E_INVALIDARG;
    top_subs[i].type = so.Type;
    top_subs[i].ptr = so.pDesc;
    top_subs[i].raw = &so;
    ptr_to_top[&so] = i;
    switch (so.Type) {
    case D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG: {
      const auto *c = static_cast<const D3D12_STATE_OBJECT_CONFIG *>(so.pDesc);
      top_subs[i].state_flags = c->Flags;
      state_flags_ |= c->Flags;
      break;
    }
    case D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE: {
      const auto *g = static_cast<const D3D12_GLOBAL_ROOT_SIGNATURE *>(so.pDesc);
      if (!g->pGlobalRootSignature) return E_INVALIDARG;
      auto *rs = static_cast<RootSignature *>(g->pGlobalRootSignature);
      if (rs->flags() & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE) return E_INVALIDARG;
      top_subs[i].rs = RsRef(rs);
      retained_roots_.push_back(top_subs[i].rs);
      break;
    }
    case D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE: {
      const auto *l = static_cast<const D3D12_LOCAL_ROOT_SIGNATURE *>(so.pDesc);
      if (!l->pLocalRootSignature) return E_INVALIDARG;
      auto *rs = static_cast<RootSignature *>(l->pLocalRootSignature);
      if (!(rs->flags() & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE)) return E_INVALIDARG;
      top_subs[i].rs = RsRef(rs);
      retained_roots_.push_back(top_subs[i].rs);
      break;
    }
    case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG: {
      const auto *sc = static_cast<const D3D12_RAYTRACING_SHADER_CONFIG *>(so.pDesc);
      top_subs[i].shader_cfg = {true, sc->MaxPayloadSizeInBytes, sc->MaxAttributeSizeInBytes};
      break;
    }
    case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG: {
      const auto *pc = static_cast<const D3D12_RAYTRACING_PIPELINE_CONFIG *>(so.pDesc);
      if (pc->MaxTraceRecursionDepth > D3D12_RAYTRACING_MAX_DECLARABLE_TRACE_RECURSION_DEPTH) return E_INVALIDARG;
      top_subs[i].pipeline_cfg = {true, pc->MaxTraceRecursionDepth, 0};
      break;
    }
    case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1: {
      const auto *pc = static_cast<const D3D12_RAYTRACING_PIPELINE_CONFIG1 *>(so.pDesc);
      if (pc->MaxTraceRecursionDepth > D3D12_RAYTRACING_MAX_DECLARABLE_TRACE_RECURSION_DEPTH) return E_INVALIDARG;
      top_subs[i].pipeline_cfg = {true, pc->MaxTraceRecursionDepth, pc->Flags};
      break;
    }
    case D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY:
    case D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION:
    case D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION:
    case D3D12_STATE_SUBOBJECT_TYPE_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION:
    case D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP:
    case D3D12_STATE_SUBOBJECT_TYPE_NODE_MASK:
      break;
    default:
      return E_INVALIDARG;
    }
  }

  struct LibEmbeddedAssoc {
    std::string subobject_name;
    std::vector<std::string> exports;
  };
  std::vector<LibEmbeddedAssoc> direct_lib_assocs;
  std::vector<RtNamedSubobject> direct_lib_default_subs;

  std::unordered_map<std::string, size_t> direct_lib_named_idx;
  std::vector<RtNamedSubobject> direct_lib_named;

  auto register_named_sub = [&](const std::string &name, const RtNamedSubobject &ns, bool from_direct_lib) -> bool {
    if (name.empty()) return true;
    auto it = named_subobjects_.find(name);
    if (it != named_subobjects_.end()) {
      if (it->second.kind != ns.kind) return false;
      if (ns.kind == 9 && it->second.shader_cfg != ns.shader_cfg) return false;
      if ((ns.kind == 10 || ns.kind == 12) && it->second.pipeline_cfg != ns.pipeline_cfg) return false;
      if ((ns.kind == 1 || ns.kind == 2) && !same_rs(it->second.rs, ns.rs)) return false;
    } else {
      named_subobjects_[name] = ns;
    }
    if (from_direct_lib) {
      direct_lib_named_idx[name] = direct_lib_named.size();
      direct_lib_named.push_back(ns);
    }
    return true;
  };

  auto add_export = [&](RtExportRecord rec) -> bool {
    if (export_map_.count(rec.export_name)) return false;
    size_t idx = exports_.size();
    export_map_[rec.export_name] = idx;
    exports_.push_back(std::move(rec));
    return true;
  };

  for (UINT i = 0; i < desc->NumSubobjects; i++) {
    const auto &ts = top_subs[i];
    if (ts.type == D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY) {
      const auto *ld = static_cast<const D3D12_DXIL_LIBRARY_DESC *>(ts.ptr);
      auto parsed = std::make_shared<ParsedDxilLibrary>();
      if (!parse_dxil_library_rdat(ld->DXILLibrary.pShaderBytecode, ld->DXILLibrary.BytecodeLength, allow_preview,
                                   *parsed)) {
        D3D12MTL_LOG("StateObject: parse_dxil_library_rdat failed (len=%zu)", (size_t)ld->DXILLibrary.BytecodeLength);
        return E_INVALIDARG;
      }

      std::unordered_map<std::string, size_t> fn_by_name;
      for (size_t fi = 0; fi < parsed->functions.size(); fi++) {
        const auto &f = parsed->functions[fi];
        if (!f.unmangled_name.empty()) fn_by_name[f.unmangled_name] = fi;
        if (!f.name.empty()) fn_by_name[f.name] = fi;
      }
      std::unordered_map<std::string, size_t> sub_by_name;
      for (size_t si = 0; si < parsed->subobjects.size(); si++) {
        if (!parsed->subobjects[si].name.empty()) sub_by_name[parsed->subobjects[si].name] = si;
      }

      auto ingest_subobject = [&](const RdatSubobject &rs, const std::string &export_name) -> bool {
        switch (rs.kind) {
        case 0:
          state_flags_ |= rs.u32_a;
          return true;
        case 1:
        case 2: {
          RsRef rref = make_embedded_rs(device(), rs.rs_blob);
          if (!rref) return false;
          if (rs.kind == 1 && (rref.p->flags() & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE)) return false;
          if (rs.kind == 2 && !(rref.p->flags() & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE)) return false;
          retained_roots_.push_back(rref);
          RtNamedSubobject ns;
          ns.kind = rs.kind;
          ns.rs = rref;
          if (!register_named_sub(export_name, ns, true)) return false;
          direct_lib_default_subs.push_back(ns);
          return true;
        }
        case 8: {
          LibEmbeddedAssoc a;
          a.subobject_name = rs.assoc_subobject;
          a.exports = rs.assoc_exports;
          direct_lib_assocs.push_back(std::move(a));
          return true;
        }
        case 9: {
          RtNamedSubobject ns;
          ns.kind = 9;
          ns.shader_cfg = {true, rs.u32_a, rs.u32_b};
          if (!register_named_sub(export_name, ns, true)) return false;
          direct_lib_default_subs.push_back(ns);
          return true;
        }
        case 10: {
          if (rs.u32_a > D3D12_RAYTRACING_MAX_DECLARABLE_TRACE_RECURSION_DEPTH) return false;
          RtNamedSubobject ns;
          ns.kind = 10;
          ns.pipeline_cfg = {true, rs.u32_a, 0};
          if (!register_named_sub(export_name, ns, true)) return false;
          direct_lib_default_subs.push_back(ns);
          return true;
        }
        case 12: {
          if (rs.u32_a > D3D12_RAYTRACING_MAX_DECLARABLE_TRACE_RECURSION_DEPTH) return false;
          RtNamedSubobject ns;
          ns.kind = 12;
          ns.pipeline_cfg = {true, rs.u32_a, rs.u32_b};
          if (!register_named_sub(export_name, ns, true)) return false;
          direct_lib_default_subs.push_back(ns);
          return true;
        }
        case 11: {
          RtExportRecord rec;
          rec.export_name = export_name;
          rec.kind = (rs.u32_a == 1u) ? kKindProcHitGroup : kKindTriHitGroup;
          rec.hg_type = rs.u32_a;
          rec.ah_name = rs.hg_anyhit;
          rec.ch_name = rs.hg_closesthit;
          rec.is_name = rs.hg_intersection;
          return add_export(std::move(rec));
        }
        default:
          return true;
        }
      };

      auto ingest_function = [&](const RdatFunction &fn, const std::string &export_name) -> bool {
        if (fn.shader_kind == 6u) {
          RtHelperFunc hf;
          hf.mangled_name = fn.name;
          hf.unmangled_name = export_name;
          hf.lib = parsed;
          hf.fn = fn;
          helpers_.push_back(std::move(hf));
          return true;
        }
        uint32_t rk = 0;
        if (!rdat_shader_kind_to_rt(fn.shader_kind, rk)) return true;
        RtExportRecord rec;
        rec.export_name = export_name;
        rec.kind = rk;
        rec.lib = parsed;
        rec.fn = fn;
        return add_export(std::move(rec));
      };

      if (ld->NumExports == 0) {
        for (const auto &f : parsed->functions) {
          if (!ingest_function(f, f.unmangled_name)) return E_INVALIDARG;
        }
        for (const auto &s : parsed->subobjects) {
          if (!ingest_subobject(s, s.name)) return E_INVALIDARG;
        }
      } else {
        if (!ld->pExports) return E_INVALIDARG;
        for (UINT ei = 0; ei < ld->NumExports; ei++) {
          const D3D12_EXPORT_DESC &ed = ld->pExports[ei];
          if (!ed.Name) return E_INVALIDARG;
          std::string exp_name = dxr_wstr_to_utf8(ed.Name);
          std::string src_name = ed.ExportToRename ? dxr_wstr_to_utf8(ed.ExportToRename) : exp_name;
          auto fit = fn_by_name.find(src_name);
          if (fit != fn_by_name.end()) {
            if (!ingest_function(parsed->functions[fit->second], exp_name)) return E_INVALIDARG;
            continue;
          }
          auto sit = sub_by_name.find(src_name);
          if (sit != sub_by_name.end()) {
            if (!ingest_subobject(parsed->subobjects[sit->second], exp_name)) return E_INVALIDARG;
            continue;
          }
          return E_INVALIDARG;
        }
      }
    } else if (ts.type == D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP) {
      const auto *hg = static_cast<const D3D12_HIT_GROUP_DESC *>(ts.ptr);
      if (!hg->HitGroupExport) return E_INVALIDARG;
      RtExportRecord rec;
      rec.export_name = dxr_wstr_to_utf8(hg->HitGroupExport);
      rec.hg_type = (uint32_t)hg->Type;
      rec.kind = (hg->Type == D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE) ? kKindProcHitGroup : kKindTriHitGroup;
      if (hg->AnyHitShaderImport) rec.ah_name = dxr_wstr_to_utf8(hg->AnyHitShaderImport);
      if (hg->ClosestHitShaderImport) rec.ch_name = dxr_wstr_to_utf8(hg->ClosestHitShaderImport);
      if (hg->IntersectionShaderImport) rec.is_name = dxr_wstr_to_utf8(hg->IntersectionShaderImport);
      if (hg->Type == D3D12_HIT_GROUP_TYPE_TRIANGLES && !rec.is_name.empty()) return E_INVALIDARG;
      if (!add_export(std::move(rec))) return E_INVALIDARG;
    } else if (ts.type == D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION) {
      const auto *ec = static_cast<const D3D12_EXISTING_COLLECTION_DESC *>(ts.ptr);
      if (!ec->pExistingCollection) return E_INVALIDARG;
      auto *col = static_cast<StateObject *>(ec->pExistingCollection);
      if (col->type_ != D3D12_STATE_OBJECT_TYPE_COLLECTION) return E_INVALIDARG;
      col->AddRef();
      kept_parents_.push_back(col);
      for (const auto &r : col->retained_roots_) retained_roots_.push_back(r);
      for (const auto &kv : col->named_subobjects_) {
        if (!register_named_sub(kv.first, kv.second, false)) return E_INVALIDARG;
      }
      if (col->state_flags_ & D3D12_STATE_OBJECT_FLAG_ALLOW_EXTERNAL_DEPENDENCIES_ON_LOCAL_DEFINITIONS) {
        for (const auto &hf : col->helpers_) helpers_.push_back(hf);
      }

      std::unordered_map<std::string, std::string> rename_map;
      auto import_export = [&](const RtExportRecord &src, const std::string &dst_name) -> bool {
        RtExportRecord rec = src;
        rec.export_name = dst_name;
        if (rec.compiled) kept_compiled_.push_back(rec.compiled);
        return add_export(std::move(rec));
      };
      if (ec->NumExports == 0) {
        for (const auto &ex : col->exports_) {
          if (!import_export(ex, ex.export_name)) return E_INVALIDARG;
          rename_map[ex.export_name] = ex.export_name;
        }
      } else {
        if (!ec->pExports) return E_INVALIDARG;
        for (UINT ei = 0; ei < ec->NumExports; ei++) {
          const D3D12_EXPORT_DESC &ed = ec->pExports[ei];
          if (!ed.Name) return E_INVALIDARG;
          std::string dst_name = dxr_wstr_to_utf8(ed.Name);
          std::string src_name = ed.ExportToRename ? dxr_wstr_to_utf8(ed.ExportToRename) : dst_name;
          auto it = col->export_map_.find(src_name);
          if (it != col->export_map_.end()) {
            if (!import_export(col->exports_[it->second], dst_name)) return E_INVALIDARG;
            rename_map[src_name] = dst_name;
            continue;
          }
          if (col->named_subobjects_.count(src_name)) {
            if (dst_name != src_name) {
              if (!register_named_sub(dst_name, col->named_subobjects_.at(src_name), false)) return E_INVALIDARG;
            }
            continue;
          }
          bool found_helper = false;
          for (const auto &hf : col->helpers_) {
            if (hf.unmangled_name == src_name || hf.mangled_name == src_name) {
              if (col->state_flags_ & D3D12_STATE_OBJECT_FLAG_ALLOW_EXTERNAL_DEPENDENCIES_ON_LOCAL_DEFINITIONS) {
                found_helper = true;
              }
              break;
            }
          }
          if (!found_helper) return E_INVALIDARG;
        }
      }
      for (const auto &ua : col->unresolved_assocs_) {
        auto rit = rename_map.find(ua.export_name);
        if (rit != rename_map.end()) {
          unresolved_assocs_.push_back({ua.subobject_name, rit->second});
        }
      }
    }
  }

  if (parent) {
    if (!(state_flags_ & D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS)) return E_INVALIDARG;
  }

  const bool allow_ext_deps =
      is_collection && ((state_flags_ & D3D12_STATE_OBJECT_FLAG_ALLOW_LOCAL_DEPENDENCIES_ON_EXTERNAL_DEFINITIONS) != 0);

  auto apply_sub_to_export = [&](size_t eidx, uint32_t kind, const RtShaderCfg &sc, const RtPipelineCfg &pc,
                                 const RsRef &rs, bool from_direct_lib) -> bool {
    RtExportRecord &rec = exports_[eidx];
    switch (kind) {
    case 9: return apply_explicit_assoc(rec.shader_cfg, sc, from_direct_lib, std::equal_to<RtShaderCfg>{});
    case 10:
    case 12: return apply_explicit_assoc(rec.pipeline_cfg, pc, from_direct_lib, std::equal_to<RtPipelineCfg>{});
    case 1: return apply_explicit_assoc(rec.global_rs, rs, from_direct_lib, same_rs);
    case 2: return apply_explicit_assoc(rec.local_rs, rs, from_direct_lib, same_rs);
    default: return true;
    }
  };

  DefaultCand<RtShaderCfg, std::equal_to<RtShaderCfg>> top_def_sc{std::equal_to<RtShaderCfg>{}};
  DefaultCand<RtPipelineCfg, std::equal_to<RtPipelineCfg>> top_def_pc{std::equal_to<RtPipelineCfg>{}};
  DefaultCand<RsRef, decltype(&same_rs)> top_def_grs{&same_rs};
  DefaultCand<RsRef, decltype(&same_rs)> top_def_lrs{&same_rs};

  std::unordered_set<size_t> associated_top_subs;
  std::unordered_set<size_t> unresolved_export_set;

  auto find_named_sub = [&](const std::string &name, RtNamedSubobject &out) -> bool {
    auto it = named_subobjects_.find(name);
    if (it == named_subobjects_.end()) return false;
    out = it->second;
    return true;
  };

  std::vector<RtUnresolvedAssoc> next_unresolved;
  for (const auto &ua : unresolved_assocs_) {
    auto eit = export_map_.find(ua.export_name);
    if (eit == export_map_.end()) continue;
    RtNamedSubobject ns;
    if (find_named_sub(ua.subobject_name, ns)) {
      if (!apply_sub_to_export(eit->second, ns.kind, ns.shader_cfg, ns.pipeline_cfg, ns.rs, false)) return E_INVALIDARG;
    } else {
      if (!allow_ext_deps) return E_INVALIDARG;
      next_unresolved.push_back(ua);
      unresolved_export_set.insert(eit->second);
    }
  }
  unresolved_assocs_ = std::move(next_unresolved);

  for (const auto &la : direct_lib_assocs) {
    RtNamedSubobject ns;
    bool found = find_named_sub(la.subobject_name, ns);
    if (la.exports.empty()) {
      if (!found) continue;
      continue;
    }
    for (const auto &en : la.exports) {
      auto eit = export_map_.find(en);
      if (eit == export_map_.end()) continue;
      if (!found) {
        if (!allow_ext_deps) return E_INVALIDARG;
        unresolved_assocs_.push_back({la.subobject_name, en});
        unresolved_export_set.insert(eit->second);
        continue;
      }
      if (!apply_sub_to_export(eit->second, ns.kind, ns.shader_cfg, ns.pipeline_cfg, ns.rs, true)) return E_INVALIDARG;
    }
  }

  for (UINT i = 0; i < desc->NumSubobjects; i++) {
    const auto &ts = top_subs[i];
    if (ts.type == D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION) {
      const auto *a = static_cast<const D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION *>(ts.ptr);
      if (!a->pSubobjectToAssociate) return E_INVALIDARG;
      TopSub ext_target{};
      const TopSub *target_ptr = nullptr;
      auto pit = ptr_to_top.find(a->pSubobjectToAssociate);
      if (pit != ptr_to_top.end()) {
        target_ptr = &top_subs[pit->second];
        associated_top_subs.insert(pit->second);
      } else {
        for (size_t ti = 0; ti < top_subs.size(); ti++) {
          if (top_subs[ti].type == a->pSubobjectToAssociate->Type &&
              top_subs[ti].ptr == a->pSubobjectToAssociate->pDesc) {
            target_ptr = &top_subs[ti];
            associated_top_subs.insert(ti);
            break;
          }
        }
        if (!target_ptr) {
          const D3D12_STATE_SUBOBJECT &eso = *a->pSubobjectToAssociate;
          if (!eso.pDesc) return E_INVALIDARG;
          ext_target.type = eso.Type;
          ext_target.ptr = eso.pDesc;
          if (eso.Type == D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG) {
            const auto *sc = static_cast<const D3D12_RAYTRACING_SHADER_CONFIG *>(eso.pDesc);
            ext_target.shader_cfg = {true, sc->MaxPayloadSizeInBytes, sc->MaxAttributeSizeInBytes};
          } else if (eso.Type == D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG) {
            const auto *pc = static_cast<const D3D12_RAYTRACING_PIPELINE_CONFIG *>(eso.pDesc);
            ext_target.pipeline_cfg = {true, pc->MaxTraceRecursionDepth, 0};
          } else if (eso.Type == D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1) {
            const auto *pc = static_cast<const D3D12_RAYTRACING_PIPELINE_CONFIG1 *>(eso.pDesc);
            ext_target.pipeline_cfg = {true, pc->MaxTraceRecursionDepth, pc->Flags};
          } else if (eso.Type == D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE) {
            const auto *g = static_cast<const D3D12_GLOBAL_ROOT_SIGNATURE *>(eso.pDesc);
            if (!g->pGlobalRootSignature) return E_INVALIDARG;
            ext_target.rs = RsRef(static_cast<RootSignature *>(g->pGlobalRootSignature));
            retained_roots_.push_back(ext_target.rs);
          } else if (eso.Type == D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE) {
            const auto *l = static_cast<const D3D12_LOCAL_ROOT_SIGNATURE *>(eso.pDesc);
            if (!l->pLocalRootSignature) return E_INVALIDARG;
            ext_target.rs = RsRef(static_cast<RootSignature *>(l->pLocalRootSignature));
            retained_roots_.push_back(ext_target.rs);
          }
          target_ptr = &ext_target;
        }
      }
      const TopSub &target = *target_ptr;
      uint32_t kind = 0xffffffffu;
      if (target.type == D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG) kind = 9;
      else if (target.type == D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG) kind = 10;
      else if (target.type == D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1) kind = 12;
      else if (target.type == D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE) kind = 1;
      else if (target.type == D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE) kind = 2;
      else continue;

      if (a->NumExports == 0) {
        if (kind == 9) top_def_sc.add_explicit(target.shader_cfg);
        else if (kind == 10 || kind == 12) top_def_pc.add_explicit(target.pipeline_cfg);
        else if (kind == 1) top_def_grs.add_explicit(target.rs);
        else if (kind == 2) top_def_lrs.add_explicit(target.rs);
      } else {
        if (!a->pExports) return E_INVALIDARG;
        for (UINT ei = 0; ei < a->NumExports; ei++) {
          if (!a->pExports[ei]) return E_INVALIDARG;
          std::string en = dxr_wstr_to_utf8(a->pExports[ei]);
          auto eit = export_map_.find(en);
          if (eit == export_map_.end()) continue;
          if (!apply_sub_to_export(eit->second, kind, target.shader_cfg, target.pipeline_cfg, target.rs, false))
            return E_INVALIDARG;
        }
      }
    } else if (ts.type == D3D12_STATE_SUBOBJECT_TYPE_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION) {
      const auto *a = static_cast<const D3D12_DXIL_SUBOBJECT_TO_EXPORTS_ASSOCIATION *>(ts.ptr);
      if (!a->SubobjectToAssociate) return E_INVALIDARG;
      std::string sname = dxr_wstr_to_utf8(a->SubobjectToAssociate);
      RtNamedSubobject ns;
      bool found = find_named_sub(sname, ns);
      if (a->NumExports == 0) {
        if (!found) {
          if (!allow_ext_deps) return E_INVALIDARG;
          continue;
        }
        if (ns.kind == 9) top_def_sc.add_explicit(ns.shader_cfg);
        else if (ns.kind == 10 || ns.kind == 12) top_def_pc.add_explicit(ns.pipeline_cfg);
        else if (ns.kind == 1) top_def_grs.add_explicit(ns.rs);
        else if (ns.kind == 2) top_def_lrs.add_explicit(ns.rs);
      } else {
        if (!a->pExports) return E_INVALIDARG;
        for (UINT ei = 0; ei < a->NumExports; ei++) {
          if (!a->pExports[ei]) return E_INVALIDARG;
          std::string en = dxr_wstr_to_utf8(a->pExports[ei]);
          auto eit = export_map_.find(en);
          if (eit == export_map_.end()) {
            if (!found && !allow_ext_deps) return E_INVALIDARG;
            continue;
          }
          if (!found) {
            if (!allow_ext_deps) return E_INVALIDARG;
            unresolved_assocs_.push_back({sname, en});
            unresolved_export_set.insert(eit->second);
            continue;
          }
          if (!apply_sub_to_export(eit->second, ns.kind, ns.shader_cfg, ns.pipeline_cfg, ns.rs, false))
            return E_INVALIDARG;
        }
      }
    }
  }

  for (UINT i = 0; i < desc->NumSubobjects; i++) {
    if (associated_top_subs.count(i)) continue;
    const auto &ts = top_subs[i];
    if (ts.type == D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG) top_def_sc.add_implicit(ts.shader_cfg);
    else if (ts.type == D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG ||
             ts.type == D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1)
      top_def_pc.add_implicit(ts.pipeline_cfg);
    else if (ts.type == D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE) top_def_grs.add_implicit(ts.rs);
    else if (ts.type == D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE) top_def_lrs.add_implicit(ts.rs);
  }

  DefaultCand<RtShaderCfg, std::equal_to<RtShaderCfg>> lib_def_sc{std::equal_to<RtShaderCfg>{}};
  DefaultCand<RtPipelineCfg, std::equal_to<RtPipelineCfg>> lib_def_pc{std::equal_to<RtPipelineCfg>{}};
  DefaultCand<RsRef, decltype(&same_rs)> lib_def_grs{&same_rs};
  DefaultCand<RsRef, decltype(&same_rs)> lib_def_lrs{&same_rs};
  for (const auto &ns : direct_lib_default_subs) {
    if (ns.kind == 9) lib_def_sc.add_implicit(ns.shader_cfg);
    else if (ns.kind == 10 || ns.kind == 12) lib_def_pc.add_implicit(ns.pipeline_cfg);
    else if (ns.kind == 1) lib_def_grs.add_implicit(ns.rs);
    else if (ns.kind == 2) lib_def_lrs.add_implicit(ns.rs);
  }

  RtShaderCfg eff_top_sc{}, eff_lib_sc{};
  RtPipelineCfg eff_top_pc{}, eff_lib_pc{};
  RsRef eff_top_grs, eff_lib_grs, eff_top_lrs, eff_lib_lrs;
  bool has_top_sc = top_def_sc.resolve(eff_top_sc);
  bool has_top_pc = top_def_pc.resolve(eff_top_pc);
  bool has_top_grs = top_def_grs.resolve(eff_top_grs);
  bool has_top_lrs = top_def_lrs.resolve(eff_top_lrs);
  bool has_lib_sc = lib_def_sc.resolve(eff_lib_sc);
  bool has_lib_pc = lib_def_pc.resolve(eff_lib_pc);
  bool has_lib_grs = lib_def_grs.resolve(eff_lib_grs);
  bool has_lib_lrs = lib_def_lrs.resolve(eff_lib_lrs);

  for (auto &rec : exports_) {
    if (rec.resolved) continue;
    if (has_top_sc) apply_default_assoc(rec.shader_cfg, eff_top_sc, true, std::equal_to<RtShaderCfg>{});
    else if (has_lib_sc && !top_def_sc.has_implicit)
      apply_default_assoc(rec.shader_cfg, eff_lib_sc, false, std::equal_to<RtShaderCfg>{});

    if (has_top_pc) apply_default_assoc(rec.pipeline_cfg, eff_top_pc, true, std::equal_to<RtPipelineCfg>{});
    else if (has_lib_pc && !top_def_pc.has_implicit)
      apply_default_assoc(rec.pipeline_cfg, eff_lib_pc, false, std::equal_to<RtPipelineCfg>{});

    if (has_top_grs) apply_default_assoc(rec.global_rs, eff_top_grs, true, same_rs);
    else if (has_lib_grs && !top_def_grs.has_implicit) apply_default_assoc(rec.global_rs, eff_lib_grs, false, same_rs);

    if (has_top_lrs) apply_default_assoc(rec.local_rs, eff_top_lrs, true, same_rs);
    else if (has_lib_lrs && !top_def_lrs.has_implicit) apply_default_assoc(rec.local_rs, eff_lib_lrs, false, same_rs);
  }

  std::unordered_set<size_t> grouped_components;
  for (size_t i = 0; i < exports_.size(); i++) {
    const auto &rec = exports_[i];
    if (rec.kind != kKindTriHitGroup && rec.kind != kKindProcHitGroup) continue;
    auto mark_comp = [&](const std::string &cname) {
      if (cname.empty()) return;
      auto it = export_map_.find(cname);
      if (it == export_map_.end()) return;
      grouped_components.insert(it->second);
      auto &comp = exports_[it->second];
      if (!comp.shader_cfg.has && rec.shader_cfg.has) comp.shader_cfg = rec.shader_cfg;
      if (!comp.pipeline_cfg.has && rec.pipeline_cfg.has) comp.pipeline_cfg = rec.pipeline_cfg;
      if (!comp.global_rs.has && rec.global_rs.has) comp.global_rs = rec.global_rs;
      if (!comp.local_rs.has && rec.local_rs.has) comp.local_rs = rec.local_rs;
    };
    mark_comp(rec.ch_name);
    mark_comp(rec.ah_name);
    mark_comp(rec.is_name);
  }

  std::unordered_map<std::string, size_t> helper_map;
  for (size_t hi = 0; hi < helpers_.size(); hi++) {
    if (!helpers_[hi].mangled_name.empty()) helper_map[helpers_[hi].mangled_name] = hi;
    if (!helpers_[hi].unmangled_name.empty()) helper_map[helpers_[hi].unmangled_name] = hi;
  }

  auto resolve_fn_deps_and_resources = [&](const RdatFunction &fn, const std::shared_ptr<ParsedDxilLibrary> &own_lib,
                                           const RootSignature *grs, const RootSignature *lrs,
                                           std::vector<std::shared_ptr<ParsedDxilLibrary>> &extra_libs) -> bool {
    std::unordered_map<std::string, const RdatFunction *> own_defs;
    if (own_lib) {
      for (const auto &f : own_lib->functions) {
        if (!f.name.empty()) own_defs[f.name] = &f;
        if (!f.unmangled_name.empty()) own_defs[f.unmangled_name] = &f;
      }
    }
    std::unordered_set<std::string> visited;
    std::vector<const RdatFunction *> stack;
    stack.push_back(&fn);
    std::vector<RdatResource> all_res;

    while (!stack.empty()) {
      const RdatFunction *cur = stack.back();
      stack.pop_back();
      for (const auto &r : cur->resources) all_res.push_back(r);
      for (const auto &dep : cur->function_deps) {
        if (is_intrinsic_dep(dep)) continue;
        if (visited.count(dep)) continue;
        visited.insert(dep);
        auto oit = own_defs.find(dep);
        if (oit != own_defs.end()) {
          stack.push_back(oit->second);
          continue;
        }
        auto hit = helper_map.find(dep);
        if (hit == helper_map.end()) return false;
        const RtHelperFunc &hf = helpers_[hit->second];
        if (hf.lib && hf.lib != own_lib) {
          if (std::find(extra_libs.begin(), extra_libs.end(), hf.lib) == extra_libs.end()) extra_libs.push_back(hf.lib);
        }
        stack.push_back(&hf.fn);
      }
    }

    for (const auto &r : all_res) {
      if (!rootsig_covers_resource(grs, r) && !rootsig_covers_resource(lrs, r)) return false;
    }
    return true;
  };

  RtShaderCfg global_sc{};
  RtPipelineCfg global_pc{};
  if (parent) {
    global_sc = parent->pipeline_shader_cfg_;
    global_pc = parent->pipeline_cfg_;
  }

  auto check_global_cfg = [&](const RtShaderCfg &sc, const RtPipelineCfg &pc) -> bool {
    if (!sc.valid || !pc.valid) return false;
    if (!global_sc.valid) global_sc = sc;
    else if (global_sc != sc) return false;
    if (!global_pc.valid) global_pc = pc;
    else if (global_pc != pc) return false;
    return true;
  };

  struct CompilePlan {
    size_t export_idx = 0;
    uint32_t kind = 0;
    std::shared_ptr<ParsedDxilLibrary> main_lib;
    std::string ep_name;
    std::shared_ptr<ParsedDxilLibrary> ah_lib;
    std::string ah_ep;
    std::shared_ptr<ParsedDxilLibrary> is_lib;
    std::string is_ep;
    std::vector<std::shared_ptr<ParsedDxilLibrary>> helper_libs;
    RsRef grs;
    RsRef lrs;
    bool reused = false;
    d3dmtl_handle reused_export = 0;
  };
  std::vector<CompilePlan> plans;

  for (size_t i = 0; i < exports_.size(); i++) {
    RtExportRecord &rec = exports_[i];
    if (unresolved_export_set.count(i)) {
      if (!allow_ext_deps) return E_INVALIDARG;
      continue;
    }

    if (rec.resolved && rec.compiled && same_rs(rec.compiled->global_rs, rec.global_rs.val) &&
        same_rs(rec.compiled->local_rs, rec.local_rs.val)) {
      if (!check_global_cfg(rec.shader_cfg.val, rec.pipeline_cfg.val)) return E_INVALIDARG;
      if (is_identifiable_kind(rec.kind)) {
        CompilePlan cp;
        cp.export_idx = i;
        cp.kind = rec.kind;
        cp.reused = true;
        cp.reused_export = rec.compiled->backend_export;
        plans.push_back(std::move(cp));
      }
      continue;
    }
    if (rec.resolved && rec.compiled) {
      rec.compiled.reset();
      rec.resolved = false;
    }

    if (rec.kind == kKindRayGen || rec.kind == kKindMiss || rec.kind == kKindCallable || is_hit_component_kind(rec.kind)) {
      bool ok = rec.shader_cfg.has && rec.pipeline_cfg.has;
      std::vector<std::shared_ptr<ParsedDxilLibrary>> extra_libs;
      if (ok) {
        ok = resolve_fn_deps_and_resources(rec.fn, rec.lib, rec.global_rs.val.p, rec.local_rs.val.p, extra_libs);
      }
      if (!ok) {
        if (allow_ext_deps || (is_hit_component_kind(rec.kind) && grouped_components.count(i))) continue;
        return E_INVALIDARG;
      }
      if (!check_global_cfg(rec.shader_cfg.val, rec.pipeline_cfg.val)) return E_INVALIDARG;
      rec.resolved = true;
      if (is_identifiable_kind(rec.kind)) {
        CompilePlan cp;
        cp.export_idx = i;
        cp.kind = rec.kind;
        cp.main_lib = rec.lib;
        cp.ep_name = rec.fn.unmangled_name;
        cp.helper_libs = std::move(extra_libs);
        cp.grs = rec.global_rs.val;
        cp.lrs = rec.local_rs.val;
        plans.push_back(std::move(cp));
      }
    } else if (rec.kind == kKindTriHitGroup || rec.kind == kKindProcHitGroup) {
      auto find_comp = [&](const std::string &cname, uint32_t want_kind) -> const RtExportRecord * {
        if (cname.empty()) return nullptr;
        auto it = export_map_.find(cname);
        if (it == export_map_.end()) return nullptr;
        if (exports_[it->second].kind != want_kind) return nullptr;
        return &exports_[it->second];
      };
      const RtExportRecord *ch = rec.ch_name.empty() ? nullptr : find_comp(rec.ch_name, kKindUngroupedCH);
      const RtExportRecord *ah = rec.ah_name.empty() ? nullptr : find_comp(rec.ah_name, kKindUngroupedAH);
      const RtExportRecord *is = rec.is_name.empty() ? nullptr : find_comp(rec.is_name, kKindUngroupedIS);
      bool missing = (!rec.ch_name.empty() && !ch) || (!rec.ah_name.empty() && !ah) || (!rec.is_name.empty() && !is);
      if (missing) {
        if (allow_ext_deps) continue;
        return E_INVALIDARG;
      }
      RtShaderCfg sc = rec.shader_cfg.has ? rec.shader_cfg.val
                                          : (ch && ch->shader_cfg.has ? ch->shader_cfg.val
                                                                      : (ah && ah->shader_cfg.has ? ah->shader_cfg.val
                                                                                                  : (is && is->shader_cfg.has ? is->shader_cfg.val : RtShaderCfg{})));
      RtPipelineCfg pc = rec.pipeline_cfg.has ? rec.pipeline_cfg.val
                                              : (ch && ch->pipeline_cfg.has ? ch->pipeline_cfg.val
                                                                            : (ah && ah->pipeline_cfg.has ? ah->pipeline_cfg.val
                                                                                                          : (is && is->pipeline_cfg.has ? is->pipeline_cfg.val : RtPipelineCfg{})));
      RsRef grs = rec.global_rs.has ? rec.global_rs.val
                                    : (ch && ch->global_rs.has ? ch->global_rs.val
                                                               : (ah && ah->global_rs.has ? ah->global_rs.val
                                                                                          : (is && is->global_rs.has ? is->global_rs.val : RsRef{})));
      RsRef lrs = rec.local_rs.has ? rec.local_rs.val
                                   : (ch && ch->local_rs.has ? ch->local_rs.val
                                                             : (ah && ah->local_rs.has ? ah->local_rs.val
                                                                                       : (is && is->local_rs.has ? is->local_rs.val : RsRef{})));

      bool ok = sc.valid && pc.valid;
      std::vector<std::shared_ptr<ParsedDxilLibrary>> extra_libs;
      if (ok && ch) ok = resolve_fn_deps_and_resources(ch->fn, ch->lib, grs.p, lrs.p, extra_libs);
      if (ok && ah) ok = resolve_fn_deps_and_resources(ah->fn, ah->lib, grs.p, lrs.p, extra_libs);
      if (ok && is) ok = resolve_fn_deps_and_resources(is->fn, is->lib, grs.p, lrs.p, extra_libs);
      if (!ok) {
        if (allow_ext_deps) continue;
        return E_INVALIDARG;
      }
      if (!check_global_cfg(sc, pc)) return E_INVALIDARG;
      rec.shader_cfg.has = true;
      rec.shader_cfg.val = sc;
      rec.pipeline_cfg.has = true;
      rec.pipeline_cfg.val = pc;
      rec.global_rs.has = (bool)grs;
      rec.global_rs.val = grs;
      rec.local_rs.has = (bool)lrs;
      rec.local_rs.val = lrs;
      rec.resolved = true;

      CompilePlan cp;
      cp.export_idx = i;
      cp.kind = rec.kind;
      if (ch) {
        cp.main_lib = ch->lib;
        cp.ep_name = ch->fn.unmangled_name;
      }
      if (ah) {
        cp.ah_lib = ah->lib;
        cp.ah_ep = ah->fn.unmangled_name;
      }
      if (is) {
        cp.is_lib = is->lib;
        cp.is_ep = is->fn.unmangled_name;
      }
      cp.helper_libs = std::move(extra_libs);
      cp.grs = grs;
      cp.lrs = lrs;
      plans.push_back(std::move(cp));
    }
  }

  for (auto &rec : exports_) {
    if (rec.shader_cfg.from_direct_lib) { rec.shader_cfg.locked = true; rec.shader_cfg.from_direct_lib = false; }
    if (rec.pipeline_cfg.from_direct_lib) { rec.pipeline_cfg.locked = true; rec.pipeline_cfg.from_direct_lib = false; }
    if (rec.global_rs.from_direct_lib) { rec.global_rs.locked = true; rec.global_rs.from_direct_lib = false; }
    if (rec.local_rs.from_direct_lib) { rec.local_rs.locked = true; rec.local_rs.from_direct_lib = false; }
  }

  if (parent) {
    parent->AddRef();
    kept_parents_.push_back(parent);
    for (const auto &r : parent->retained_roots_) retained_roots_.push_back(r);
    for (const auto &pex : parent->exports_) {
      if (export_map_.count(pex.export_name)) return E_INVALIDARG;
      size_t idx = exports_.size();
      export_map_[pex.export_name] = idx;
      exports_.push_back(pex);
      if (pex.compiled) {
        kept_compiled_.push_back(pex.compiled);
        if (is_identifiable_kind(pex.kind)) {
          CompilePlan cp;
          cp.export_idx = idx;
          cp.kind = pex.kind;
          cp.reused = true;
          cp.reused_export = pex.compiled->backend_export;
          plans.push_back(std::move(cp));
        }
      }
    }
  }

  pipeline_shader_cfg_ = global_sc;
  pipeline_cfg_ = global_pc;

  if (!plans.empty() || !is_collection) {
    std::vector<std::shared_ptr<ParsedDxilLibrary>> libs;
    std::unordered_map<const ParsedDxilLibrary *, uint32_t> lib_idx_map;
    auto intern_lib = [&](const std::shared_ptr<ParsedDxilLibrary> &l) -> uint32_t {
      if (!l) return UINT32_MAX;
      auto it = lib_idx_map.find(l.get());
      if (it != lib_idx_map.end()) return it->second;
      uint32_t id = (uint32_t)libs.size();
      lib_idx_map[l.get()] = id;
      libs.push_back(l);
      return id;
    };

    std::vector<uint32_t> helper_indices;
    std::vector<d3dmtl_rt_export_in> ein(plans.size());
    for (size_t i = 0; i < plans.size(); i++) {
      const auto &p = plans[i];
      d3dmtl_rt_export_in &e = ein[i];
      memset(&e, 0, sizeof(e));
      e.kind = p.kind;
      e.lib_idx = UINT32_MAX;
      e.ah_lib_idx = UINT32_MAX;
      e.is_lib_idx = UINT32_MAX;
      if (p.reused) {
        e.reused = 1;
        e.reused_export = p.reused_export;
      } else {
        e.lib_idx = intern_lib(p.main_lib);
        e.ah_lib_idx = intern_lib(p.ah_lib);
        e.is_lib_idx = intern_lib(p.is_lib);
        e.ep_name = p.ep_name.empty() ? 0 : (uint64_t)(uintptr_t)p.ep_name.c_str();
        e.ah_name = p.ah_ep.empty() ? 0 : (uint64_t)(uintptr_t)p.ah_ep.c_str();
        e.is_name = p.is_ep.empty() ? 0 : (uint64_t)(uintptr_t)p.is_ep.c_str();
        e.global_rs = p.grs ? p.grs.p->handle() : 0;
        e.local_rs = p.lrs ? p.lrs.p->handle() : 0;
        auto lib_has_ext_decl = [](const std::shared_ptr<ParsedDxilLibrary> &l) -> bool {
          if (!l) return false;
          std::unordered_set<std::string> defs;
          for (const auto &f : l->functions) {
            if (!f.name.empty()) defs.insert(f.name);
            if (!f.unmangled_name.empty()) defs.insert(f.unmangled_name);
          }
          for (const auto &f : l->functions) {
            for (const auto &dep : f.function_deps) {
              if (!is_intrinsic_dep(dep) && !defs.count(dep)) return true;
            }
          }
          return false;
        };
        if (lib_has_ext_decl(p.main_lib) || lib_has_ext_decl(p.ah_lib) || lib_has_ext_decl(p.is_lib)) e.pad0 = 1u;
        if (!p.helper_libs.empty()) {
          e.helper_lib_offset = (uint32_t)helper_indices.size();
          e.helper_lib_count = (uint32_t)p.helper_libs.size();
          for (const auto &hl : p.helper_libs) helper_indices.push_back(intern_lib(hl));
        }
      }
    }

    std::vector<d3dmtl_rt_lib_in> lib_in(libs.size());
    for (size_t i = 0; i < libs.size(); i++) {
      lib_in[i].dxil_ptr = (uint64_t)(uintptr_t)libs[i]->bytecode.data();
      lib_in[i].dxil_size = libs[i]->bytecode.size();
    }
    std::vector<d3dmtl_rt_export_out> eout(plans.size());

    d3dmtl_rt_pso_create req = {};
    req.device = device()->handle();
    req.is_collection = is_collection ? 1u : 0u;
    req.max_payload_bytes = global_sc.valid ? global_sc.max_payload : 0u;
    req.max_attr_bytes = global_sc.valid ? global_sc.max_attr : 8u;
    req.max_recursion_depth = global_pc.valid ? global_pc.max_depth : 1u;
    req.pipeline_flags = global_pc.valid ? global_pc.flags : 0u;
    req.num_libs = (uint32_t)lib_in.size();
    req.num_exports = (uint32_t)ein.size();
    req.num_helper_indices = (uint32_t)helper_indices.size();
    req.libs = lib_in.empty() ? 0 : (uint64_t)(uintptr_t)lib_in.data();
    req.helper_indices = helper_indices.empty() ? 0 : (uint64_t)(uintptr_t)helper_indices.data();
    req.exports = ein.empty() ? 0 : (uint64_t)(uintptr_t)ein.data();
    req.out_exports = eout.empty() ? 0 : (uint64_t)(uintptr_t)eout.data();

    uint32_t st = backend_call(D3DMTL_CALL_RT_PSO_CREATE, &req);
    if (st != D3DMTL_OK) {
      D3D12MTL_LOG("StateObject: rt_pso_create failed (st=0x%x, exports=%u)", st, req.num_exports);
      return E_INVALIDARG;
    }
    backend_handle_ = req.rt_pso;

    for (size_t i = 0; i < plans.size(); i++) {
      auto &rec = exports_[plans[i].export_idx];
      if (!plans[i].reused) {
        auto ce = std::make_shared<RtCompiledExport>();
        memcpy(ce->identifier.data(), eout[i].identifier, 32);
        ce->backend_export = eout[i].compiled_export;
        ce->global_rs = plans[i].grs;
        ce->local_rs = plans[i].lrs;
        rec.compiled = ce;
        kept_compiled_.push_back(std::move(ce));
      }
    }
  }

  if (parent) {
    pipeline_stack_size_ = parent->pipeline_stack_size_;
  } else if (!is_collection) {
    UINT64 rg_max = 0, ch_max = 0, ms_max = 0, is_max = 0, ah_max = 0, cb_max = 0;
    for (const auto &rec : exports_) {
      if (!rec.resolved) continue;
      if (rec.kind == kKindRayGen) rg_max = std::max(rg_max, kDefaultShaderStack);
      else if (rec.kind == kKindMiss) ms_max = std::max(ms_max, kDefaultShaderStack);
      else if (rec.kind == kKindCallable) cb_max = std::max(cb_max, kDefaultShaderStack);
      else if (rec.kind == kKindTriHitGroup || rec.kind == kKindProcHitGroup) {
        if (!rec.ch_name.empty()) ch_max = std::max(ch_max, kDefaultShaderStack);
        if (!rec.ah_name.empty()) ah_max = std::max(ah_max, kDefaultShaderStack);
        if (!rec.is_name.empty()) is_max = std::max(is_max, kDefaultShaderStack);
      }
    }
    const UINT R = pipeline_cfg_.valid ? pipeline_cfg_.max_depth : 0u;
    const UINT64 d1 = std::max({ch_max, ms_max, is_max + ah_max}) * std::min<UINT>(1u, R);
    const UINT64 dn = std::max(ch_max, ms_max) * (R > 0 ? (R - 1u) : 0u);
    pipeline_stack_size_ = rg_max + d1 + dn + 2ull * cb_max;
  }

  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::CreateStateObject(const D3D12_STATE_OBJECT_DESC *pDesc, REFIID riid,
                                                    void **ppStateObject) {
  if (ppStateObject) *ppStateObject = nullptr;
  if (!pDesc) return E_INVALIDARG;
  if (!ppStateObject) {
    auto *tmp = new StateObject(this, pDesc->Type);
    HRESULT hr = tmp->init_create(pDesc);
    tmp->Release();
    return SUCCEEDED(hr) ? S_FALSE : hr;
  }
  auto *obj = new StateObject(this, pDesc->Type);
  HRESULT hr = obj->init_create(pDesc);
  if (FAILED(hr)) {
    obj->Release();
    return hr;
  }
  hr = obj->QueryInterface(riid, ppStateObject);
  obj->Release();
  return hr;
}

HRESULT STDMETHODCALLTYPE Device::AddToStateObject(const D3D12_STATE_OBJECT_DESC *pAddition,
                                                   ID3D12StateObject *pStateObjectToGrowFrom, REFIID riid,
                                                   void **ppNewStateObject) {
  if (ppNewStateObject) *ppNewStateObject = nullptr;
  if (!pAddition || !pStateObjectToGrowFrom) return E_INVALIDARG;
  auto *parent = static_cast<StateObject *>(pStateObjectToGrowFrom);
  if (!ppNewStateObject) {
    auto *tmp = new StateObject(this, pAddition->Type);
    HRESULT hr = tmp->init_add(pAddition, parent);
    tmp->Release();
    return SUCCEEDED(hr) ? S_FALSE : hr;
  }
  auto *obj = new StateObject(this, pAddition->Type);
  HRESULT hr = obj->init_add(pAddition, parent);
  if (FAILED(hr)) {
    obj->Release();
    return hr;
  }
  hr = obj->QueryInterface(riid, ppNewStateObject);
  obj->Release();
  return hr;
}

}
