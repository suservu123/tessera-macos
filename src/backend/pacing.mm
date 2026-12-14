// d3d12mtl backend: presentation pacing (split out of present.mm, 2026-12-02).
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// - App and window state: active, minimized, hidden (Mission Control, another Space, covered). While the
//   game cannot be seen, presents skip CAMetalLayer drawables (they would wait for nextDrawable's 1 s timeout).
// - Display sync: always on, so a game with VSync off does not tear in direct-to-display presentation.
// - Frame latency limit (D3D12MTL_MAX_FRAME_LATENCY).
// - Display capture guard (D3D12MTL_CAPTURE_GUARD): Wine's capture after Cmd+Tab.
#include "present_internal.hpp"
#import <CoreGraphics/CGGeometry.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/ps/IOPSKeys.h>
#import <IOKit/ps/IOPowerSources.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <pthread/qos.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <strings.h>
#include <vector>

namespace d3d12mtl::backend {

static std::atomic<bool> g_app_active{true};
static std::atomic<bool> g_win_minimized{false};
static std::atomic<bool> g_win_occluded{false}; // all real game windows are not visible (Mission Control, another Space, covered)
static std::atomic<double> g_app_fg_resume_at{0.0};

// ---- P11: Display Sleep Prevention Assertion (active only while game is foreground) ----
static std::mutex &sleep_lock() { static auto *m = new std::mutex; return *m; }
static IOPMAssertionID g_sleep_assertion = 0;

static void update_sleep_assertion(bool want_awake) {
  static const bool disabled = getenv("D3D12MTL_NO_SLEEP_GUARD") && atoi(getenv("D3D12MTL_NO_SLEEP_GUARD")) != 0;
  if (disabled) return;
  std::lock_guard<std::mutex> g(sleep_lock());
  if (want_awake && g_sleep_assertion == 0) {
    IOReturn r = IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep,
                                             kIOPMAssertionLevelOn,
                                             CFSTR("Tessera Gaming Session"),
                                             &g_sleep_assertion);
    if (r != kIOReturnSuccess) g_sleep_assertion = 0;
  } else if (!want_awake && g_sleep_assertion != 0) {
    IOPMAssertionRelease(g_sleep_assertion);
    g_sleep_assertion = 0;
  }
}

// ---- I1: Auto-ASCII / Vietnamese & CJK IME Guard (Carbon TIS via dlopen, 0 extra link deps) ----
namespace {
struct TisApi {
  bool loaded = false;
  using FnCopyCur = CFTypeRef (*)();
  using FnGetProp = void *(*)(CFTypeRef, CFStringRef);
  using FnCreateList = CFArrayRef (*)(CFDictionaryRef, Boolean);
  using FnSelect = int32_t (*)(CFTypeRef);
  FnCopyCur copy_cur = nullptr;
  FnGetProp get_prop = nullptr;
  FnCreateList create_list = nullptr;
  FnSelect select_src = nullptr;
  CFStringRef prop_id = nullptr;
  CFTypeRef saved_ime = nullptr;
  bool switched_to_abc = false;

  bool init() {
    if (loaded) return copy_cur != nullptr;
    loaded = true;
    void *h = dlopen("/System/Library/Frameworks/Carbon.framework/Carbon", RTLD_LAZY | RTLD_LOCAL);
    if (!h) return false;
    copy_cur = (FnCopyCur)dlsym(h, "TISCopyCurrentKeyboardInputSource");
    get_prop = (FnGetProp)dlsym(h, "TISGetInputSourceProperty");
    create_list = (FnCreateList)dlsym(h, "TISCreateInputSourceList");
    select_src = (FnSelect)dlsym(h, "TISSelectInputSource");
    CFStringRef *pid = (CFStringRef *)dlsym(h, "kTISPropertyInputSourceID");
    if (pid) prop_id = *pid;
    if (!copy_cur || !get_prop || !create_list || !select_src || !prop_id) {
      copy_cur = nullptr;
      return false;
    }
    return true;
  }

  static bool is_ascii_layout(CFStringRef sid) {
    if (!sid) return true;
    char buf[128] = {};
    if (!CFStringGetCString(sid, buf, sizeof(buf), kCFStringEncodingUTF8)) return true;
    return strcmp(buf, "com.apple.keylayout.ABC") == 0 ||
           strcmp(buf, "com.apple.keylayout.US") == 0 ||
           strcmp(buf, "com.apple.keylayout.USInternational-PC") == 0;
  }

