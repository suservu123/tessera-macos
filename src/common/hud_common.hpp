#pragma once

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <sys/resource.h>
#include <vector>

namespace tessera_hud {

struct HudLine {
  const char *key;
  std::string name;
  std::string value;
  uint32_t value_color = UINT32_MAX;
};

constexpr uint32_t kHudGreen = 0xFF59C734u;
constexpr uint32_t kHudRed = 0xFF3A45FFu;
constexpr uint32_t kHudOrange = 0xFF0A9FFFu;

inline bool hud_detail_env_default() {
  static const bool on = [] {
    const char *vars[] = {"D3D12MTL_HUD_DETAIL", "TESSERA_POST_HUD_DETAIL", "TESSERA_VK_HUD_DETAIL"};
    for (const char *v : vars) {
      if (const char *e = getenv(v); e && e[0] && e[0] != '0') return true;
    }
    return false;
  }();
  return on;
}

inline const char *upscale_preset_name(unsigned in_w, unsigned out_w) {
  const double scale = out_w ? (double)in_w / (double)out_w : 1.0;
  if (scale >= 0.99) return "Native AA";
  if (scale >= 0.72) return "Ultra Quality";
  if (scale >= 0.62) return "Quality";
  if (scale >= 0.54) return "Balanced";
  if (scale >= 0.42) return "Performance";
  return "Ultra Performance";
}

inline void format_pct_power(char *buf, size_t n, double pct, double mhz, double watts, bool detail) {
  const bool have_w = std::isfinite(watts) && watts >= 0.01;
  const bool have_mhz = detail && std::isfinite(mhz) && mhz >= 1.0;
  if (pct < 0.0) {
    if (have_w) snprintf(buf, n, "%.1fW", watts);
    else snprintf(buf, n, "-");
    return;
  }
  const double p = std::clamp(pct, 0.0, 100.0);
  if (have_mhz && have_w) snprintf(buf, n, "%.0f%%  %.0f MHz  %.1fW", p, mhz, watts);
  else if (have_mhz) snprintf(buf, n, "%.0f%%  %.0f MHz", p, mhz);
  else if (have_w) snprintf(buf, n, "%.0f%%  %.1fW", p, watts);
  else snprintf(buf, n, "%.0f%%", p);
}

inline double sample_process_cpu_pct(double dt, double &cpu_last) {
  struct rusage ru;
  if (getrusage(RUSAGE_SELF, &ru) != 0) return -1.0;
  const double cpu_s = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 +
                       ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
  double pct = -1.0;
  if (cpu_last > 0.0 && dt > 1e-4) {
    static const unsigned cores = std::max(1u, (unsigned)[NSProcessInfo processInfo].activeProcessorCount);
    pct = std::max(0.0, (cpu_s - cpu_last) / dt / (double)cores * 100.0);
  }
  cpu_last = cpu_s;
  return pct;
}

struct Low1Tracker {
  double prev_t = 0.0;
  double ring[120] = {};
  unsigned pos = 0, cnt = 0;

  void note_frame(double now) {
    if (prev_t > 0.0) {
      const double fdt = now - prev_t;
      if (fdt >= 0.001 && fdt <= 1.0) {
        ring[pos] = fdt;
        pos = (pos + 1u) % 120u;
        if (cnt < 120u) cnt++;
      }
    }
    prev_t = now;
  }

