#include "dxgi_fullscreen.hpp"

#include <numeric>

namespace d3d12mtl {

namespace {

void notify_fullscreen_owner(HMONITOR mon, bool owned) {
  if (!mon) return;
  using fn_t = void(WINAPI *)(HMONITOR, BOOL);
  static fn_t fn = nullptr;
  if (!fn) {
    HMODULE m = GetModuleHandleA("dxgi.dll");
    if (m) fn = reinterpret_cast<fn_t>(reinterpret_cast<void *>(GetProcAddress(m, "d3d12mtl_dxgi_set_fullscreen_owner")));
  }
  if (fn) fn(mon, owned ? TRUE : FALSE);
}

struct TransitionGuard {
  bool &flag;
  explicit TransitionGuard(bool &f) : flag(f) { flag = true; }
  ~TransitionGuard() { flag = false; }
  TransitionGuard(const TransitionGuard &) = delete;
  TransitionGuard &operator=(const TransitionGuard &) = delete;
};

UINT64 query_system_dpi() {
  using PFN_GetDpiForSystem = UINT(WINAPI *)(void);
  static auto fn = reinterpret_cast<PFN_GetDpiForSystem>(
      reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForSystem")));
  UINT dpi = fn ? fn() : 96u;
  return dpi ? (UINT64)dpi : 96ull;
}

bool mode_ratio_safe(UINT64 dpi, UINT64 physical, UINT64 size) {
  if (!size || !physical) return false;
  return (dpi * physical) / std::gcd(dpi * physical, size) < 65536ull;
}

IDXGIOutput *find_output_for_hwnd(IDXGIFactory *factory, HWND hwnd) {
  if (!factory) return nullptr;
  IDXGIAdapter *ad = nullptr;
  if (FAILED(factory->EnumAdapters(0, &ad)) || !ad) return nullptr;
  HMONITOR want = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
  IDXGIOutput *found = nullptr;
  if (want) {
    for (UINT i = 0;; i++) {
      IDXGIOutput *cand = nullptr;
      if (FAILED(ad->EnumOutputs(i, &cand)) || !cand) break;
      DXGI_OUTPUT_DESC od = {};
      if (SUCCEEDED(cand->GetDesc(&od)) && od.Monitor == want) {
        found = cand;
        break;
      }
      cand->Release();
    }
  }
  if (!found) ad->EnumOutputs(0, &found);
  ad->Release();
  return found;
}

LONG compute_fs_style(LONG base_style) {
  return base_style & ~(LONG)(WS_POPUP | WS_OVERLAPPEDWINDOW);
}

LONG compute_fs_exstyle(LONG base_exstyle) {
  return (base_exstyle & ~(LONG)(WS_EX_DLGMODALFRAME | WS_EX_TOOLWINDOW | WS_EX_OVERLAPPEDWINDOW | WS_EX_CONTEXTHELP)) |
         (LONG)WS_EX_TOPMOST;
}

}

FullscreenController::~FullscreenController() { shutdown(); }

void FullscreenController::init(HWND hwnd, bool composition, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs_desc) {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  hwnd_ = hwnd;
  composition_ = composition;
  if (fs_desc) {
    fs_desc_ = *fs_desc;
    fs_desc_.Windowed = TRUE;
  } else {
    fs_desc_ = {{0, 0}, DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED, DXGI_MODE_SCALING_UNSPECIFIED, TRUE};
  }
}

bool FullscreenController::defer_initial_fullscreen_enabled() {
  static const bool enabled = [] {
    char v[16];
    DWORD n = GetEnvironmentVariableA("D3D12MTL_DEFER_INITIAL_FULLSCREEN", v, sizeof(v));
    return n > 0 && n < sizeof(v) && v[0] != '0' && v[0] != 'f' && v[0] != 'F';
  }();
  return enabled;
}

void FullscreenController::defer_initial_fullscreen(IDXGIOutput *target) {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  if (deferred_target_) {
    deferred_target_->Release();
    deferred_target_ = nullptr;
  }
  if (target) {
    target->AddRef();
    deferred_target_ = target;
  }
  deferred_fullscreen_.store(true, std::memory_order_release);
}

void FullscreenController::commit_deferred_fullscreen(IDXGIFactory *factory, UINT buffer_w, UINT buffer_h, UINT flags) {
  if (!deferred_fullscreen_.load(std::memory_order_acquire)) return;
  std::lock_guard<std::recursive_mutex> lk(mu_);
  if (!deferred_fullscreen_.load(std::memory_order_relaxed)) return;
  deferred_fullscreen_.store(false, std::memory_order_release);
  IDXGIOutput *target = deferred_target_;
  deferred_target_ = nullptr;
  if (!fullscreen_ && !in_transition_) {
    enter_fullscreen_locked(target, factory, buffer_w, buffer_h, flags);
  }
  if (target) target->Release();
}

void FullscreenController::shutdown() {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  deferred_fullscreen_.store(false, std::memory_order_release);
  if (deferred_target_) {
    deferred_target_->Release();
    deferred_target_ = nullptr;
  }
  if (!fullscreen_) {
    if (output_) {
      output_->Release();
      output_ = nullptr;
    }
    monitor_ = nullptr;
    return;
  }
  if (hwnd_ && IsWindow(hwnd_)) sync_app_window_changes_locked();
  restore_display_mode_locked(monitor_);
  notify_fullscreen_owner(monitor_, false);
  if (output_) {
    output_->Release();
    output_ = nullptr;
  }
  if (hwnd_ && IsWindow(hwnd_)) {
    if (GetWindowLongW(hwnd_, GWL_STYLE) != saved_style_) SetWindowLongW(hwnd_, GWL_STYLE, saved_style_);
    if (IsWindow(hwnd_) && GetWindowLongW(hwnd_, GWL_EXSTYLE) != saved_exstyle_)
      SetWindowLongW(hwnd_, GWL_EXSTYLE, saved_exstyle_);
    HWND insert_after = (saved_exstyle_ & WS_EX_TOPMOST) ? HWND_TOPMOST : HWND_NOTOPMOST;
    if (IsWindow(hwnd_)) {
      SetWindowPos(hwnd_, insert_after, saved_rect_.left, saved_rect_.top, saved_rect_.right - saved_rect_.left,
                   saved_rect_.bottom - saved_rect_.top, SWP_FRAMECHANGED | SWP_NOACTIVATE);
    }
  }
  monitor_ = nullptr;
  mode_changed_ = false;
  fullscreen_ = false;
  fs_desc_.Windowed = TRUE;
}

void FullscreenController::sync_app_window_changes_locked() {
  if (!hwnd_ || !IsWindow(hwnd_)) return;
  RECT cur_rect = {};
  GetWindowRect(hwnd_, &cur_rect);
  LONG cur_style = GetWindowLongW(hwnd_, GWL_STYLE);
  LONG cur_exstyle = GetWindowLongW(hwnd_, GWL_EXSTYLE);
  const bool rect_changed = !EqualRect(&cur_rect, &fs_rect_);
  const bool style_changed = (cur_style != fs_style_) ||
                             ((cur_exstyle & ~(LONG)WS_EX_TOPMOST) != (fs_exstyle_ & ~(LONG)WS_EX_TOPMOST));
  if (rect_changed) saved_rect_ = cur_rect;
  if (rect_changed || style_changed) {
    saved_style_ = cur_style;
    saved_exstyle_ = cur_exstyle;
  }
}

bool FullscreenController::apply_display_mode_locked(HMONITOR mon, UINT width, UINT height, DXGI_RATIONAL refresh,
                                                     bool allow_mode_switch, bool *out_changed) {
  if (!allow_mode_switch || !mon || !width || !height) return true;
  MONITORINFOEXW mi = {};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(mon, &mi)) return false;

