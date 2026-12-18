#pragma once
#include "dxgi_common.hpp"
#include <atomic>
#include <mutex>

namespace d3d12mtl {

class FullscreenController final {
public:
  FullscreenController() = default;
  ~FullscreenController();

  FullscreenController(const FullscreenController &) = delete;
  FullscreenController &operator=(const FullscreenController &) = delete;

  void init(HWND hwnd, bool composition, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs_desc);
  void shutdown();

  static bool defer_initial_fullscreen_enabled();
  void defer_initial_fullscreen(IDXGIOutput *target);
  void commit_deferred_fullscreen(IDXGIFactory *factory, UINT buffer_w, UINT buffer_h, UINT flags);

  HRESULT set_fullscreen_state(WINBOOL fullscreen, IDXGIOutput *target, IDXGIFactory *factory, UINT buffer_w,
                               UINT buffer_h, UINT flags);
  HRESULT get_fullscreen_state(WINBOOL *fullscreen, IDXGIOutput **target) const;
  HRESULT resize_target(const DXGI_MODE_DESC *mode, UINT flags);

  IDXGIOutput *retained_output() const;
  bool is_fullscreen() const;
  HMONITOR fullscreen_monitor() const;
  DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen_desc() const;

private:
  void sync_app_window_changes_locked();
  bool apply_display_mode_locked(HMONITOR mon, UINT width, UINT height, DXGI_RATIONAL refresh, bool allow_mode_switch,
                                 bool *out_changed);
  void restore_display_mode_locked(HMONITOR mon);
  HRESULT enter_fullscreen_locked(IDXGIOutput *target, IDXGIFactory *factory, UINT buffer_w, UINT buffer_h, UINT flags);
  HRESULT leave_fullscreen_locked();

  mutable std::recursive_mutex mu_;
  HWND hwnd_ = nullptr;
  bool composition_ = false;
  bool fullscreen_ = false;
  bool in_transition_ = false;
  bool mode_changed_ = false;
  std::atomic<bool> deferred_fullscreen_{false};
  IDXGIOutput *deferred_target_ = nullptr;
  IDXGIOutput *output_ = nullptr;
  HMONITOR monitor_ = nullptr;
  DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs_desc_ = {{0, 0}, DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED,
                                              DXGI_MODE_SCALING_UNSPECIFIED, TRUE};
  RECT saved_rect_ = {};
  LONG saved_style_ = 0;
  LONG saved_exstyle_ = 0;
  RECT fs_rect_ = {};
  LONG fs_style_ = 0;
  LONG fs_exstyle_ = 0;
};

}