  bool compute(double *low1_fps_out, double *p99_ms_out) const {
    if (cnt < 16u) return false;
    double tmp[120];
    memcpy(tmp, ring, cnt * sizeof(double));
    const unsigned idx99 = std::min(cnt - 1u, (unsigned)std::floor((double)cnt * 0.99));
    std::nth_element(tmp, tmp + idx99, tmp + cnt);
    const double p99_s = tmp[idx99];
    if (p99_ms_out) *p99_ms_out = p99_s * 1000.0;
    if (low1_fps_out) *low1_fps_out = p99_s > 1e-6 ? (1.0 / p99_s) : 0.0;
    return true;
  }
};

struct PowerTelemetry {
  struct SMCKeyData_vers_t { char major; char minor; char build; char reserved[1]; uint16_t release; };
  struct SMCKeyData_pLimitData_t { uint16_t version; uint16_t length; uint32_t cpuPLimit; uint32_t gpuPLimit; uint32_t memPLimit; };
  struct SMCKeyData_keyInfo_t { uint32_t dataSize; uint32_t dataType; uint8_t dataAttributes; };
  struct SMCKeyData_t {
    uint32_t key;
    SMCKeyData_vers_t vers;
    SMCKeyData_pLimitData_t pLimitData;
    SMCKeyData_keyInfo_t keyInfo;
    uint8_t result;
    uint8_t status;
    uint8_t data8;
    uint32_t data32;
    uint8_t bytes[32];
  };

  using FnCopyChannels = CFDictionaryRef (*)(CFStringRef, CFStringRef, uint64_t, uint64_t, uint64_t);
  using FnMergeChannels = void (*)(CFDictionaryRef, CFDictionaryRef, CFTypeRef);
  using FnCreateSub = void *(*)(void *, CFMutableDictionaryRef, CFMutableDictionaryRef *, uint64_t, CFTypeRef);
  using FnCreateSamples = CFDictionaryRef (*)(void *, CFMutableDictionaryRef, CFTypeRef);
  using FnCreateDelta = CFDictionaryRef (*)(CFDictionaryRef, CFDictionaryRef, CFTypeRef);
  using FnGetStr = CFStringRef (*)(CFDictionaryRef);
  using FnSimpleGetInt = int64_t (*)(CFDictionaryRef, int32_t);
  using FnStateGetCount = int32_t (*)(CFDictionaryRef);
  using FnStateGetName = CFStringRef (*)(CFDictionaryRef, int32_t);
  using FnStateGetRes = uint64_t (*)(CFDictionaryRef, int32_t);

  std::mutex lock_;
  bool inited = false;
  bool available = false;
  std::vector<double> ecpu_mhz, pcpu_mhz, gpu_mhz;

  FnCreateSamples create_samples = nullptr;
  FnCreateDelta create_delta = nullptr;
  FnGetStr get_group = nullptr, get_name = nullptr, get_unit = nullptr;
  FnSimpleGetInt get_int = nullptr;
  FnStateGetCount st_count = nullptr;
  FnStateGetName st_name = nullptr;
  FnStateGetRes st_res = nullptr;

  void *sub = nullptr;
  CFMutableDictionaryRef subbed = nullptr;
  CFDictionaryRef prev_sample = nullptr;

  io_connect_t smc_conn = 0;
  uint32_t smc_cpu_key = 0;
  uint32_t smc_gpu_key = 0;

  static uint32_t smc_fourcc(const char *s) {
    return ((uint32_t)(uint8_t)s[0] << 24) | ((uint32_t)(uint8_t)s[1] << 16) |
           ((uint32_t)(uint8_t)s[2] << 8) | (uint8_t)s[3];
  }

  static bool smc_read_float(io_connect_t conn, uint32_t key, uint32_t size, float *out) {
    if (!conn || size != 4) return false;
    SMCKeyData_t in = {}, res = {};
    in.key = key;
    in.keyInfo.dataSize = 4;
    in.data8 = 5;
    size_t out_sz = sizeof(res);
    if (IOConnectCallStructMethod(conn, 2, &in, sizeof(in), &res, &out_sz) != KERN_SUCCESS || res.result != 0)
      return false;
    memcpy(out, res.bytes, 4);
    return std::isfinite(*out) && *out >= 0.0f && *out < 250.0f;
  }