  DEVMODEW cur = {};
  cur.dmSize = sizeof(cur);
  if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &cur)) return false;

  DEVMODEW reg = {};
  reg.dmSize = sizeof(reg);
  if (!EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &reg)) reg = cur;

  const DWORD target_hz = (refresh.Numerator && refresh.Denominator) ? (refresh.Numerator / refresh.Denominator) : 0;
  if (cur.dmPelsWidth == width && cur.dmPelsHeight == height && (!target_hz || cur.dmDisplayFrequency == target_hz))
    return true;

  const UINT64 dpi = query_system_dpi();
  if (!mode_ratio_safe(dpi, reg.dmPelsWidth, width) || !mode_ratio_safe(dpi, reg.dmPelsHeight, height))
    return false;

  DEVMODEW dm = {};
  dm.dmSize = sizeof(dm);
  dm.dmPelsWidth = width;
  dm.dmPelsHeight = height;
  dm.dmBitsPerPel = cur.dmBitsPerPel ? cur.dmBitsPerPel : 32;
  dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
  if (target_hz) {
    dm.dmDisplayFrequency = target_hz;
    dm.dmFields |= DM_DISPLAYFREQUENCY;
  }

  LONG status = ChangeDisplaySettingsExW(mi.szDevice, &dm, nullptr, CDS_FULLSCREEN, nullptr);
  if (status != DISP_CHANGE_SUCCESSFUL && (dm.dmFields & DM_DISPLAYFREQUENCY)) {
    dm.dmFields &= ~DM_DISPLAYFREQUENCY;
    status = ChangeDisplaySettingsExW(mi.szDevice, &dm, nullptr, CDS_FULLSCREEN, nullptr);
  }
  if (status == DISP_CHANGE_SUCCESSFUL) {
    if (out_changed) *out_changed = true;
    return true;
  }
  return false;
}

