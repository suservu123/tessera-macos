#pragma once
#include "d3d12mtl_log.hpp"
namespace d3d12mtl {
template <class T> struct Stub_IDXGIObject : T {
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT data_size, const void *data) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *object) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *data_size, void *data) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **parent) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIFactory : Stub_IDXGIObject<T> {
  HRESULT STDMETHODCALLTYPE EnumAdapters(UINT adapter_idx, IDXGIAdapter **adapter) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND window, UINT flags) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetWindowAssociation(HWND *window) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateSwapChain(IUnknown *device, DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **swapchain) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateSoftwareAdapter(HMODULE swrast, IDXGIAdapter **adapter) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIFactory1 : Stub_IDXGIFactory<T> {
  HRESULT STDMETHODCALLTYPE EnumAdapters1(UINT Adapter, IDXGIAdapter1 **ppAdapter) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  WINBOOL STDMETHODCALLTYPE IsCurrent() override { D3D12MTL_STUB(); return {}; }
};

template <class T> struct Stub_IDXGIFactory2 : Stub_IDXGIFactory1<T> {
  WINBOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override { D3D12MTL_STUB(); return {}; }
  HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown *pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc, IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow(IUnknown *pDevice, IUnknown *pWindow, const DXGI_SWAP_CHAIN_DESC1 *pDesc, IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetSharedResourceAdapterLuid(HANDLE hResource, LUID *pLuid) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE RegisterStereoStatusWindow(HWND WindowHandle, UINT wMsg, DWORD *pdwCookie) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE RegisterStereoStatusEvent(HANDLE hEvent, DWORD *pdwCookie) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  void STDMETHODCALLTYPE UnregisterStereoStatus(DWORD dwCookie) override { D3D12MTL_STUB(); }
  HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusWindow(HWND WindowHandle, UINT wMsg, DWORD *pdwCookie) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusEvent(HANDLE hEvent, DWORD *pdwCookie) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  void STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD dwCookie) override { D3D12MTL_STUB(); }
  HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(IUnknown *pDevice, const DXGI_SWAP_CHAIN_DESC1 *pDesc, IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIFactory3 : Stub_IDXGIFactory2<T> {
  UINT STDMETHODCALLTYPE GetCreationFlags() override { D3D12MTL_STUB(); return {}; }
};

template <class T> struct Stub_IDXGIFactory4 : Stub_IDXGIFactory3<T> {
  HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID luid, REFIID iid, void **adapter) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE EnumWarpAdapter(REFIID iid, void **adapter) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIFactory5 : Stub_IDXGIFactory4<T> {
  HRESULT STDMETHODCALLTYPE CheckFeatureSupport(DXGI_FEATURE feature, void *support_data, UINT support_data_size) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIFactory6 : Stub_IDXGIFactory5<T> {
  HRESULT STDMETHODCALLTYPE EnumAdapterByGpuPreference(UINT adapter_idx, DXGI_GPU_PREFERENCE gpu_preference, REFIID iid, void **adapter) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

#ifdef __IDXGIFactory7_INTERFACE_DEFINED__
template <class T> struct Stub_IDXGIFactory7 : Stub_IDXGIFactory6<T> {
  HRESULT STDMETHODCALLTYPE RegisterAdaptersChangedEvent(HANDLE event, DWORD *cookie) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE UnregisterAdaptersChangedEvent(DWORD cookie) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};
#endif

template <class T> struct Stub_IDXGIAdapter : Stub_IDXGIObject<T> {
  HRESULT STDMETHODCALLTYPE EnumOutputs(UINT output_idx, IDXGIOutput **output) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetDesc(DXGI_ADAPTER_DESC *desc) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CheckInterfaceSupport(REFGUID guid, LARGE_INTEGER *umd_version) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIAdapter1 : Stub_IDXGIAdapter<T> {
  HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_ADAPTER_DESC1 *pDesc) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIAdapter2 : Stub_IDXGIAdapter1<T> {
  HRESULT STDMETHODCALLTYPE GetDesc2(DXGI_ADAPTER_DESC2 *pDesc) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIAdapter3 : Stub_IDXGIAdapter2<T> {
  HRESULT STDMETHODCALLTYPE RegisterHardwareContentProtectionTeardownStatusEvent(HANDLE event, DWORD *cookie) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  void STDMETHODCALLTYPE UnregisterHardwareContentProtectionTeardownStatus(DWORD cookie) override { D3D12MTL_STUB(); }
  HRESULT STDMETHODCALLTYPE QueryVideoMemoryInfo(UINT node_index, DXGI_MEMORY_SEGMENT_GROUP segment_group, DXGI_QUERY_VIDEO_MEMORY_INFO *memory_info) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetVideoMemoryReservation(UINT node_index, DXGI_MEMORY_SEGMENT_GROUP segment_group, UINT64 reservation) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE RegisterVideoMemoryBudgetChangeNotificationEvent(HANDLE event, DWORD *cookie) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  void STDMETHODCALLTYPE UnregisterVideoMemoryBudgetChangeNotification(DWORD cookie) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_IDXGIAdapter4 : Stub_IDXGIAdapter3<T> {
  HRESULT STDMETHODCALLTYPE GetDesc3(DXGI_ADAPTER_DESC3 *desc) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIDeviceSubObject : Stub_IDXGIObject<T> {
  HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **device) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGISwapChain : Stub_IDXGIDeviceSubObject<T> {
  HRESULT STDMETHODCALLTYPE Present(UINT sync_interval, UINT flags) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetBuffer(UINT buffer_idx, REFIID riid, void **surface) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetFullscreenState(WINBOOL fullscreen, IDXGIOutput *target) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetFullscreenState(WINBOOL *fullscreen, IDXGIOutput **target) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *desc) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT buffer_count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *target_mode_desc) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **output) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *stats) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *last_present_count) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGISwapChain1 : Stub_IDXGISwapChain<T> {
  HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *pDesc) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pDesc) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetHwnd(HWND *pHwnd) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID refiid, void **ppUnk) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE Present1(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS *pPresentParameters) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  WINBOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { D3D12MTL_STUB(); return {}; }
  HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput **ppRestrictToOutput) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *pColor) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *pColor) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION Rotation) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *pRotation) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGISwapChain2 : Stub_IDXGISwapChain1<T> {
  HRESULT STDMETHODCALLTYPE SetSourceSize(UINT width, UINT height) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetSourceSize(UINT *width, UINT *height) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT max_latency) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *max_latency) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { D3D12MTL_STUB(); return {}; }
  HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F *matrix) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F *matrix) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGISwapChain3 : Stub_IDXGISwapChain2<T> {
  UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { D3D12MTL_STUB(); return {}; }
  HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE colour_space, UINT *colour_space_support) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE colour_space) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT buffer_count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT *node_mask, IUnknown *const *present_queue) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGISwapChain4 : Stub_IDXGISwapChain3<T> {
  HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void *metadata) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIOutput : Stub_IDXGIObject<T> {
  HRESULT STDMETHODCALLTYPE GetDesc(DXGI_OUTPUT_DESC *desc) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetDisplayModeList(DXGI_FORMAT format, UINT flags, UINT *mode_count, DXGI_MODE_DESC *desc) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE FindClosestMatchingMode(const DXGI_MODE_DESC *mode, DXGI_MODE_DESC *closest_match, IUnknown *device) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE WaitForVBlank() override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE TakeOwnership(IUnknown *device, WINBOOL exclusive) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  void STDMETHODCALLTYPE ReleaseOwnership() override { D3D12MTL_STUB(); }
  HRESULT STDMETHODCALLTYPE GetGammaControlCapabilities(DXGI_GAMMA_CONTROL_CAPABILITIES *gamma_caps) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetGammaControl(const DXGI_GAMMA_CONTROL *gamma_control) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetGammaControl(DXGI_GAMMA_CONTROL *gamma_control) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetDisplaySurface(IDXGISurface *surface) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetDisplaySurfaceData(IDXGISurface *surface) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *stats) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIOutput1 : Stub_IDXGIOutput<T> {
  HRESULT STDMETHODCALLTYPE GetDisplayModeList1(DXGI_FORMAT enum_format, UINT flags, UINT *num_modes, DXGI_MODE_DESC1 *desc) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE FindClosestMatchingMode1(const DXGI_MODE_DESC1 *mode_to_match, DXGI_MODE_DESC1 *closest_match, IUnknown *concerned_device) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetDisplaySurfaceData1(IDXGIResource *destination) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE DuplicateOutput(IUnknown *device, IDXGIOutputDuplication **output_duplication) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIOutput2 : Stub_IDXGIOutput1<T> {
  WINBOOL STDMETHODCALLTYPE SupportsOverlays() override { D3D12MTL_STUB(); return {}; }
};

template <class T> struct Stub_IDXGIOutput3 : Stub_IDXGIOutput2<T> {
  HRESULT STDMETHODCALLTYPE CheckOverlaySupport(DXGI_FORMAT enum_format, IUnknown *concerned_device, UINT *flags) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIOutput4 : Stub_IDXGIOutput3<T> {
  HRESULT STDMETHODCALLTYPE CheckOverlayColorSpaceSupport(DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE colour_space, IUnknown *device, UINT *flags) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIOutput5 : Stub_IDXGIOutput4<T> {
  HRESULT STDMETHODCALLTYPE DuplicateOutput1(IUnknown *device, UINT flags, UINT format_count, const DXGI_FORMAT *formats, IDXGIOutputDuplication **duplication) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_IDXGIOutput6 : Stub_IDXGIOutput5<T> {
  HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_OUTPUT_DESC1 *desc) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CheckHardwareCompositionSupport(UINT *flags) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

}