  static uint32_t smc_probe_float_key(io_connect_t conn, const char *const *candidates) {
    if (!conn) return 0;
    for (int i = 0; candidates[i]; i++) {
      uint32_t k = smc_fourcc(candidates[i]);
      SMCKeyData_t in = {}, res = {};
      in.key = k;
      in.data8 = 9;
      size_t out_sz = sizeof(res);
      if (IOConnectCallStructMethod(conn, 2, &in, sizeof(in), &res, &out_sz) == KERN_SUCCESS && res.result == 0 &&
          res.keyInfo.dataSize == 4 && res.keyInfo.dataType == smc_fourcc("flt ")) {
        float val = 0;
        if (smc_read_float(conn, k, 4, &val)) return k;
      }
    }
    return 0;
  }

  static std::vector<double> parse_pmgr_states(io_registry_entry_t entry, NSString *prop) {
    std::vector<double> out;
    NSData *d = CFBridgingRelease(IORegistryEntryCreateCFProperty(entry, (__bridge CFStringRef)prop, kCFAllocatorDefault, 0));
    if (!d || d.length < 8) return out;
    const uint32_t *p = (const uint32_t *)d.bytes;
    const size_t words = d.length / 4;
    for (size_t i = 0; i + 1 < words; i += 2) {
      uint32_t raw = p[i];
      double mhz = raw >= 10000000u ? (raw / 1000000.0) : raw >= 10000u ? (raw / 1000.0) : (double)raw;
      out.push_back(mhz);
    }
    return out;
  }

  bool init_locked() {
    if (inited) return available;
    inited = true;

    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("AppleARMIODevice"), &it) == KERN_SUCCESS) {
      io_registry_entry_t e;
      while ((e = IOIteratorNext(it))) {
        io_name_t nm = {};
        if (IORegistryEntryGetName(e, nm) == KERN_SUCCESS && strcmp(nm, "pmgr") == 0) {
          ecpu_mhz = parse_pmgr_states(e, @"voltage-states1-sram");
          pcpu_mhz = parse_pmgr_states(e, @"voltage-states5-sram");
          gpu_mhz = parse_pmgr_states(e, @"voltage-states9");
        }
        IOObjectRelease(e);
      }
      IOObjectRelease(it);
    }

    io_service_t smc_svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSMC"));
    if (smc_svc) {
      if (IOServiceOpen(smc_svc, mach_task_self(), 0, &smc_conn) == KERN_SUCCESS) {
        static const char *const kCpuKeys[] = {"PCPC", "PHPC", "PCPT", "PSVC", nullptr};
        static const char *const kGpuKeys[] = {"PG0C", "PG0R", "PCPG", nullptr};
        smc_cpu_key = smc_probe_float_key(smc_conn, kCpuKeys);
        smc_gpu_key = smc_probe_float_key(smc_conn, kGpuKeys);
      }
      IOObjectRelease(smc_svc);
    }

    void *lib = dlopen("/usr/lib/libIOReport.dylib", RTLD_LAZY);
    if (!lib) return false;
    auto copy_ch = (FnCopyChannels)dlsym(lib, "IOReportCopyChannelsInGroup");
    auto merge_ch = (FnMergeChannels)dlsym(lib, "IOReportMergeChannels");
    auto create_sub = (FnCreateSub)dlsym(lib, "IOReportCreateSubscription");
    create_samples = (FnCreateSamples)dlsym(lib, "IOReportCreateSamples");
    create_delta = (FnCreateDelta)dlsym(lib, "IOReportCreateSamplesDelta");
    get_group = (FnGetStr)dlsym(lib, "IOReportChannelGetGroup");
    get_name = (FnGetStr)dlsym(lib, "IOReportChannelGetChannelName");
    get_unit = (FnGetStr)dlsym(lib, "IOReportChannelGetUnitLabel");
    get_int = (FnSimpleGetInt)dlsym(lib, "IOReportSimpleGetIntegerValue");
    st_count = (FnStateGetCount)dlsym(lib, "IOReportStateGetCount");
    st_name = (FnStateGetName)dlsym(lib, "IOReportStateGetNameForIndex");
    st_res = (FnStateGetRes)dlsym(lib, "IOReportStateGetResidency");
    if (!copy_ch || !merge_ch || !create_sub || !create_samples || !create_delta ||
        !get_group || !get_name || !get_unit || !get_int ||
        !st_count || !st_name || !st_res)
      return false;