void FullscreenController::restore_display_mode_locked(HMONITOR mon) {
  if (!mode_changed_) return;
  if (!mon && hwnd_) mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY);
  if (!mon) return;
  MONITORINFOEXW mi = {};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(mon, &mi)) return;

  DEVMODEW cur = {};
  cur.dmSize = sizeof(cur);
  DEVMODEW reg = {};
  reg.dmSize = sizeof(reg);
  if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &cur) ||
      !EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &reg)) {
    if (mode_changed_) ChangeDisplaySettingsExW(mi.szDevice, nullptr, nullptr, 0, nullptr);
    return;
  }

  const bool same = cur.dmPelsWidth == reg.dmPelsWidth && cur.dmPelsHeight == reg.dmPelsHeight &&
                    cur.dmBitsPerPel == reg.dmBitsPerPel && cur.dmDisplayFrequency == reg.dmDisplayFrequency;
  if (same) return;

  ChangeDisplaySettingsExW(mi.szDevice, nullptr, nullptr, 0, nullptr);
  DEVMODEW after = {};
  after.dmSize = sizeof(after);
  if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &after)) {
    const bool ok = after.dmPelsWidth == reg.dmPelsWidth && after.dmPelsHeight == reg.dmPelsHeight &&
                    after.dmBitsPerPel == reg.dmBitsPerPel && after.dmDisplayFrequency == reg.dmDisplayFrequency;
    if (!ok) ChangeDisplaySettingsExW(mi.szDevice, &reg, nullptr, 0, nullptr);
  }
}

HRESULT FullscreenController::enter_fullscreen_locked(IDXGIOutput *target, IDXGIFactory *factory, UINT buffer_w,
                                                      UINT buffer_h, UINT flags) {
  if (!hwnd_ || !IsWindow(hwnd_)) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;

  IDXGIOutput *chosen = nullptr;
  if (target) {
    chosen = target;
    chosen->AddRef();
  } else {
    chosen = find_output_for_hwnd(factory, hwnd_);
  }
  if (!chosen) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;

  DXGI_OUTPUT_DESC od = {};
  if (FAILED(chosen->GetDesc(&od)) || !od.Monitor) {
    chosen->Release();
    return DXGI_ERROR_INVALID_CALL;
  }
  HMONITOR mon = od.Monitor;

  RECT prev_rect = {};
  GetWindowRect(hwnd_, &prev_rect);
  LONG prev_style = GetWindowLongW(hwnd_, GWL_STYLE);
  LONG prev_exstyle = GetWindowLongW(hwnd_, GWL_EXSTYLE);
  LONG new_style = compute_fs_style(prev_style);
  LONG new_exstyle = compute_fs_exstyle(prev_exstyle);

  bool changed_mode = false;
  {
    TransitionGuard tg(in_transition_);
    SetWindowLongW(hwnd_, GWL_STYLE, new_style);
    if (!IsWindow(hwnd_)) {
      chosen->Release();
      return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    SetWindowLongW(hwnd_, GWL_EXSTYLE, new_exstyle);
    if (!IsWindow(hwnd_)) {
      chosen->Release();
      return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }

    const bool allow_switch = (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) != 0;
    apply_display_mode_locked(mon, buffer_w, buffer_h, fs_desc_.RefreshRate, allow_switch, &changed_mode);

    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) mi.rcMonitor = od.DesktopCoordinates;

    SetWindowPos(hwnd_, HWND_TOPMOST, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                 mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOACTIVATE);
    if (!IsWindow(hwnd_)) {
      if (changed_mode) {
        mode_changed_ = true;
        restore_display_mode_locked(mon);
        mode_changed_ = false;
      }
      chosen->Release();
      return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }

    saved_rect_ = prev_rect;
    saved_style_ = prev_style;
    saved_exstyle_ = prev_exstyle;
    fs_rect_ = mi.rcMonitor;
    fs_style_ = new_style;
    fs_exstyle_ = new_exstyle;
    monitor_ = mon;
    output_ = chosen;
    mode_changed_ = changed_mode;
    fullscreen_ = true;
    fs_desc_.Windowed = FALSE;
    notify_fullscreen_owner(monitor_, true);
  }
  return S_OK;
}

