#pragma once

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace d3d12mtl {

inline bool mullion_config_bool(const char *key) {
  std::string val;
#ifdef _WIN32
  char buf[2048];
  DWORD n = GetEnvironmentVariableA("MULLION_CONFIG", buf, sizeof(buf));
  if (n > 0 && n < sizeof(buf)) val.assign(buf, n);
#else
  if (const char *e = getenv("MULLION_CONFIG")) val = e;
#endif
  if (val.empty()) return false;
  auto tolower_s = [](std::string s) {
    for (char &c : s) c = (char)std::tolower((unsigned char)c);
    return s;
  };
  std::string lv = tolower_s(val);
  std::string lk = tolower_s(key);
  size_t pos = 0;
  while ((pos = lv.find(lk, pos)) != std::string::npos) {
    const bool left_ok = pos == 0 || lv[pos - 1] == ';' || lv[pos - 1] == ',' || lv[pos - 1] == '\n' ||
                         lv[pos - 1] == ' ' || lv[pos - 1] == '\t';
    size_t p = pos + lk.size();
    while (p < lv.size() && (lv[p] == ' ' || lv[p] == '\t')) p++;
    if (left_ok && p < lv.size() && lv[p] == '=') {
      p++;
      while (p < lv.size() && (lv[p] == ' ' || lv[p] == '\t')) p++;
      if (lv.compare(p, 4, "true") == 0 || (p < lv.size() && lv[p] == '1')) return true;
      if (lv.compare(p, 5, "false") == 0 || (p < lv.size() && lv[p] == '0')) return false;
    }
    pos += lk.size();
  }
  return false;
}

inline bool mullion_ignore_failed_pipelines() {
  return mullion_config_bool("d3d12.ignoreFailedPipelines");
}

}