    CFDictionaryRef en_ch = copy_ch((__bridge CFStringRef)@"Energy Model", nullptr, 0, 0, 0);
    if (!en_ch) return false;
    CFMutableDictionaryRef merged = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, en_ch);
    CFRelease(en_ch);
    if (CFDictionaryRef c_ch = copy_ch((__bridge CFStringRef)@"CPU Stats",
                                       (__bridge CFStringRef)@"CPU Complex Performance States", 0, 0, 0)) {
      merge_ch(merged, c_ch, nullptr);
      CFRelease(c_ch);
    }
    if (CFDictionaryRef g_ch = copy_ch((__bridge CFStringRef)@"GPU Stats",
                                       (__bridge CFStringRef)@"GPU Performance States", 0, 0, 0)) {
      merge_ch(merged, g_ch, nullptr);
      CFRelease(g_ch);
    }
    sub = create_sub(nullptr, merged, &subbed, 0, nullptr);
    CFRelease(merged);
    if (!sub || !subbed) return false;
    prev_sample = create_samples(sub, subbed, nullptr);
    available = (prev_sample != nullptr);
    return available;
  }

  bool prime() {
    std::lock_guard<std::mutex> g(lock_);
    return init_locked();
  }

  bool sample(double dt, double *cpu_mhz_out, double *cpu_w_out,
              double *gpu_mhz_out, double *gpu_w_out, double *gpu_busy_pct_out = nullptr) {
    std::lock_guard<std::mutex> g(lock_);
    if (!init_locked() || dt <= 0.05) return false;
    @autoreleasepool {
      CFDictionaryRef cur = create_samples(sub, subbed, nullptr);
      if (!cur) return false;
      CFDictionaryRef delta = create_delta(prev_sample, cur, nullptr);
      CFRelease(prev_sample);
      prev_sample = cur;
      if (!delta) return false;

      double cpu_j = 0.0, gpu_j = 0.0;
      double p_mhz_sum = 0.0, p_res_sum = 0.0;
      double e_mhz_sum = 0.0, e_res_sum = 0.0;
      double g_mhz_sum = 0.0, g_res_sum = 0.0, g_total_res = 0.0, g_active_res = 0.0;

      NSArray *arr = [(__bridge NSDictionary *)delta objectForKey:@"IOReportChannels"];
      for (id item in arr) {
        CFDictionaryRef d = (__bridge CFDictionaryRef)item;
        NSString *grp = (__bridge NSString *)get_group(d);
        NSString *nm = (__bridge NSString *)get_name(d);
        if (!grp || !nm) continue;

        if ([grp isEqualToString:@"Energy Model"]) {
          const bool is_cpu = [nm isEqualToString:@"CPU Energy"];
          const bool is_gpu = [nm isEqualToString:@"GPU Energy"];
          if (is_cpu || is_gpu) {
            NSString *un = (__bridge NSString *)get_unit(d);
            double scale = 1e-3;
            if (un) {
              if ([un isEqualToString:@"nJ"]) scale = 1e-9;
              else if ([un isEqualToString:@"uJ"] || [un isEqualToString:@"µJ"]) scale = 1e-6;
              else if ([un isEqualToString:@"mJ"]) scale = 1e-3;
              else if ([un isEqualToString:@"J"]) scale = 1.0;
            }
            int64_t raw = get_int(d, 0);
            if (raw > 0) {
              if (is_cpu) cpu_j += (double)raw * scale;
              else gpu_j += (double)raw * scale;
            }
          }
        } else if ([grp isEqualToString:@"CPU Stats"]) {
          const bool is_p = [nm hasPrefix:@"PCPU"] && ![nm hasPrefix:@"PCPM"];
          const bool is_e = [nm isEqualToString:@"ECPU"];
          const auto &tbl = is_p ? pcpu_mhz : ecpu_mhz;
          if ((is_p || is_e) && !tbl.empty()) {
            int cnt = st_count(d);
            size_t act_ord = 0;
            for (int i = 0; i < cnt; i++) {
              NSString *sn = (__bridge NSString *)st_name(d, i);
              const char *cs = sn ? sn.UTF8String : "";
              if (!cs[0] || strcmp(cs, "IDLE") == 0 || strcmp(cs, "OFF") == 0 || strcmp(cs, "DOWN") == 0) continue;
              size_t idx = act_ord++;
              if (cs[0] == 'V' && cs[1] >= '0' && cs[1] <= '9') idx = (size_t)atoi(cs + 1);
              idx = std::min(idx, tbl.size() - 1);
              uint64_t r = st_res(d, i);
              if (r > 0) {
                if (is_p) { p_mhz_sum += tbl[idx] * (double)r; p_res_sum += (double)r; }
                else { e_mhz_sum += tbl[idx] * (double)r; e_res_sum += (double)r; }
              }
            }
          }
        } else if ([grp isEqualToString:@"GPU Stats"] && [nm isEqualToString:@"GPUPH"]) {
          int cnt = st_count(d);
          size_t act_ord = 1;
          for (int i = 0; i < cnt; i++) {
            NSString *sn = (__bridge NSString *)st_name(d, i);
            const char *cs = sn ? sn.UTF8String : "";
            uint64_t r = st_res(d, i);
            g_total_res += (double)r;
            if (!cs[0] || strcmp(cs, "OFF") == 0 || strcmp(cs, "IDLE") == 0 || strcmp(cs, "DOWN") == 0) continue;
            g_active_res += (double)r;
            if (!gpu_mhz.empty()) {
              size_t idx = act_ord++;
              if (cs[0] == 'P' && cs[1] >= '0' && cs[1] <= '9') idx = (size_t)atoi(cs + 1);
              idx = std::min(idx, gpu_mhz.size() - 1);
              if (r > 0 && gpu_mhz[idx] > 0.0) {
                g_mhz_sum += gpu_mhz[idx] * (double)r;
                g_res_sum += (double)r;
              }
            }
          }
        }
      }
      CFRelease(delta);

      float smc_w = 0.0f;
      double cpu_w = cpu_j / dt;
      if (cpu_w < 0.01 && smc_cpu_key && smc_read_float(smc_conn, smc_cpu_key, 4, &smc_w))
        cpu_w = smc_w;
      double gpu_w = gpu_j / dt;
      if (gpu_w < 0.001 && smc_gpu_key && smc_read_float(smc_conn, smc_gpu_key, 4, &smc_w))
        gpu_w = smc_w;

      if (cpu_mhz_out)
        *cpu_mhz_out = p_res_sum > 0.0 ? (p_mhz_sum / p_res_sum) : (e_res_sum > 0.0 ? (e_mhz_sum / e_res_sum) : 0.0);
      if (cpu_w_out) *cpu_w_out = cpu_w;
      if (gpu_mhz_out) *gpu_mhz_out = g_res_sum > 0.0 ? (g_mhz_sum / g_res_sum) : 0.0;
      if (gpu_w_out) *gpu_w_out = gpu_w;
      if (gpu_busy_pct_out)
        *gpu_busy_pct_out = g_total_res > 0.0 ? std::clamp(100.0 * g_active_res / g_total_res, 0.0, 100.0) : -1.0;
      return true;
    }
  }
};

