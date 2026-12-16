#include "dxil_view_id.hpp"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

std::vector<std::string> split_vi_lines(const std::string &s) {
  std::vector<std::string> v;
  size_t a = 0;
  while (a <= s.size()) {
    size_t b = s.find('\n', a);
    if (b == std::string::npos) b = s.size();
    std::string line(s, a, b - a);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    v.push_back(std::move(line));
    if (b == s.size()) break;
    a = b + 1;
  }
  return v;
}

std::string join_vi_lines(const std::vector<std::string> &v) {
  std::string out;
  size_t total = 0;
  for (const auto &l : v) total += l.size() + 1;
  out.reserve(total);
  for (size_t i = 0; i < v.size(); i++) {
    out += v[i];
    if (i + 1 < v.size()) out.push_back('\n');
  }
  return out;
}

std::string trim_vi(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_vi_md(const std::string &body) {
  std::vector<std::string> elems;
  int depth = 0;
  bool in_str = false;
  size_t start = 0;
  for (size_t i = 0; i < body.size(); i++) {
    char c = body[i];
    if (c == '"' && (i == 0 || body[i - 1] != '\\')) in_str = !in_str;
    if (in_str) continue;
    if (c == '{' || c == '(' || c == '[') depth++;
    else if (c == '}' || c == ')' || c == ']') depth--;
    else if (c == ',' && depth == 0) {
      elems.push_back(trim_vi(body.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= body.size()) {
    std::string tail = trim_vi(body.substr(start));
    if (!tail.empty()) elems.push_back(std::move(tail));
  }
  return elems;
}

int parse_vi_md_ref(const std::string &tok) {
  if (tok.size() < 2 || tok[0] != '!') return -1;
  for (size_t i = 1; i < tok.size(); i++)
    if (!std::isdigit((unsigned char)tok[i])) return -1;
  return std::atoi(tok.c_str() + 1);
}

struct ViCtx {
  uint32_t view_id = 0;
  uint32_t vp_offset = 0;
  uint32_t rt_offset = 0;
  bool is_feeder = false;
  bool writes_vpi = false;
  bool writes_rtai = false;
};

thread_local ViCtx tl_vi;

int rewrite_view_instancing_ir(std::string &ir, std::string &) {
  auto lines = split_vi_lines(ir);
  std::map<int, std::string> md_body;
  std::map<int, size_t> md_line;
  int ep_id = -1;
  static const std::regex node_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  for (size_t i = 0; i < lines.size(); i++) {
    std::smatch m;
    if (lines[i].size() > 2 && lines[i][0] == '!' && std::isdigit((unsigned char)lines[i][1])) {
      if (std::regex_match(lines[i], m, node_re)) {
        int id = std::atoi(m[1].str().c_str());
        md_body[id] = m[2].str();
        md_line[id] = i;
      }
    } else if (lines[i].rfind("!dx.entryPoints", 0) == 0 && std::regex_search(lines[i], m, ep_re)) {
      ep_id = std::atoi(m[1].str().c_str());
    }
  }

  std::set<int> rtai_out_ids, vpi_out_ids;
  std::set<int> rtai_prim_ids, vpi_prim_ids;
  int props_id = -1;
  if (ep_id >= 0 && md_body.count(ep_id)) {
    auto ep_elems = split_vi_md(md_body[ep_id]);
    if (ep_elems.size() >= 5) {
      props_id = parse_vi_md_ref(ep_elems[4]);
      if (tl_vi.is_feeder) {
        int sig_id = parse_vi_md_ref(ep_elems[2]);
        if (sig_id >= 0 && md_body.count(sig_id)) {
          auto sig_elems = split_vi_md(md_body[sig_id]);
          auto scan_sig = [&](size_t idx, std::set<int> &rt_set, std::set<int> &vp_set) {
            if (sig_elems.size() <= idx) return;
            int list_id = parse_vi_md_ref(sig_elems[idx]);
            if (list_id < 0 || !md_body.count(list_id)) return;
            for (const auto &ref : split_vi_md(md_body[list_id])) {
              int rid = parse_vi_md_ref(ref);
              if (rid < 0 || !md_body.count(rid)) continue;
              auto fields = split_vi_md(md_body[rid]);
              if (fields.size() >= 4 && fields[0].rfind("i32 ", 0) == 0 && fields[3].rfind("i8 ", 0) == 0) {
                int sid = std::atoi(fields[0].c_str() + 4);
                int kind = std::atoi(fields[3].c_str() + 3);
                if (kind == 4 || fields[1] == "!\"SV_RenderTargetArrayIndex\"") {
                  rt_set.insert(sid);
                  tl_vi.writes_rtai = true;
                } else if (kind == 5 || fields[1] == "!\"SV_ViewportArrayIndex\"") {
                  vp_set.insert(sid);
                  tl_vi.writes_vpi = true;
                }
              }
            }
          };
          scan_sig(1, rtai_out_ids, vpi_out_ids);
          scan_sig(2, rtai_prim_ids, vpi_prim_ids);
        }
      }
    }
  }

  static const std::regex viewid_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+i32\s+@dx\.op\.viewID(?:\.i32)?\(i32\s+138\)(?:\s+#\d+)?(?:\s*,.*)?(?:\s*;.*)?$)");
  static const std::regex sto_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storeOutput\.i32\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*i32\s+([^)]+)\)(.*)$)");
  static const std::regex stpo_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storePrimitiveOutput\.i32\(i32\s+172,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*i32\s+([^,]+),\s*i32\s+([^)]+)\)(.*)$)");

  int edits = 0;
  int uid = 0;
  bool replaced_viewid = false;
  std::vector<std::string> out;
  out.reserve(lines.size() + 32);

  for (size_t i = 0; i < lines.size(); i++) {
    const std::string &l = lines[i];
    if (l.rfind("declare ", 0) == 0 && l.find("@dx.op.viewID") != std::string::npos) {
      replaced_viewid = true;
      continue;
    }
    std::smatch m;
    if (l.find("@dx.op.viewID") != std::string::npos && std::regex_match(l, m, viewid_re)) {
      out.push_back(m[1].str() + m[2].str() + " = add i32 0, " + std::to_string(tl_vi.view_id));
      replaced_viewid = true;
      edits++;
      continue;
    }
    if (tl_vi.is_feeder && l.find("@dx.op.storeOutput.i32(") != std::string::npos && std::regex_match(l, m, sto_re)) {
      int sid = std::atoi(m[2].str().c_str());
      uint32_t add_v = 0;
      if (rtai_out_ids.count(sid)) add_v = tl_vi.rt_offset;
      else if (vpi_out_ids.count(sid)) add_v = tl_vi.vp_offset;
      if (add_v != 0) {
        std::string tmp = "%__vi_off_" + std::to_string(++uid);
        out.push_back(m[1].str() + tmp + " = add i32 " + trim_vi(m[5].str()) + ", " + std::to_string(add_v));
        out.push_back(m[1].str() + "call void @dx.op.storeOutput.i32(i32 5, i32 " + m[2].str() + ", i32 " +
                      m[3].str() + ", i8 " + m[4].str() + ", i32 " + tmp + ")" + m[6].str());
        edits++;
        continue;
      }
    }
    if (tl_vi.is_feeder && l.find("@dx.op.storePrimitiveOutput.i32(") != std::string::npos &&
        std::regex_match(l, m, stpo_re)) {
      int sid = std::atoi(m[2].str().c_str());
      uint32_t add_v = 0;
      if (rtai_prim_ids.count(sid)) add_v = tl_vi.rt_offset;
      else if (vpi_prim_ids.count(sid)) add_v = tl_vi.vp_offset;
      if (add_v != 0) {
        std::string tmp = "%__vi_poff_" + std::to_string(++uid);
        out.push_back(m[1].str() + tmp + " = add i32 " + trim_vi(m[5].str()) + ", " + std::to_string(add_v));
        out.push_back(m[1].str() + "call void @dx.op.storePrimitiveOutput.i32(i32 172, i32 " + m[2].str() + ", i32 " +
                      m[3].str() + ", i8 " + m[4].str() + ", i32 " + tmp + ", i32 " + m[6].str() + ")" + m[7].str());
        edits++;
        continue;
      }
    }
    out.push_back(l);
  }

  if (replaced_viewid && props_id >= 0 && md_body.count(props_id)) {
    auto props = split_vi_md(md_body[props_id]);
    bool changed_flags = false;
    for (size_t k = 0; k + 1 < props.size(); k += 2) {
      if (props[k] == "i32 0" && props[k + 1].rfind("i64 ", 0) == 0) {
        uint64_t fl = std::strtoull(props[k + 1].c_str() + 4, nullptr, 10);
        uint64_t nfl = fl & ~(1ull << 21);
        if (nfl != fl) {
          props[k + 1] = "i64 " + std::to_string(nfl);
          changed_flags = true;
        }
        break;
      }
    }
    if (changed_flags) {
      std::string prefix = "!" + std::to_string(props_id) + " = !{";
      for (auto &l : out) {
        if (l.rfind(prefix, 0) == 0) {
          std::string rebuilt = prefix;
          for (size_t k = 0; k < props.size(); k++) {
            if (k) rebuilt += ", ";
            rebuilt += props[k];
          }
          rebuilt += "}";
          l = rebuilt;
          break;
        }
      }
    }
  }

  if (!edits) return 0;
  ir = join_vi_lines(out) + "\n";
  return edits;
}

}

bool dxil_patch_view_instancing(const void *code, size_t size, uint32_t view_id, uint32_t vp_offset, uint32_t rt_offset,
                                bool is_raster_feeder, std::vector<uint8_t> *out, bool *out_modified,
                                bool *out_writes_vpi, bool *out_writes_rtai, std::string &err) {
  if (out_modified) *out_modified = false;
  if (out_writes_vpi) *out_writes_vpi = false;
  if (out_writes_rtai) *out_writes_rtai = false;
  if (!code || size < 32 || !out) return false;
  tl_vi = {view_id, vp_offset, rt_offset, is_raster_feeder, false, false};
  int rep = 0;
  bool ok = dxil_transform_ir(code, size, out, &rep, err, rewrite_view_instancing_ir, "D3D12MTL_DUMP_VIEW_ID");
  if (out_writes_vpi) *out_writes_vpi = tl_vi.writes_vpi;
  if (out_writes_rtai) *out_writes_rtai = tl_vi.writes_rtai;
  if (out_modified) *out_modified = ok && rep > 0;
  return ok;
}

}