  // Must run on main thread (Carbon HIToolbox requirement).
  void enforce_abc_main() {
    static const bool enabled = !getenv("D3D12MTL_IME_ABC") || atoi(getenv("D3D12MTL_IME_ABC")) != 0;
    if (!enabled || !init()) return;
    CFTypeRef cur = copy_cur();
    if (!cur) return;
    CFStringRef cur_id = (CFStringRef)get_prop(cur, prop_id);
    if (is_ascii_layout(cur_id)) {
      CFRelease(cur);
      return;
    }
    const void *keys[1] = {prop_id};
    const void *vals[1] = {CFSTR("com.apple.keylayout.ABC")};
    CFDictionaryRef filter = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 1,
                                                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef list = filter ? create_list(filter, false) : nullptr;
    if (filter) CFRelease(filter);
    if (!list || CFArrayGetCount(list) == 0) {
      if (list) CFRelease(list);
      const void *vals_us[1] = {CFSTR("com.apple.keylayout.US")};
      filter = CFDictionaryCreate(kCFAllocatorDefault, keys, vals_us, 1,
                                  &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
      list = filter ? create_list(filter, false) : nullptr;
      if (filter) CFRelease(filter);
    }
    if (list && CFArrayGetCount(list) > 0) {
      CFTypeRef abc = CFArrayGetValueAtIndex(list, 0);
      if (select_src(abc) == 0) {
        if (saved_ime) CFRelease(saved_ime);
        saved_ime = cur; // transfer ownership
        cur = nullptr;
        switched_to_abc = true;
        char old_buf[128] = {};
        if (cur_id) CFStringGetCString(cur_id, old_buf, sizeof(old_buf), kCFStringEncodingUTF8);
        BLOG("IME guard: switched keyboard '%s' -> ABC for game input", old_buf);
      }
    }
    if (list) CFRelease(list);
    if (cur) CFRelease(cur);
  }

  void restore_main() {
    if (!switched_to_abc || !saved_ime || !select_src) return;
    select_src(saved_ime);
    CFRelease(saved_ime);
    saved_ime = nullptr;
    switched_to_abc = false;
  }
};
TisApi &tis_api() { static auto *t = new TisApi; return *t; }
} // namespace

// ---- P3 / P4 / P6: Thermal, Battery & Low-Wattage USB-C Charger Drain Guard ----
static std::atomic<int> g_thermal_state{0};
static std::atomic<bool> g_on_battery{false};
static std::atomic<int> g_battery_pct{-1};
static std::atomic<int> g_adapter_watts{0};
static std::atomic<int> g_current_ma{0};
static std::atomic<bool> g_charger_draining{false};
static std::atomic<double> g_guard_fps_cap{0.0};

static int read_apple_smart_battery_ma() {
  static io_service_t batt = 0;
  if (!batt) {
    batt = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
  }
  if (!batt) return 0;
  CFTypeRef v = IORegistryEntryCreateCFProperty(batt, CFSTR("InstantAmperage"), kCFAllocatorDefault, 0);
  if (!v) return 0;
  int64_t ma = 0;
  if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &ma);
  CFRelease(v);
  // IOKit reports InstantAmperage as unsigned 64-bit two's-complement negative int64 when discharging.
  return (int)std::clamp<int64_t>(ma, -100000, 100000);
}

static void refresh_power_thermal_state() {
  static double last_poll = 0.0;
  static double drain_since = 0.0;
  static bool logged_drain = false;
  static int last_logged_thermal = -1;
  const double now = CACurrentMediaTime();
  if (now - last_poll < 2.0) return;
  last_poll = now;

  int thermal = (int)[NSProcessInfo processInfo].thermalState;
  g_thermal_state.store(thermal, std::memory_order_relaxed);
  if (thermal != last_logged_thermal) {
    last_logged_thermal = thermal;
    if (thermal >= 2)
      BLOG("thermal guard: macOS thermal state = %s", thermal >= 3 ? "Critical" : "Serious");
  }

  bool on_bat = false;
  int pct = -1;
  if (CFTypeRef ps = IOPSCopyPowerSourcesInfo()) {
    CFStringRef src = IOPSGetProvidingPowerSourceType(ps);
    if (src && CFEqual(src, CFSTR(kIOPSBatteryPowerValue))) on_bat = true;
    if (CFArrayRef list = IOPSCopyPowerSourcesList(ps)) {
      const CFIndex n = CFArrayGetCount(list);
      for (CFIndex i = 0; i < n; i++) {
        CFDictionaryRef desc = IOPSGetPowerSourceDescription(ps, CFArrayGetValueAtIndex(list, i));
        if (!desc) continue;
        CFNumberRef cur = (CFNumberRef)CFDictionaryGetValue(desc, CFSTR(kIOPSCurrentCapacityKey));
        CFNumberRef mx = (CFNumberRef)CFDictionaryGetValue(desc, CFSTR(kIOPSMaxCapacityKey));
        if (cur && mx) {
          int c = 0, m = 0;
          CFNumberGetValue(cur, kCFNumberIntType, &c);
          CFNumberGetValue(mx, kCFNumberIntType, &m);
          if (m > 0) pct = std::clamp((c * 100) / m, 0, 100);
          break;
        }
      }
      CFRelease(list);
    }
    CFRelease(ps);
  }
  int watts = 0;
  if (CFDictionaryRef ad = IOPSCopyExternalPowerAdapterDetails()) {
    if (CFNumberRef wn = (CFNumberRef)CFDictionaryGetValue(ad, CFSTR(kIOPSPowerAdapterWattsKey)))
      CFNumberGetValue(wn, kCFNumberIntType, &watts);
    CFRelease(ad);
  }
  const int ma = (pct >= 0) ? read_apple_smart_battery_ma() : 0;

  g_on_battery.store(on_bat, std::memory_order_relaxed);
  g_battery_pct.store(pct, std::memory_order_relaxed);
  g_adapter_watts.store(watts, std::memory_order_relaxed);
  g_current_ma.store(ma, std::memory_order_relaxed);

  // P3: Low-Wattage USB-C Charger Drain Guard (ignore 80% Optimized Battery Charging hold 78..82%).
  const bool charger_guard_on = !getenv("D3D12MTL_CHARGER_GUARD") || atoi(getenv("D3D12MTL_CHARGER_GUARD")) != 0;
  const bool draining_now = charger_guard_on && !on_bat && watts > 0 && pct >= 0 &&
                            (pct < 78 || pct > 82) && ma < -300;
  if (draining_now) {
    if (drain_since <= 0.0) drain_since = now;
    if (now - drain_since >= 20.0) {
      g_charger_draining.store(true, std::memory_order_relaxed);
      if (!logged_drain) {
        logged_drain = true;
        BLOG("charger guard: %dW USB-C charger draining battery (%d mA, %d%%) -> capping FPS to 45",
             watts, ma, pct);
      }
    }
  } else {
    drain_since = 0.0;
    g_charger_draining.store(false, std::memory_order_relaxed);
    logged_drain = false;
  }

  // Compute effective automatic FPS ceiling from Power Profile + Thermal Guard + Charger Guard.
  double cap = 0.0;
  auto apply_cap = [&](double v) {
    if (v > 0.0) cap = (cap <= 0.0) ? v : std::min(cap, v);
  };
  const char *prof = getenv("D3D12MTL_POWER_PROFILE");
  if (prof && strcasecmp(prof, "eco") == 0) {
    apply_cap(on_bat ? 30.0 : 40.0);
  } else if (prof && strcasecmp(prof, "balanced") == 0) {
    if (on_bat) apply_cap(60.0);
  } else if (!prof || strcasecmp(prof, "auto") == 0) {
    if (on_bat && pct >= 0) {
      if (pct <= 10) apply_cap(30.0);
      else if (pct <= 20) apply_cap(40.0);
    }
  }
  const bool thermal_guard_on = !getenv("D3D12MTL_THERMAL_GUARD") || atoi(getenv("D3D12MTL_THERMAL_GUARD")) != 0;
  if (thermal_guard_on) {
    if (thermal >= 3) apply_cap(30.0);
    else if (thermal == 2 && (!prof || strcasecmp(prof, "perf") != 0)) apply_cap(45.0);
  }
  if (g_charger_draining.load(std::memory_order_relaxed)) {
    apply_cap(45.0);
  }
  g_guard_fps_cap.store(cap, std::memory_order_relaxed);
}

