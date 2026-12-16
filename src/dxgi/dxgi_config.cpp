#include "dxgi_config.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace d3d12mtl {

namespace {

std::string get_env_str(const char *name) {
  char buf[4096] = {};
  DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
  return (n && n < sizeof(buf)) ? std::string(buf, n) : std::string();
}

std::string trim_ascii(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

bool parse_hex_exact(const std::string &val, uint64_t max_val, uint64_t *out) {
  std::string v = trim_ascii(val);
  if (v.size() >= 2 && v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) v = v.substr(2);
  if (v.empty()) return false;
  uint64_t acc = 0;
  for (char c : v) {
    unsigned d = 0;
    if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
    else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
    else return false;
    if (acc > (max_val - d) / 16ull) return false;
    acc = acc * 16ull + d;
  }
  *out = acc;
  return true;
}

UINT default_device_for_vendor(UINT vendor) {
  switch (vendor) {
  case 0x1002u: return 0x744cu;
  case 0x10deu: return 0x2704u;
  case 0x8086u: return 0x56a0u;
  default: return 0u;
  }
}

void apply_config_kv(const std::string &cfg, DxgiAdapterIdentity &id, bool &has_vendor, bool &has_device) {
  std::string cur_exe;
  char mod[MAX_PATH] = {};
  if (GetModuleFileNameA(nullptr, mod, sizeof(mod))) {
    const char *s1 = strrchr(mod, '\\');
    const char *s2 = strrchr(mod, '/');
    const char *base = s1 && s2 ? (s1 > s2 ? s1 + 1 : s2 + 1) : (s1 ? s1 + 1 : (s2 ? s2 + 1 : mod));
    cur_exe = base;
    for (char &ch : cur_exe) ch = (char)std::tolower((unsigned char)ch);
  }
  bool section_active = true;
  size_t pos = 0;
  while (pos < cfg.size()) {
    size_t end = cfg.find_first_of(";\r\n", pos);
    if (end == std::string::npos) end = cfg.size();
    std::string line = trim_ascii(cfg.substr(pos, end - pos));
    pos = end + 1;
    if (line.empty() || line[0] == '#') continue;
    if (line.size() >= 2 && line.front() == '[' && line.back() == ']') {
      std::string sec = trim_ascii(line.substr(1, line.size() - 2));
      for (char &ch : sec) ch = (char)std::tolower((unsigned char)ch);
      section_active = sec.empty() || sec == cur_exe;
      continue;
    }
    if (!section_active) continue;
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = trim_ascii(line.substr(0, eq));
    std::string val = trim_ascii(line.substr(eq + 1));
    uint64_t num = 0;
    if (key == "dxgi.customVendorId") {
      if (parse_hex_exact(val, 0xffffull, &num)) {
        id.vendor_id = (UINT)num;
        has_vendor = true;
      }
    } else if (key == "dxgi.customDeviceId") {
      if (parse_hex_exact(val, 0xffffull, &num)) {
        id.device_id = (UINT)num;
        has_device = true;
      }
    } else if (key == "dxgi.customSubSysId") {
      if (parse_hex_exact(val, 0xffffffffull, &num)) id.subsys_id = (UINT)num;
    } else if (key == "dxgi.customRevision") {
      if (parse_hex_exact(val, 0xffull, &num)) id.revision = (UINT)num;
    } else if (key == "dxgi.customDeviceDesc") {
      if (!val.empty()) id.custom_desc = val;
    } else if (key == "dxgi.maxDeviceMemory") {
      char *ep = nullptr;
      unsigned long long mb = std::strtoull(val.c_str(), &ep, 10);
      if (ep && *trim_ascii(ep).c_str() == '\0' && mb > 0) id.max_device_memory_mb = mb;
    }
  }
}

}

bool env_var_present(const char *name) {
  SetLastError(0);
  DWORD n = GetEnvironmentVariableA(name, nullptr, 0);
  return n > 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
}

DxgiAdapterIdentity query_dxgi_adapter_identity(const char *default_name) {
  DxgiAdapterIdentity id;
  id.custom_desc = default_name ? default_name : "";

  const std::string nvext = trim_ascii(get_env_str("MULLION_ENABLE_NVEXT"));
  const bool nvext_on = !nvext.empty() && nvext != "0" && nvext != "false" && nvext != "False";

  const std::string d3d_vid = trim_ascii(get_env_str("D3D12MTL_VENDOR_ID"));
  const std::string d3d_did = trim_ascii(get_env_str("D3D12MTL_DEVICE_ID"));
  const std::string d3d_gnm = get_env_str("D3D12MTL_GPU_NAME");

  if (!d3d_gnm.empty()) id.custom_desc = d3d_gnm;

  bool has_vendor = false, has_device = false;
  if (!d3d_vid.empty()) {
    id.vendor_id = (UINT)std::strtoul(d3d_vid.c_str(), nullptr, 0);
    has_vendor = true;
  } else if (nvext_on) {
    id.vendor_id = 0x10deu;
    has_vendor = true;
  } else {
    id.vendor_id = 0x1002u;
  }

  if (!d3d_did.empty()) {
    id.device_id = (UINT)std::strtoul(d3d_did.c_str(), nullptr, 0);
    has_device = true;
  }

  const std::string mul_file = trim_ascii(get_env_str("MULLION_CONFIG_FILE"));
  if (!mul_file.empty()) {
    if (FILE *fp = fopen(mul_file.c_str(), "rb")) {
      std::string content;
      char buf[1024];
      size_t n = 0;
      while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) content.append(buf, n);
      fclose(fp);
      if (!content.empty()) apply_config_kv(content, id, has_vendor, has_device);
    }
  }
  const std::string dxvk_cfg = get_env_str("DXVK_CONFIG");
  if (!dxvk_cfg.empty()) apply_config_kv(dxvk_cfg, id, has_vendor, has_device);
  const std::string mul_cfg = get_env_str("MULLION_CONFIG");
  if (!mul_cfg.empty()) apply_config_kv(mul_cfg, id, has_vendor, has_device);

  if (!has_device) {
    id.device_id = default_device_for_vendor(id.vendor_id);
  }
  return id;
}

}
