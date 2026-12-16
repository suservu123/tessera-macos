#pragma once
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

namespace d3d12mtl {
inline bool log_enabled() {
  static const bool on = std::getenv("D3D12MTL_LOG") != nullptr;
  return on;
}

void log_line(const char *text);
inline void log_printf(const char *prefix, const char *fmt, ...) {
  char buf[1000];
  int n = snprintf(buf, sizeof(buf), "%s", prefix);
  va_list ap;
  va_start(ap, fmt);
  if (n >= 0 && n < (int)sizeof(buf)) vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
  va_end(ap);
  log_line(buf);
}
}

#define D3D12MTL_LOG(...)                                                                          \
  do {                                                                                             \
    if (::d3d12mtl::log_enabled()) ::d3d12mtl::log_printf("d3d12mtl: ", __VA_ARGS__);            \
  } while (0)

#define D3D12MTL_ERR(...) ::d3d12mtl::log_printf("d3d12mtl error: ", __VA_ARGS__)

#define D3D12MTL_STUB()                                                                            \
  do {                                                                                             \
    static bool once_;                                                                             \
    if (!once_) {                                                                                  \
      once_ = true;                                                                                \
      ::d3d12mtl::log_printf("d3d12mtl stub: ", "%s", __PRETTY_FUNCTION__);                      \
    }                                                                                              \
  } while (0)