PowerThermalSnapshot pacing_power_thermal_snapshot() {
  refresh_power_thermal_state();
  PowerThermalSnapshot s;
  s.thermal_state = g_thermal_state.load(std::memory_order_relaxed);
  s.on_battery = g_on_battery.load(std::memory_order_relaxed);
  s.battery_pct = g_battery_pct.load(std::memory_order_relaxed);
  s.adapter_watts = g_adapter_watts.load(std::memory_order_relaxed);
  s.current_ma = g_current_ma.load(std::memory_order_relaxed);
  s.charger_draining = g_charger_draining.load(std::memory_order_relaxed);
  s.guard_fps_cap = g_guard_fps_cap.load(std::memory_order_relaxed);
  return s;
}

float pacing_battery_edr_cap(float raw_headroom) {
  refresh_power_thermal_state();
  if (!g_on_battery.load(std::memory_order_relaxed)) return raw_headroom;
  const char *mode = getenv("D3D12MTL_BATTERY_HDR");
  if (mode && (strcasecmp(mode, "off") == 0 || strcasecmp(mode, "full") == 0 || strcmp(mode, "0") == 0))
    return raw_headroom;
  if (mode && strcasecmp(mode, "sdr") == 0)
    return 1.0f;
  // Default on battery ("cap"): preserve crisp HDR pop while capping XDR backlight surge at 1.85x.
  return std::min(raw_headroom, 1.85f);
}

// Main-thread helper: returns true only when the app has at least one real visible non-miniaturized
// window (>= 64x64, ignoring tiny Wine helper/message windows) and ALL of them are occluded.
static bool app_windows_occluded(NSUInteger *out_state = nullptr) {
  Class nsapp_cls = objc_getClass("NSApplication");
  if (!nsapp_cls) return false;
  id app = ((id (*)(id, SEL))objc_msgSend)((id)nsapp_cls, sel_registerName("sharedApplication"));
  if (!app || ![app respondsToSelector:sel_registerName("windows")]) return false;
  NSArray *wins = ((NSArray *(*)(id, SEL))objc_msgSend)(app, sel_registerName("windows"));
  if (!wins) return false;
  int real_count = 0;
  NSUInteger last_st = 0;
  for (id w in wins) {
    if (![w respondsToSelector:@selector(occlusionState)] || ![w respondsToSelector:sel_registerName("isVisible")]) continue;
    if (!((BOOL (*)(id, SEL))objc_msgSend)(w, sel_registerName("isVisible"))) continue;
    if ([w respondsToSelector:sel_registerName("isMiniaturized")] &&
        ((BOOL (*)(id, SEL))objc_msgSend)(w, sel_registerName("isMiniaturized"))) continue;
    if ([w respondsToSelector:sel_registerName("frame")]) {
#if defined(__x86_64__)
      const CGRect fr = ((CGRect (*)(id, SEL))objc_msgSend_stret)(w, sel_registerName("frame"));
#else
      const CGRect fr = ((CGRect (*)(id, SEL))objc_msgSend)(w, sel_registerName("frame"));
#endif
      if (fr.size.width < 64.0 || fr.size.height < 64.0) continue;
    }
    real_count++;
    const NSUInteger st = ((NSUInteger (*)(id, SEL))objc_msgSend)(w, sel_registerName("occlusionState"));
    last_st = st;
    if (st & (1u << 1)) { // NSWindowOcclusionStateVisible
      if (out_state) *out_state = st;
      return false;
    }
  }
  if (out_state) *out_state = last_st;
  return real_count > 0;
}