inline PowerTelemetry &shared_power_telemetry() {
  static PowerTelemetry *p = new PowerTelemetry;
  return *p;
}

struct HudService {
  id service = nil;
  bool modern = false;
  bool tried = false;
  NSMutableArray<NSString *> *keys = nil;
  std::vector<std::string> bases;
  uint64_t generation = 0;

  bool init(const char *disable_env = "D3D12MTL_HUD_LINES") {
    if (tried) return service != nil;
    tried = true;
    const char *e = getenv("MTL_HUD_ENABLED");
    const char *l = disable_env ? getenv(disable_env) : nullptr;
    if (!e || e[0] != '1' || (l && l[0] == '0')) return false;
    modern = [NSProcessInfo processInfo].operatingSystemVersion.majorVersion >= 27;
    Class cls = objc_lookUpClass(modern ? "MTLHUDService" : "_CADeveloperHUDProperties");
    if (!cls || ![cls respondsToSelector:@selector(instance)]) return false;
    id svc = ((id (*)(id, SEL))objc_msgSend)((id)cls, @selector(instance));
    SEL add = modern ? @selector(insertMetric:after:name:unit:nameColor:valueColor:visualType:options:)
                     : @selector(addLabel:after:);
    if (!svc || ![svc respondsToSelector:add] || ![svc respondsToSelector:@selector(updateLabel:value:)])
      return false;
    service = svc;
    keys = [NSMutableArray array];
    return true;
  }