HRESULT FullscreenController::leave_fullscreen_locked() {
  if (!hwnd_ || !IsWindow(hwnd_)) {
    restore_display_mode_locked(monitor_);
    notify_fullscreen_owner(monitor_, false);
    if (output_) {
      output_->Release();
      output_ = nullptr;
    }
    monitor_ = nullptr;
    mode_changed_ = false;
    fullscreen_ = false;
    fs_desc_.Windowed = TRUE;
    return S_OK;
  }

  sync_app_window_changes_locked();
  {
    TransitionGuard tg(in_transition_);
    restore_display_mode_locked(monitor_);
    if (GetWindowLongW(hwnd_, GWL_STYLE) != saved_style_) SetWindowLongW(hwnd_, GWL_STYLE, saved_style_);
    if (IsWindow(hwnd_) && GetWindowLongW(hwnd_, GWL_EXSTYLE) != saved_exstyle_)
      SetWindowLongW(hwnd_, GWL_EXSTYLE, saved_exstyle_);
    HWND insert_after = (saved_exstyle_ & WS_EX_TOPMOST) ? HWND_TOPMOST : HWND_NOTOPMOST;
    if (IsWindow(hwnd_)) {
      SetWindowPos(hwnd_, insert_after, saved_rect_.left, saved_rect_.top, saved_rect_.right - saved_rect_.left,
                   saved_rect_.bottom - saved_rect_.top, SWP_FRAMECHANGED | SWP_NOACTIVATE);
    }
    notify_fullscreen_owner(monitor_, false);
    if (output_) {
      output_->Release();
      output_ = nullptr;
    }
    monitor_ = nullptr;
    mode_changed_ = false;
    fullscreen_ = false;
    fs_desc_.Windowed = TRUE;
  }
  return S_OK;
}

HRESULT FullscreenController::set_fullscreen_state(WINBOOL fullscreen, IDXGIOutput *target, IDXGIFactory *factory,
                                                   UINT buffer_w, UINT buffer_h, UINT flags) {
  if (composition_) return DXGI_ERROR_INVALID_CALL;
  const bool want = fullscreen != FALSE;
  if (!want && target) return DXGI_ERROR_INVALID_CALL;

  DXGI_OUTPUT_DESC target_desc = {};
  if (target && FAILED(target->GetDesc(&target_desc))) return DXGI_ERROR_INVALID_CALL;

  std::lock_guard<std::recursive_mutex> lk(mu_);
  deferred_fullscreen_.store(false, std::memory_order_release);
  if (deferred_target_) {
    deferred_target_->Release();
    deferred_target_ = nullptr;
  }
  if (want == fullscreen_) {
    if (!want) return S_OK;
    if (!target) return S_OK;
    if (in_transition_) {
      return (target == output_) ? S_OK : DXGI_STATUS_MODE_CHANGE_IN_PROGRESS;
    }
    if (!hwnd_ || !IsWindow(hwnd_)) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;

    if (target != output_) {
      target->AddRef();
      if (output_) output_->Release();
      output_ = target;
    }
    if (target_desc.Monitor && target_desc.Monitor != monitor_) {
      TransitionGuard tg(in_transition_);
      HMONITOR old_mon = monitor_;
      restore_display_mode_locked(old_mon);
      notify_fullscreen_owner(old_mon, false);

      monitor_ = target_desc.Monitor;
      notify_fullscreen_owner(monitor_, true);
      mode_changed_ = false;
      const bool allow_switch = (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) != 0;
      apply_display_mode_locked(monitor_, buffer_w, buffer_h, fs_desc_.RefreshRate, allow_switch, &mode_changed_);

      MONITORINFOEXW mi = {};
      mi.cbSize = sizeof(mi);
      if (!GetMonitorInfoW(monitor_, &mi)) mi.rcMonitor = target_desc.DesktopCoordinates;
      SetWindowPos(hwnd_, HWND_TOPMOST, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                   mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOACTIVATE);
      if (!IsWindow(hwnd_)) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
      fs_rect_ = mi.rcMonitor;
    }
    return S_OK;
  }

  if (in_transition_) return DXGI_STATUS_MODE_CHANGE_IN_PROGRESS;
  return want ? enter_fullscreen_locked(target, factory, buffer_w, buffer_h, flags) : leave_fullscreen_locked();
}