void ensure_app_lifecycle_observers() {
  static std::once_flag once;
  std::call_once(once, [] {
    // I1: disable macOS Press-and-Hold accent popup process-locally so holding WASD/E never hijacks keys.
    [[NSUserDefaults standardUserDefaults] registerDefaults:@{@"ApplePressAndHoldEnabled": @NO}];
    update_sleep_assertion(true);
    std::atexit([] {
      update_sleep_assertion(false);
    });
    dispatch_async(dispatch_get_main_queue(), ^{
      if (g_app_active.load(std::memory_order_acquire)) tis_api().enforce_abc_main();
    });
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    if (!nc) return;
    NSOperationQueue *mq = [NSOperationQueue mainQueue];
    [nc addObserverForName:NSProcessInfoThermalStateDidChangeNotification object:nil queue:nil usingBlock:^(NSNotification *) {
      g_thermal_state.store((int)[NSProcessInfo processInfo].thermalState, std::memory_order_relaxed);
    }];
    auto on_resign = ^(NSNotification *) {
      g_app_active.store(false, std::memory_order_release);
      g_app_fg_resume_at.store(CACurrentMediaTime() + 0.65, std::memory_order_release);
      update_sleep_assertion(false);
      tis_api().restore_main();
    };
    auto on_active = ^(NSNotification *) {
      g_app_active.store(true, std::memory_order_release);
      g_win_minimized.store(false, std::memory_order_release);
      NSUInteger st = 0;
      const bool occluded = app_windows_occluded(&st);
      if (g_win_occluded.exchange(occluded) != occluded)
        BLOG("window %s on activate (occlusion state %#lx)", occluded ? "hidden" : "visible again", (unsigned long)st);
      g_app_fg_resume_at.store(CACurrentMediaTime() + 0.65, std::memory_order_release);
      update_sleep_assertion(!occluded);
      tis_api().enforce_abc_main();
    };
    [nc addObserverForName:@"NSApplicationWillResignActiveNotification" object:nil queue:mq usingBlock:on_resign];
    [nc addObserverForName:@"NSApplicationDidResignActiveNotification" object:nil queue:mq usingBlock:on_resign];
    [nc addObserverForName:@"NSApplicationWillBecomeActiveNotification" object:nil queue:mq usingBlock:on_active];
    [nc addObserverForName:@"NSApplicationDidBecomeActiveNotification" object:nil queue:mq usingBlock:on_active];
    [nc addObserverForName:@"NSApplicationWillTerminateNotification" object:nil queue:mq usingBlock:^(NSNotification *) {
      update_sleep_assertion(false);
      tis_api().restore_main();
    }];
    // Mission Control / Exposé, another Space, or a covering window: CAMetalLayer hands out no drawable for an
    // invisible window until nextDrawable times out (1 s each), and frame generation asks for 2-3 a frame. While
    // all real app windows are occluded, presents are skipped like those of an inactive app.
    [nc addObserverForName:@"NSWindowDidChangeOcclusionStateNotification" object:nil queue:mq usingBlock:^(NSNotification *n) {
      id win = n.object;
      if (!win || ![win respondsToSelector:@selector(occlusionState)]) return;
      if (!((BOOL (*)(id, SEL))objc_msgSend)(win, sel_registerName("isVisible"))) return;
      if ([win respondsToSelector:sel_registerName("frame")]) {
#if defined(__x86_64__)
        const CGRect fr = ((CGRect (*)(id, SEL))objc_msgSend_stret)(win, sel_registerName("frame"));
#else
        const CGRect fr = ((CGRect (*)(id, SEL))objc_msgSend)(win, sel_registerName("frame"));
#endif
        if (fr.size.width < 64.0 || fr.size.height < 64.0) return;
      }
      NSUInteger st = 0;
      const bool occluded = app_windows_occluded(&st);
      if (g_win_occluded.exchange(occluded) != occluded) {
        BLOG("window %s (occlusion state %#lx)", occluded ? "hidden" : "visible again", (unsigned long)st);
        g_app_fg_resume_at.store(CACurrentMediaTime() + 0.65, std::memory_order_release);
      }
    }];
    [nc addObserverForName:@"NSWindowWillMiniaturizeNotification" object:nil queue:mq usingBlock:^(NSNotification *) {
      g_win_minimized.store(true, std::memory_order_release);
      g_app_fg_resume_at.store(CACurrentMediaTime() + 0.65, std::memory_order_release);
    }];
    [nc addObserverForName:@"NSWindowDidDeminiaturizeNotification" object:nil queue:mq usingBlock:^(NSNotification *) {
      g_win_minimized.store(false, std::memory_order_release);
      g_app_fg_resume_at.store(CACurrentMediaTime() + 0.65, std::memory_order_release);
    }];
  });
}

bool present_app_active() {
  return g_app_active.load(std::memory_order_acquire) && !g_win_minimized.load(std::memory_order_acquire) &&
         !g_win_occluded.load(std::memory_order_acquire);
}

bool present_fg_allowed() {
  return present_app_active() && CACurrentMediaTime() >= g_app_fg_resume_at.load(std::memory_order_acquire);
}


std::string pacing_state_text() {
  char b[96];
  snprintf(b, sizeof(b), "app active %d, minimized %d, window hidden %d", (int)g_app_active.load(), (int)g_win_minimized.load(),
           (int)g_win_occluded.load());
  return b;
}

// Always synchronised with the display (2026-12-02): with the game's VSync off, displaySyncEnabled = NO tears
// visibly in direct-to-display (captured, full screen) presentation; on a 120 Hz panel the sync costs at most
// ~8 ms of latency. D3D12MTL_ALLOW_TEARING=1 follows the game's sync interval as before.
// Always synchronised with the display under Reflex Off/On to prevent tearing in Direct fullscreen.
// Under Reflex On + Boost (ll_mode >= 2) with game VSync OFF (sync_interval == 0), honors zero-VBlank
// immediate presentation (cuts 4-16 ms scanout wait; live toggle D3D12MTL_LL_BOOST_NOSYNC=0 disables).
bool pacing_display_sync(uint32_t sync_interval, int ll_mode) {
  ensure_app_lifecycle_observers();
  static const bool allow_tearing = getenv("D3D12MTL_ALLOW_TEARING") && getenv("D3D12MTL_ALLOW_TEARING")[0] == '1';
  const bool boost_nosync = (ll_mode >= 2) && (live_value("D3D12MTL_LL_BOOST_NOSYNC", 1.0) > 0.0);
  return ((allow_tearing || boost_nosync) ? sync_interval > 0 : true) && present_fg_allowed();
}

static std::atomic<int> g_active_ll_mode{0};
static std::atomic<bool> g_pacing_heavy_gpu{false};