  void set_lines(const std::vector<HudLine> &lines) {
    if (!service || !keys) return;
    @autoreleasepool {
      size_t keep = 0;
      while (keep < bases.size() && keep < lines.size() && bases[keep] == lines[keep].key) keep++;
      while (keys.count > keep) {
        if ([service respondsToSelector:@selector(remove:)])
          ((void (*)(id, SEL, id))objc_msgSend)(service, @selector(remove:), keys.lastObject);
        [keys removeLastObject];
        bases.pop_back();
      }
      static NSString *anchor = getenv("D3D12MTL_HUD_AFTER")
                                    ? [NSString stringWithUTF8String:getenv("D3D12MTL_HUD_AFTER")]
                                    : @"com.apple.hud-stat.present-interval";
      for (size_t i = keys.count; i < lines.size(); i++) {
        NSString *prev = i ? keys[i - 1] : anchor;
        NSString *key = [NSString stringWithFormat:@"%s#%llu", lines[i].key, (unsigned long long)generation++];
        NSString *name = [NSString stringWithUTF8String:lines[i].name.c_str()];
        if (modern) {
          ((BOOL (*)(id, SEL, id, id, id, id, uint32_t, uint32_t, uint32_t, uint64_t))objc_msgSend)(
              service, @selector(insertMetric:after:name:unit:nameColor:valueColor:visualType:options:),
              key, prev, name, @"", UINT32_MAX, lines[i].value_color, 1u, 0ull);
        } else {
          ((BOOL (*)(id, SEL, id, id))objc_msgSend)(service, @selector(addLabel:after:), key, prev);
        }
        [keys addObject:key];
        bases.push_back(lines[i].key);
      }
      const bool colors = modern && [service respondsToSelector:@selector(updateMetricColor:nameColor:valueColor:)];
      const bool names = modern && [service respondsToSelector:@selector(updateMetricName:name:)];
      const bool label_metric = modern && [service respondsToSelector:@selector(updateLabelMetric:label:)];
      for (size_t i = 0; i < lines.size(); i++) {
        NSString *v = [NSString stringWithUTF8String:(modern ? lines[i].value : lines[i].name + "  " + lines[i].value).c_str()];
        if (label_metric)
          ((void (*)(id, SEL, id, id))objc_msgSend)(service, @selector(updateLabelMetric:label:), keys[i], v);
        else
          ((void (*)(id, SEL, id, id))objc_msgSend)(service, @selector(updateLabel:value:), keys[i], v);
        if (colors)
          ((void (*)(id, SEL, id, uint32_t, uint32_t))objc_msgSend)(
              service, @selector(updateMetricColor:nameColor:valueColor:), keys[i], UINT32_MAX, lines[i].value_color);
        if (names)
          ((void (*)(id, SEL, id, id))objc_msgSend)(
              service, @selector(updateMetricName:name:), keys[i], [NSString stringWithUTF8String:lines[i].name.c_str()]);
      }
    }
  }
};

inline std::mutex &shared_hud_lock() {
  static std::mutex *m = new std::mutex;
  return *m;
}

inline HudService &shared_hud_service() {
  static HudService *s = new HudService;
  return *s;
}

}