HRESULT FullscreenController::get_fullscreen_state(WINBOOL *fullscreen, IDXGIOutput **target) const {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  if (fullscreen) *fullscreen = fullscreen_ ? TRUE : FALSE;
  if (target) {
    *target = (fullscreen_ && output_) ? output_ : nullptr;
    if (*target) (*target)->AddRef();
  }
  return S_OK;
}

HRESULT FullscreenController::resize_target(const DXGI_MODE_DESC *mode, UINT flags) {
  if (composition_) return DXGI_ERROR_INVALID_CALL;
  if (!mode) return DXGI_ERROR_INVALID_CALL;
  if ((mode->Width == 0) != (mode->Height == 0)) return DXGI_ERROR_INVALID_CALL;
  if (!hwnd_ || !IsWindow(hwnd_)) return DXGI_ERROR_INVALID_CALL;

  std::lock_guard<std::recursive_mutex> lk(mu_);
  if (in_transition_) return DXGI_STATUS_MODE_CHANGE_IN_PROGRESS;

  TransitionGuard tg(in_transition_);
  if (!fullscreen_) {
    if (mode->Width > 0 && mode->Height > 0) {
      RECT rc = {0, 0, (LONG)mode->Width, (LONG)mode->Height};
      LONG style = GetWindowLongW(hwnd_, GWL_STYLE);
      LONG exstyle = GetWindowLongW(hwnd_, GWL_EXSTYLE);
      AdjustWindowRectEx(&rc, style, FALSE, exstyle);
      SetWindowPos(hwnd_, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    } else {
      SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
  } else {
    sync_app_window_changes_locked();
    const bool allow_switch = (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) != 0;
    if (mode->Width > 0 && mode->Height > 0 && allow_switch) {
      bool ch = false;
      apply_display_mode_locked(monitor_, mode->Width, mode->Height, mode->RefreshRate, true, &ch);
      if (ch) mode_changed_ = true;
    }
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (monitor_ && GetMonitorInfoW(monitor_, &mi)) {
      LONG new_style = compute_fs_style(saved_style_);
      LONG new_exstyle = compute_fs_exstyle(saved_exstyle_);
      if (GetWindowLongW(hwnd_, GWL_STYLE) != new_style) SetWindowLongW(hwnd_, GWL_STYLE, new_style);
      if (IsWindow(hwnd_) && GetWindowLongW(hwnd_, GWL_EXSTYLE) != new_exstyle)
        SetWindowLongW(hwnd_, GWL_EXSTYLE, new_exstyle);
      if (IsWindow(hwnd_)) {
        SetWindowPos(hwnd_, HWND_TOPMOST, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOACTIVATE);
      }
      if (IsWindow(hwnd_)) {
        fs_rect_ = mi.rcMonitor;
        fs_style_ = new_style;
        fs_exstyle_ = new_exstyle;
      }
    }
  }

  if (!IsWindow(hwnd_)) return DXGI_ERROR_INVALID_CALL;
  if (mode->RefreshRate.Numerator != 0) fs_desc_.RefreshRate = mode->RefreshRate;
  fs_desc_.ScanlineOrdering = mode->ScanlineOrdering;
  fs_desc_.Scaling = mode->Scaling;
  return S_OK;
}

IDXGIOutput *FullscreenController::retained_output() const {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  if (!fullscreen_ || !output_) return nullptr;
  output_->AddRef();
  return output_;
}

bool FullscreenController::is_fullscreen() const {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  return fullscreen_;
}

HMONITOR FullscreenController::fullscreen_monitor() const {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  return fullscreen_ ? monitor_ : nullptr;
}

DXGI_SWAP_CHAIN_FULLSCREEN_DESC FullscreenController::fullscreen_desc() const {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  DXGI_SWAP_CHAIN_FULLSCREEN_DESC d = fs_desc_;
  d.Windowed = fullscreen_ ? FALSE : TRUE;
  return d;
}

}