int pacing_active_low_latency() {
  return g_active_ll_mode.load(std::memory_order_relaxed);
}

bool pacing_heavy_gpu() {
  return g_pacing_heavy_gpu.load(std::memory_order_relaxed);
}

// Effective Apple Low Latency (DXM-LL) mode:
//   0 = Off, 1 = On (1-frame GPU queue, FG queue depth 1, pre-input pacing, 2 drawables non-FG),
//   2 = On + Boost (tighter 300 us pacer cushion, real-frame VBlank trim in FG, direct queue, early-kick CB, P-core QoS).
// Priority: explicit D3D12MTL_LOW_LATENCY env/live -> in-game NVIDIA Reflex SetSleepMode -> Auto On (1).
int pacing_effective_low_latency(const SwapChain *S) {
  const int env_ll = (int)live_value("D3D12MTL_LOW_LATENCY", -1.0);
  int mode = 1;
  if (env_ll >= 0) mode = std::clamp(env_ll, 0, 2);
  else if (S && S->reflex_mode >= 0) mode = std::clamp(S->reflex_mode, 0, 2);
  g_active_ll_mode.store(mode, std::memory_order_relaxed);
  return mode;
}

void pacing_note_presented_latency(const std::shared_ptr<std::atomic<float>> &scan_ms,
                                   const std::shared_ptr<std::atomic<float>> &tot_ms,
                                   double presented_t, double submit_t, double input_t) {
  if (presented_t <= 0.0 || !std::isfinite(presented_t)) return;
  if (scan_ms && submit_t > 0.0 && presented_t >= submit_t) {
    const float raw = (float)std::clamp((presented_t - submit_t) * 1000.0, 0.5, 250.0);
    const float prev = scan_ms->load(std::memory_order_relaxed);
    scan_ms->store(prev <= 0.0f ? raw : prev * 0.85f + raw * 0.15f, std::memory_order_relaxed);
  }
  if (tot_ms && input_t > 0.0 && presented_t >= input_t) {
    const float raw = (float)std::clamp((presented_t - input_t) * 1000.0, 1.0, 350.0);
    const float prev = tot_ms->load(std::memory_order_relaxed);
    tot_ms->store(prev <= 0.0f ? raw : prev * 0.85f + raw * 0.15f, std::memory_order_relaxed);
  }
}

static void attach_present_latency_handler(id<CAMetalDrawable> drawable,
                                           std::shared_ptr<std::atomic<float>> scan_keep,
                                           std::shared_ptr<std::atomic<float>> tot_keep,
                                           double submit_t, double input_t,
                                           bool pace_log_on, double min_dur, int pace_mode) {
  if (!drawable) return;
  [drawable addPresentedHandler:^(id<MTLDrawable> d) {
    const double pt = d.presentedTime;
    if (pt <= 0.0) return;
    pacing_note_presented_latency(scan_keep, tot_keep, pt, submit_t, input_t);
    if (!pace_log_on) return;
    static std::mutex &pm = *new std::mutex;
    static double prev_pt = 0.0, t0 = 0.0, sum = 0.0, sum2 = 0.0;
    static std::vector<double> &dts = *new std::vector<double>;
    std::lock_guard<std::mutex> lk(pm);
    if (t0 == 0.0) t0 = pt;
    if (prev_pt > 0.0) {
      const double dt = pt - prev_pt;
      if (dt > 0.0 && dt < 1.0 && dts.size() < 4096) {
        dts.push_back(dt);
        sum += dt;
        sum2 += dt * dt;
      }
    }
    prev_pt = pt;
    if (pt - t0 >= 5.0 && dts.size() >= 10) {
      const size_t n = dts.size();
      const double mean = sum / (double)n;
      const double var = std::max(0.0, sum2 / (double)n - mean * mean);
      const double sd = std::sqrt(var);
      std::sort(dts.begin(), dts.end());
      const double p50 = dts[n / 2];
      const double p95 = dts[std::min(n - 1, (size_t)(n * 0.95))];
      const double p99 = dts[std::min(n - 1, (size_t)(n * 0.99))];
      const double mn = dts.front();
      const double mx = dts.back();
      BLOG("present pacing: %zu frames, mean %.2f ms (%.1f fps), sd %.2f ms, p50 %.2f, p95 %.2f, p99 %.2f, min %.2f, max %.2f ms (min_dur %.2f ms, mode %d)",
           n, mean * 1000.0, mean > 0.0 ? 1.0 / mean : 0.0, sd * 1000.0,
           p50 * 1000.0, p95 * 1000.0, p99 * 1000.0, mn * 1000.0, mx * 1000.0,
           min_dur * 1000.0, pace_mode);
      dts.clear();
      sum = sum2 = 0.0;
      t0 = pt;
    }
  }];
}

// Adaptive hardware frame pacing (D3D12MTL_FRAME_PACE, live, default 1) and optional FPS cap
// (D3D12MTL_FPS_LIMIT, live, default 0) via CAMetalDrawable presentAfterMinimumDuration:, plus
// real CoreAnimation presentedTime latency telemetry.
void pacing_present_drawable(SwapChain *S, id<CAMetalDrawable> drawable, uint32_t sync_interval) {
  static const bool pace_log_on =
      (getenv("D3D12MTL_PACE_LOG") && getenv("D3D12MTL_PACE_LOG")[0] == '1') ||
      (getenv("D3D12MTL_PROFILE") && getenv("D3D12MTL_PROFILE")[0] == '1');
  const int ll_mode = pacing_effective_low_latency(S);
  const int pace_mode = (int)live_value("D3D12MTL_FRAME_PACE", 1);
  double fps_limit = live_value("D3D12MTL_FPS_LIMIT", 0);
  if (!S->probe) {
    refresh_power_thermal_state();
    const double guard_cap = g_guard_fps_cap.load(std::memory_order_relaxed);
    if (guard_cap >= 10.0) {
      fps_limit = (fps_limit >= 10.0) ? std::min(fps_limit, guard_cap) : guard_cap;
    }
  }
  const double pace_frac = live_value("D3D12MTL_PACE_FRAC", 0.92);
  const double pace_margin_ms = live_value("D3D12MTL_PACE_MARGIN_MS", 2.5);

  const double now = CACurrentMediaTime();
  if (S->pace_last > 0.0) {
    const double dt = now - S->pace_last;
    if (dt >= 0.004 && dt <= 0.125) {
      const double work_dt = std::max(0.001, dt - S->present_hold_s);
      if (S->pace_ema <= 0.0) {
        S->pace_ema = dt;
        S->pace_work_ema = work_dt;
      } else {
        const double alpha = (dt < S->pace_ema) ? 0.25 : 0.12;
        S->pace_ema += alpha * (dt - S->pace_ema);
        const double w_alpha = (work_dt < S->pace_work_ema) ? 0.25 : 0.12;
        S->pace_work_ema += w_alpha * (work_dt - S->pace_work_ema);
      }
    } else if (dt > 0.125) {
      S->pace_ema = 0.0;
      S->pace_work_ema = 0.0;
      g_pacing_heavy_gpu.store(false, std::memory_order_relaxed);
    }
    if (S->pace_ema > 0.020) g_pacing_heavy_gpu.store(true, std::memory_order_relaxed);
    else if (S->pace_ema > 0.0 && S->pace_ema < 0.017) g_pacing_heavy_gpu.store(false, std::memory_order_relaxed);
  }
  S->pace_last = now;

  double min_dur = 0.0;
  const bool synced = present_fg_allowed() && pacing_display_sync(sync_interval, ll_mode);
  if (synced) {
    // Under Apple Low Latency (ll_mode >= 1) or VSync OFF (sync_interval == 0), skip speculative
    // presentAfterMinimumDuration holds that add 8-16 ms of CoreAnimation display delay; when VSync
    // is ON with ll_mode == 0, drive min_dur from unheld work time (pace_work_ema) so CoreAnimation
    // holds can never feed back into pace_ema and trap a fast frame in a lower VBlank harmonic.
    if (sync_interval > 0 && ll_mode == 0 && pace_mode > 0 && S->pace_work_ema > (1.0 / 85.0)) {
      min_dur = std::clamp(S->pace_work_ema * pace_frac - pace_margin_ms * 0.001, 0.0, 0.045);
    }
    if (fps_limit >= 10.0) {
      min_dur = std::max(min_dur, std::max(0.0, (1.0 / fps_limit) - 0.0015));
    }
  } else if (fps_limit >= 10.0 && present_fg_allowed()) {
    // GAP-D-08 / P5: honor D3D12MTL_FPS_LIMIT even under -dxm-allow-tearing using mach_wait_until (0 busy-spin).
    const double period = 1.0 / fps_limit;
    if (S->fps_cap_next_t <= 0.0 || now - S->fps_cap_next_t > 0.25) {
      S->fps_cap_next_t = now + period;
    } else {
      const double wait_s = S->fps_cap_next_t - now;
      if (wait_s > 0.0002 && wait_s < 0.25) {
        static mach_timebase_info_data_t tb = [] { mach_timebase_info_data_t t{}; mach_timebase_info(&t); return t; }();
        const uint64_t wait_ns = (uint64_t)(wait_s * 1e9);
        const uint64_t ticks = (wait_ns * (uint64_t)tb.denom) / (uint64_t)tb.numer;
        mach_wait_until(mach_absolute_time() + ticks);
        S->present_hold_s += wait_s;
      }
      S->fps_cap_next_t += period;
    }
  }

  if (!S->probe || pace_log_on) {
    const double submit_t = CACurrentMediaTime();
    const double input_t = (S->last_frame_input_t > 0.0 && S->last_frame_input_t <= submit_t)
                               ? S->last_frame_input_t
                               : submit_t;
    attach_present_latency_handler(drawable, S->ll_scanout_ms, S->ll_total_ms, submit_t, input_t,
                                   pace_log_on, min_dur, pace_mode);
  }

  if (min_dur > 0.001) [drawable presentAfterMinimumDuration:min_dur];
  else [drawable present];
}

// D3D12MTL_MAX_FRAME_LATENCY (live, 0 = off) & Apple Low Latency (DXM-LL): caps unfinished GPU frames
// to 1 when Low Latency / Reflex is active and shifts Present stall time to pre-input sleep.
void pacing_after_present(SwapChain *S, Queue *q) {
  if (q) {
      const int ll_mode = pacing_effective_low_latency(S);
      // Respect explicit D3D12MTL_MAX_FRAME_LATENCY env/live first; otherwise Low Latency enforces 1 in-flight frame
      // (or 2 when heavily GPU-bound <50 FPS so CPU submission overlaps with GPU execution).
      const int env_lim = (int)live_value("D3D12MTL_MAX_FRAME_LATENCY", -1.0);
      const int ll_lim = pacing_heavy_gpu() ? 2 : 1;
      const int lim = env_lim >= 0 ? env_lim
                    : (ll_mode >= 1 ? ll_lim : (S->reflex_latency >= 0 ? S->reflex_latency : 0));
      S->reflex_pacer.set_boost(ll_mode >= 2);
      if (ll_mode >= 2 && present_app_active() && !S->probe) {
        // Reflex On + Boost: keep the present/game thread pinned at USER_INTERACTIVE QoS on P-cores.
        static thread_local bool tl_ll_boosted = false;
        if (!tl_ll_boosted) {
          pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
          tl_ll_boosted = true;
        }
      }
      S->latency_marks.push_back(q->submits);
      while ((int)S->latency_marks.size() > std::max(lim, 1) + 8) S->latency_marks.pop_front();
      // How many presented frames the GPU has not finished yet (before any wait), and the time waited.
      static double st_t0 = CACurrentMediaTime(), st_wait = 0; static uint64_t st_n = 0, st_depth = 0;
      const uint64_t done = q->timeline.signaledValue;
      for (uint64_t m : S->latency_marks) st_depth += m > done ? 1 : 0;
      st_n++;
      if (lim > 0 && present_app_active()) {
        const double tw = CACurrentMediaTime();
        while ((int)S->latency_marks.size() > lim) {
          const uint64_t v = S->latency_marks.front();
          S->latency_marks.pop_front();
          if ((int)S->latency_marks.size() < lim) break;
          if (q->timeline.signaledValue < v) [q->timeline waitUntilSignaledValue:v timeoutMS:100];
        }
        const double w_tl = CACurrentMediaTime() - tw;
        st_wait += w_tl;
        S->present_hold_s += w_tl;
      }
      const double now = CACurrentMediaTime();
      S->last_present_hold_us = (uint32_t)llround(std::clamp(S->present_hold_s, 0.0, 0.250) * 1e6);
      S->reflex_pacer.on_present_complete((uint64_t)(now * 1e6), S->last_present_hold_us);
      double slept_s = 0.0;
      // Standalone Unix pre-input pacer: runs whenever DXM-LL >= 1 and NvAPI_D3D_Sleep did NOT run on this frame
      // (covers both non-Reflex games and Reflex games that call SetSleepMode without per-frame D3D_Sleep).
      const bool game_slept = S->reflex_sleep_active;
      S->reflex_sleep_active = false;
      const bool standalone_pace = (!game_slept) && present_app_active() && !S->probe &&
                                   ((ll_mode >= 1 && live_value("D3D12MTL_LATENCY_PACE", 1.0) > 0.0) ||
                                    live_value("D3D12MTL_LATENCY_PACE", 0.0) > 0.0);
      if (standalone_pace) {
        const uint64_t sleep_us = S->reflex_pacer.plan_pre_input_sleep_us(0);
        if (sleep_us >= 250) {
          static mach_timebase_info_data_t tb = [] { mach_timebase_info_data_t t{}; mach_timebase_info(&t); return t; }();
          const uint64_t ticks = ((sleep_us * 1000ull) * (uint64_t)tb.denom) / (uint64_t)tb.numer;
          const double t0 = CACurrentMediaTime();
          mach_wait_until(mach_absolute_time() + ticks);
          slept_s = std::max(0.0, CACurrentMediaTime() - t0);
          S->reflex_pacer.note_slept_before_input(std::min<uint64_t>(sleep_us, (uint64_t)(slept_s * 1e6)));
        } else {
          S->reflex_pacer.note_slept_before_input(0);
        }
      } else if (game_slept && ll_mode >= 1) {
        // Game ran NvAPI_D3D_Sleep right before input sampling; reflect expected pre-input shift in telemetry.
        slept_s = (double)std::min<uint64_t>(S->reflex_pacer.next_sleep_us, 40000ull) * 1e-6;
      }
      const double done_t = CACurrentMediaTime();
      S->last_present_end_t = done_t;
      S->last_frame_input_t = (game_slept && ll_mode >= 1) ? (done_t + slept_s) : done_t;
      if (now - st_t0 > 5) {
        BLOG("frame latency (DXM-LL=%d): limit %d, %.2f presented frames unfinished on GPU (avg), present waited %.1f ms/f (hold %.2f ms, next sleep %.2f ms, est total %.1f ms, scanout %.1f ms, %llu resets, %llu backoffs)",
             ll_mode, lim, st_n ? (double)st_depth / st_n : 0.0, st_n ? st_wait * 1000 / st_n : 0.0,
             S->last_present_hold_us / 1000.0, S->reflex_pacer.next_sleep_us / 1000.0,
             S->ll_total_ms->load(std::memory_order_relaxed), S->ll_scanout_ms->load(std::memory_order_relaxed),
             (unsigned long long)S->reflex_pacer.resets, (unsigned long long)S->reflex_pacer.backoffs);
        st_t0 = now; st_wait = 0; st_n = st_depth = 0;
      }
    }
}

// D3D12MTL_CAPTURE_GUARD=1 (the Steam tool sets it with CaptureDisplaysForFullscreen): Wine's Mac driver
// releases the captured displays at Cmd+Tab; when the game is brought back, it looks for a full-screen
// window (updateFullscreenWindows) before Unreal has restored its minimized window, finds none, and the
// game stays composited by WindowServer (~20 % of the GPU in Expedition 33). Twice a second, on the main
// thread: when the app is active and the swap chain's window is visible, not minimized, covers its screen
// and that display is not captured for 1 s, ask Wine's controller to look again (the same call it makes
// itself; it captures only if its own window counts as full screen). Logs each change.
void capture_guard(SwapChain *S) {
  static const bool on = getenv("D3D12MTL_CAPTURE_GUARD") && getenv("D3D12MTL_CAPTURE_GUARD")[0] == '1';
  if (!on || !S->layer) return;
  static double last = 0;
  const double now = CACurrentMediaTime();
  if (now - last < 0.5) return;
  last = now;
  static std::atomic<bool> busy{false};
  if (busy.exchange(true)) return;
  CAMetalLayer *layer = S->layer;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      static int streak = 0, state = -1; // state: 0 n/a, 1 captured, 2 not captured
      auto msg_b = [](id o, const char *sel) { return ((BOOL (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel)); };
      auto msg_o = [](id o, const char *sel) { return ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel)); };
      auto msg_r = [](id o, const char *sel) { return ((CGRect (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel)); };
      int now_state = 0;
      id ctl = nil;
      Class wc = NSClassFromString(@"WineApplicationController");
      if (wc && [(id)wc respondsToSelector:sel_registerName("sharedController")]) ctl = msg_o((id)wc, "sharedController");
      // Wine's own record of the capture (CGDisplayIsCaptured is no longer supported by macOS)
      auto captured = [&]() -> bool {
        BOOL v = NO;
        @try { v = [[ctl valueForKey:@"displaysCapturedForFullscreen"] boolValue]; } @catch (id) {}
        return v;
      };
      id app = msg_o((id)NSClassFromString(@"NSApplication"), "sharedApplication");
      id view = (id)layer.delegate;
      id win = view && [view respondsToSelector:sel_registerName("window")] ? msg_o(view, "window") : nil;
      id screen = win ? msg_o(win, "screen") : nil;
      const bool active = app && msg_b(app, "isActive"), visible = win && msg_b(win, "isVisible"),
                 mini = win && msg_b(win, "isMiniaturized");
      CGRect wf = win ? msg_r(win, "frame") : CGRectZero;
      const CGRect sf = screen ? msg_r(screen, "frame") : CGRectZero;
      // When switching from Exclusive Fullscreen to Borderless, macOS/winemac can leave a screen-sized
      // borderless window shifted below the menu bar (e.g. y = -37..-66), exposing the menu bar and
      // forcing Composited mode (~20% GPU). Snap it back to the screen frame so Wine captures it.
      if (ctl && active && present_fg_allowed() && visible && !mini && win && screen && !CGRectEqualToRect(wf, sf) &&
          fabs(wf.size.width - sf.size.width) <= 1.0 && fabs(wf.size.height - sf.size.height) <= 1.0) {
        const NSUInteger mask = ((NSUInteger (*)(id, SEL))objc_msgSend)(win, sel_registerName("styleMask"));
        if (!(mask & 1 /* NSWindowStyleMaskTitled */)) {
          ((void (*)(id, SEL, CGRect, BOOL))objc_msgSend)(win, sel_registerName("setFrame:display:"), sf, YES);
          wf = msg_r(win, "frame");
          if (CGRectEqualToRect(wf, sf)) {
            if ([ctl respondsToSelector:sel_registerName("updateFullscreenWindows")]) {
              ((void (*)(id, SEL))objc_msgSend)(ctl, sel_registerName("updateFullscreenWindows"));
              if ([ctl respondsToSelector:sel_registerName("adjustWindowLevels")])
                ((void (*)(id, SEL))objc_msgSend)(ctl, sel_registerName("adjustWindowLevels"));
            }
            BLOG("display capture: snapped displaced borderless window back to screen (%.0fx%.0f), captured=%d",
                 sf.size.width, sf.size.height, (int)captured());
          }
        }
      }
      if (ctl && active && visible && !mini && CGRectEqualToRect(wf, sf)) {
        if (!layer.opaque) layer.opaque = YES;
        if (win) {
          if (!msg_b(win, "isOpaque")) ((void (*)(id, SEL, BOOL))objc_msgSend)(win, sel_registerName("setOpaque:"), YES);
          if (msg_b(win, "hasShadow")) ((void (*)(id, SEL, BOOL))objc_msgSend)(win, sel_registerName("setHasShadow:"), NO);
        }
        now_state = captured() ? 1 : 2;
      }
      if (now_state != state) {
        BLOG("display capture: %s (active %d, visible %d, minimized %d, window %.0f,%.0f %.0fx%.0f, screen %.0fx%.0f)",
             now_state == 1 ? "full-screen window, display captured (direct)"
             : now_state == 2 ? "full-screen window, display NOT captured (composited)"
                              : "not applicable",
             (int)active, (int)visible, (int)mini, wf.origin.x, wf.origin.y, wf.size.width, wf.size.height, sf.size.width,
             sf.size.height);
        state = now_state;
      }
      // D3D12MTL_TEST_CMDTAB (live, tests only): 1 = what Wine does at Cmd+Tab (release the capture, activate
      // another app); 3 = the same with the window minimized first; 2 = bring this app back to the front.
      static int test_step = 0;
      const int want = (int)live_value("D3D12MTL_TEST_CMDTAB", 0);
      if (want != test_step) {
        test_step = want;
        if ((want == 1 || want == 3) && [ctl respondsToSelector:sel_registerName("handleCommandTab")]) {
          BLOG("display capture test: Cmd+Tab away%s", want == 3 ? ", window minimized" : "");
          if (want == 3 && win) ((void (*)(id, SEL, id))objc_msgSend)(win, sel_registerName("miniaturize:"), nil);
          ((void (*)(id, SEL))objc_msgSend)(ctl, sel_registerName("handleCommandTab"));
        } else if (want == 2 && app) {
          BLOG("display capture test: back to the game");
          ((void (*)(id, SEL, BOOL))objc_msgSend)(app, sel_registerName("activateIgnoringOtherApps:"), YES);
        }
      }
      streak = now_state == 2 ? streak + 1 : 0;
      if (streak >= 2) {
        streak = 0;
        BOOL wine_fs = NO;
        @try { wine_fs = [[win valueForKey:@"fullscreen"] boolValue]; } @catch (id) {}
        if ([ctl respondsToSelector:sel_registerName("updateFullscreenWindows")]) {
          ((void (*)(id, SEL))objc_msgSend)(ctl, sel_registerName("updateFullscreenWindows"));
          if ([ctl respondsToSelector:sel_registerName("adjustWindowLevels")])
            ((void (*)(id, SEL))objc_msgSend)(ctl, sel_registerName("adjustWindowLevels"));
        }
        BLOG("display capture: asked Wine to capture again (its window full screen: %d): %s", (int)wine_fs,
             captured() ? "captured" : "still not captured");
      }
    }
    busy = false;
  });
}


} // namespace d3d12mtl::backend
