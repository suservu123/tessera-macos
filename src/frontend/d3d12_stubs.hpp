#pragma once
#include "d3d12mtl_log.hpp"
namespace d3d12mtl {
template <class T> struct Stub_ID3D12Object : T {
  HRESULT STDMETHODCALLTYPE GetPrivateData(_In_ REFGUID guid, _Inout_ UINT *pDataSize, _Out_writes_bytes_opt_( *pDataSize ) void *pData) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetPrivateData(_In_ REFGUID guid, _In_ UINT DataSize, _In_reads_bytes_opt_( DataSize ) const void *pData) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(_In_ REFGUID guid, _In_opt_ const IUnknown *pData) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetName(_In_z_ LPCWSTR Name) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Device : Stub_ID3D12Object<T> {
  UINT STDMETHODCALLTYPE GetNodeCount(void) override { D3D12MTL_STUB(); return {}; }
  HRESULT STDMETHODCALLTYPE CreateCommandQueue(_In_ const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID riid, _COM_Outptr_ void **ppCommandQueue) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCommandAllocator(_In_ D3D12_COMMAND_LIST_TYPE type, REFIID riid, _COM_Outptr_ void **ppCommandAllocator) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineState(_In_ const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, REFIID riid, _COM_Outptr_ void **ppPipelineState) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateComputePipelineState(_In_ const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc, REFIID riid, _COM_Outptr_ void **ppPipelineState) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCommandList(_In_ UINT nodeMask, _In_ D3D12_COMMAND_LIST_TYPE type, _In_ ID3D12CommandAllocator *pCommandAllocator, _In_opt_ ID3D12PipelineState *pInitialState, REFIID riid, _COM_Outptr_ void **ppCommandList) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D12_FEATURE Feature, _Inout_updates_bytes_(FeatureSupportDataSize) void *pFeatureSupportData, UINT FeatureSupportDataSize) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateDescriptorHeap(_In_ const D3D12_DESCRIPTOR_HEAP_DESC *pDescriptorHeapDesc, REFIID riid, _COM_Outptr_ void **ppvHeap) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  UINT STDMETHODCALLTYPE GetDescriptorHandleIncrementSize(_In_ D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType) override { D3D12MTL_STUB(); return {}; }
  HRESULT STDMETHODCALLTYPE CreateRootSignature(_In_ UINT nodeMask, _In_reads_(blobLengthInBytes) const void *pBlobWithRootSignature, _In_ SIZE_T blobLengthInBytes, REFIID riid, _COM_Outptr_ void **ppvRootSignature) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  void STDMETHODCALLTYPE CreateConstantBufferView(_In_opt_ const D3D12_CONSTANT_BUFFER_VIEW_DESC *pDesc, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE CreateShaderResourceView(_In_opt_ ID3D12Resource *pResource, _In_opt_ const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE CreateUnorderedAccessView(_In_opt_ ID3D12Resource *pResource, _In_opt_ ID3D12Resource *pCounterResource, _In_opt_ const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE CreateRenderTargetView(_In_opt_ ID3D12Resource *pResource, _In_opt_ const D3D12_RENDER_TARGET_VIEW_DESC *pDesc, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE CreateDepthStencilView(_In_opt_ ID3D12Resource *pResource, _In_opt_ const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE CreateSampler(_In_ const D3D12_SAMPLER_DESC *pDesc, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE CopyDescriptors(_In_ UINT NumDestDescriptorRanges, _In_reads_(NumDestDescriptorRanges) const D3D12_CPU_DESCRIPTOR_HANDLE *pDestDescriptorRangeStarts, _In_reads_opt_(NumDestDescriptorRanges) const UINT *pDestDescriptorRangeSizes, _In_ UINT NumSrcDescriptorRanges, _In_reads_(NumSrcDescriptorRanges) const D3D12_CPU_DESCRIPTOR_HANDLE *pSrcDescriptorRangeStarts, _In_reads_opt_(NumSrcDescriptorRanges) const UINT *pSrcDescriptorRangeSizes, _In_ D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE CopyDescriptorsSimple(_In_ UINT NumDescriptors, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptorRangeStart, _In_ D3D12_CPU_DESCRIPTOR_HANDLE SrcDescriptorRangeStart, _In_ D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType) override { D3D12MTL_STUB(); }
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo(_In_ UINT visibleMask, _In_ UINT numResourceDescs, _In_reads_(numResourceDescs) const D3D12_RESOURCE_DESC *pResourceDescs) override { D3D12MTL_STUB(); return {}; }
#else
  D3D12_RESOURCE_ALLOCATION_INFO * STDMETHODCALLTYPE GetResourceAllocationInfo(D3D12_RESOURCE_ALLOCATION_INFO * RetVal, _In_ UINT visibleMask, _In_ UINT numResourceDescs, _In_reads_(numResourceDescs) const D3D12_RESOURCE_DESC *pResourceDescs) override { D3D12MTL_STUB(); *RetVal = {}; return RetVal; }
#endif
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_HEAP_PROPERTIES STDMETHODCALLTYPE GetCustomHeapProperties(_In_ UINT nodeMask, D3D12_HEAP_TYPE heapType) override { D3D12MTL_STUB(); return {}; }
#else
  D3D12_HEAP_PROPERTIES * STDMETHODCALLTYPE GetCustomHeapProperties(D3D12_HEAP_PROPERTIES * RetVal, _In_ UINT nodeMask, D3D12_HEAP_TYPE heapType) override { D3D12MTL_STUB(); *RetVal = {}; return RetVal; }
#endif
  HRESULT STDMETHODCALLTYPE CreateCommittedResource(_In_ const D3D12_HEAP_PROPERTIES *pHeapProperties, D3D12_HEAP_FLAGS HeapFlags, _In_ const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialResourceState, _In_opt_ const D3D12_CLEAR_VALUE *pOptimizedClearValue, REFIID riidResource, _COM_Outptr_opt_ void **ppvResource) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateHeap(_In_ const D3D12_HEAP_DESC *pDesc, REFIID riid, _COM_Outptr_opt_ void **ppvHeap) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreatePlacedResource(_In_ ID3D12Heap *pHeap, UINT64 HeapOffset, _In_ const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, _In_opt_ const D3D12_CLEAR_VALUE *pOptimizedClearValue, REFIID riid, _COM_Outptr_opt_ void **ppvResource) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateReservedResource(_In_ const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, _In_opt_ const D3D12_CLEAR_VALUE *pOptimizedClearValue, REFIID riid, _COM_Outptr_opt_ void **ppvResource) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateSharedHandle(_In_ ID3D12DeviceChild *pObject, _In_opt_ const SECURITY_ATTRIBUTES *pAttributes, DWORD Access, _In_opt_ LPCWSTR Name, _Out_ HANDLE *pHandle) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE OpenSharedHandle(_In_ HANDLE NTHandle, REFIID riid, _COM_Outptr_opt_ void **ppvObj) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE OpenSharedHandleByName(_In_ LPCWSTR Name, DWORD Access,   _Out_ HANDLE *pNTHandle) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE MakeResident(UINT NumObjects, _In_reads_(NumObjects) ID3D12Pageable *const *ppObjects) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE Evict(UINT NumObjects, _In_reads_(NumObjects) ID3D12Pageable *const *ppObjects) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateFence(UINT64 InitialValue, D3D12_FENCE_FLAGS Flags, REFIID riid, _COM_Outptr_ void **ppFence) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason(void) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  void STDMETHODCALLTYPE GetCopyableFootprints(_In_ const D3D12_RESOURCE_DESC *pResourceDesc, _In_range_(0,D3D12_REQ_SUBRESOURCES) UINT FirstSubresource, _In_range_(0,D3D12_REQ_SUBRESOURCES-FirstSubresource) UINT NumSubresources, UINT64 BaseOffset, _Out_writes_opt_(NumSubresources) D3D12_PLACED_SUBRESOURCE_FOOTPRINT *pLayouts, _Out_writes_opt_(NumSubresources) UINT *pNumRows, _Out_writes_opt_(NumSubresources) UINT64 *pRowSizeInBytes, _Out_opt_ UINT64 *pTotalBytes) override { D3D12MTL_STUB(); }
  HRESULT STDMETHODCALLTYPE CreateQueryHeap(_In_ const D3D12_QUERY_HEAP_DESC *pDesc, REFIID riid, _COM_Outptr_opt_ void **ppvHeap) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetStablePowerState(BOOL Enable) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCommandSignature(_In_ const D3D12_COMMAND_SIGNATURE_DESC *pDesc, _In_opt_ ID3D12RootSignature *pRootSignature, REFIID riid, _COM_Outptr_opt_ void **ppvCommandSignature) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  void STDMETHODCALLTYPE GetResourceTiling(_In_ ID3D12Resource *pTiledResource, _Out_opt_ UINT *pNumTilesForEntireResource, _Out_opt_ D3D12_PACKED_MIP_INFO *pPackedMipDesc, _Out_opt_ D3D12_TILE_SHAPE *pStandardTileShapeForNonPackedMips, _Inout_opt_ UINT *pNumSubresourceTilings, _In_ UINT FirstSubresourceTilingToGet, _Out_writes_(*pNumSubresourceTilings) D3D12_SUBRESOURCE_TILING *pSubresourceTilingsForNonPackedMips) override { D3D12MTL_STUB(); }
#if defined(_MSC_VER) || !defined(_WIN32)
  LUID STDMETHODCALLTYPE GetAdapterLuid(void) override { D3D12MTL_STUB(); return {}; }
#else
  LUID * STDMETHODCALLTYPE GetAdapterLuid(LUID * RetVal) override { D3D12MTL_STUB(); *RetVal = {}; return RetVal; }
#endif
};

template <class T> struct Stub_ID3D12Device1 : Stub_ID3D12Device<T> {
  HRESULT STDMETHODCALLTYPE CreatePipelineLibrary(_In_reads_(BlobLength) const void *pLibraryBlob, SIZE_T BlobLength, REFIID riid, _COM_Outptr_ void **ppPipelineLibrary) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetEventOnMultipleFenceCompletion(_In_reads_(NumFences) ID3D12Fence *const *ppFences, _In_reads_(NumFences) const UINT64 *pFenceValues, UINT NumFences, D3D12_MULTIPLE_FENCE_WAIT_FLAGS Flags, HANDLE hEvent) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetResidencyPriority(UINT NumObjects, _In_reads_(NumObjects) ID3D12Pageable *const *ppObjects, _In_reads_(NumObjects) const D3D12_RESIDENCY_PRIORITY *pPriorities) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Device2 : Stub_ID3D12Device1<T> {
  HRESULT STDMETHODCALLTYPE CreatePipelineState(const D3D12_PIPELINE_STATE_STREAM_DESC *pDesc, REFIID riid, _COM_Outptr_ void **ppPipelineState) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Device3 : Stub_ID3D12Device2<T> {
  HRESULT STDMETHODCALLTYPE OpenExistingHeapFromAddress(_In_ const void *pAddress, REFIID riid, _COM_Outptr_ void **ppvHeap) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE OpenExistingHeapFromFileMapping(_In_ HANDLE hFileMapping, REFIID riid, _COM_Outptr_ void **ppvHeap) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE EnqueueMakeResident(D3D12_RESIDENCY_FLAGS Flags, UINT NumObjects, _In_reads_(NumObjects) ID3D12Pageable *const *ppObjects, _In_ ID3D12Fence *pFenceToSignal, UINT64 FenceValueToSignal) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Device4 : Stub_ID3D12Device3<T> {
  HRESULT STDMETHODCALLTYPE CreateCommandList1(_In_ UINT nodeMask, _In_ D3D12_COMMAND_LIST_TYPE type, _In_ D3D12_COMMAND_LIST_FLAGS flags, REFIID riid, _COM_Outptr_ void **ppCommandList) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateProtectedResourceSession(_In_ const D3D12_PROTECTED_RESOURCE_SESSION_DESC *pDesc, _In_ REFIID riid, _COM_Outptr_ void **ppSession) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCommittedResource1(_In_ const D3D12_HEAP_PROPERTIES *pHeapProperties, D3D12_HEAP_FLAGS HeapFlags, _In_ const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialResourceState, _In_opt_ const D3D12_CLEAR_VALUE *pOptimizedClearValue, _In_opt_ ID3D12ProtectedResourceSession *pProtectedSession, REFIID riidResource, _COM_Outptr_opt_ void **ppvResource) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateHeap1(_In_ const D3D12_HEAP_DESC *pDesc, _In_opt_ ID3D12ProtectedResourceSession *pProtectedSession, REFIID riid, _COM_Outptr_opt_ void **ppvHeap) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateReservedResource1(_In_ const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, _In_opt_ const D3D12_CLEAR_VALUE *pOptimizedClearValue, _In_opt_ ID3D12ProtectedResourceSession *pProtectedSession, REFIID riid, _COM_Outptr_opt_ void **ppvResource) override { D3D12MTL_STUB(); return E_NOTIMPL; }
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo1(UINT visibleMask, UINT numResourceDescs, _In_reads_(numResourceDescs) const D3D12_RESOURCE_DESC *pResourceDescs, _Out_writes_opt_(numResourceDescs) D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1) override { D3D12MTL_STUB(); return {}; }
#else
  D3D12_RESOURCE_ALLOCATION_INFO * STDMETHODCALLTYPE GetResourceAllocationInfo1(D3D12_RESOURCE_ALLOCATION_INFO * RetVal, UINT visibleMask, UINT numResourceDescs, _In_reads_(numResourceDescs) const D3D12_RESOURCE_DESC *pResourceDescs, _Out_writes_opt_(numResourceDescs) D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1) override { D3D12MTL_STUB(); *RetVal = {}; return RetVal; }
#endif
};

template <class T> struct Stub_ID3D12Device5 : Stub_ID3D12Device4<T> {
  HRESULT STDMETHODCALLTYPE CreateLifetimeTracker(_In_ ID3D12LifetimeOwner *pOwner, REFIID riid, _COM_Outptr_ void **ppvTracker) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  void STDMETHODCALLTYPE RemoveDevice(void) override { D3D12MTL_STUB(); }
  HRESULT STDMETHODCALLTYPE EnumerateMetaCommands(_Inout_ UINT *pNumMetaCommands, _Out_writes_opt_(*pNumMetaCommands) D3D12_META_COMMAND_DESC *pDescs) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE EnumerateMetaCommandParameters(_In_ REFGUID CommandId, _In_ D3D12_META_COMMAND_PARAMETER_STAGE Stage, _Out_opt_ UINT *pTotalStructureSizeInBytes, _Inout_ UINT *pParameterCount, _Out_writes_opt_(*pParameterCount) D3D12_META_COMMAND_PARAMETER_DESC *pParameterDescs) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateMetaCommand(_In_ REFGUID CommandId, _In_ UINT NodeMask, _In_reads_bytes_opt_(CreationParametersDataSizeInBytes) const void *pCreationParametersData, _In_ SIZE_T CreationParametersDataSizeInBytes, REFIID riid, _COM_Outptr_ void **ppMetaCommand) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateStateObject(const D3D12_STATE_OBJECT_DESC *pDesc, REFIID riid, _COM_Outptr_ void **ppStateObject) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  void STDMETHODCALLTYPE GetRaytracingAccelerationStructurePrebuildInfo(_In_ const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *pDesc, _Out_ D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO *pInfo) override { D3D12MTL_STUB(); }
  D3D12_DRIVER_MATCHING_IDENTIFIER_STATUS STDMETHODCALLTYPE CheckDriverMatchingIdentifier(_In_ D3D12_SERIALIZED_DATA_TYPE SerializedDataType, _In_ const D3D12_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER *pIdentifierToCheck) override { D3D12MTL_STUB(); return {}; }
};

template <class T> struct Stub_ID3D12Device6 : Stub_ID3D12Device5<T> {
  HRESULT STDMETHODCALLTYPE SetBackgroundProcessingMode(D3D12_BACKGROUND_PROCESSING_MODE Mode, D3D12_MEASUREMENTS_ACTION MeasurementsAction, _In_opt_ HANDLE hEventToSignalUponCompletion, _Out_opt_ BOOL *pbFurtherMeasurementsDesired) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Device7 : Stub_ID3D12Device6<T> {
  HRESULT STDMETHODCALLTYPE AddToStateObject(const D3D12_STATE_OBJECT_DESC *pAddition, ID3D12StateObject *pStateObjectToGrowFrom, REFIID riid, _COM_Outptr_ void **ppNewStateObject) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateProtectedResourceSession1(_In_ const D3D12_PROTECTED_RESOURCE_SESSION_DESC1 *pDesc, _In_ REFIID riid, _COM_Outptr_ void **ppSession) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Device8 : Stub_ID3D12Device7<T> {
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo2(UINT visibleMask, UINT numResourceDescs, _In_reads_(numResourceDescs) const D3D12_RESOURCE_DESC1 *pResourceDescs, _Out_writes_opt_(numResourceDescs) D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1) override { D3D12MTL_STUB(); return {}; }
#else
  D3D12_RESOURCE_ALLOCATION_INFO * STDMETHODCALLTYPE GetResourceAllocationInfo2(D3D12_RESOURCE_ALLOCATION_INFO * RetVal, UINT visibleMask, UINT numResourceDescs, _In_reads_(numResourceDescs) const D3D12_RESOURCE_DESC1 *pResourceDescs, _Out_writes_opt_(numResourceDescs) D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1) override { D3D12MTL_STUB(); *RetVal = {}; return RetVal; }
#endif
  HRESULT STDMETHODCALLTYPE CreateCommittedResource2(_In_ const D3D12_HEAP_PROPERTIES *pHeapProperties, D3D12_HEAP_FLAGS HeapFlags, _In_ const D3D12_RESOURCE_DESC1 *pDesc, D3D12_RESOURCE_STATES InitialResourceState, _In_opt_ const D3D12_CLEAR_VALUE *pOptimizedClearValue, _In_opt_ ID3D12ProtectedResourceSession *pProtectedSession, REFIID riidResource, _COM_Outptr_opt_ void **ppvResource) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreatePlacedResource1(_In_ ID3D12Heap *pHeap, UINT64 HeapOffset, _In_ const D3D12_RESOURCE_DESC1 *pDesc, D3D12_RESOURCE_STATES InitialState, _In_opt_ const D3D12_CLEAR_VALUE *pOptimizedClearValue, REFIID riid, _COM_Outptr_opt_ void **ppvResource) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  void STDMETHODCALLTYPE CreateSamplerFeedbackUnorderedAccessView(_In_opt_ ID3D12Resource *pTargetedResource, _In_opt_ ID3D12Resource *pFeedbackResource, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE GetCopyableFootprints1(_In_ const D3D12_RESOURCE_DESC1 *pResourceDesc, _In_range_(0,D3D12_REQ_SUBRESOURCES) UINT FirstSubresource, _In_range_(0,D3D12_REQ_SUBRESOURCES-FirstSubresource) UINT NumSubresources, UINT64 BaseOffset, _Out_writes_opt_(NumSubresources) D3D12_PLACED_SUBRESOURCE_FOOTPRINT *pLayouts, _Out_writes_opt_(NumSubresources) UINT *pNumRows, _Out_writes_opt_(NumSubresources) UINT64 *pRowSizeInBytes, _Out_opt_ UINT64 *pTotalBytes) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_ID3D12Device9 : Stub_ID3D12Device8<T> {
  HRESULT STDMETHODCALLTYPE CreateShaderCacheSession(_In_ const D3D12_SHADER_CACHE_SESSION_DESC *pDesc, REFIID riid, _COM_Outptr_opt_ void **ppvSession) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE ShaderCacheControl(D3D12_SHADER_CACHE_KIND_FLAGS Kinds, D3D12_SHADER_CACHE_CONTROL_FLAGS Control) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCommandQueue1(_In_ const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID CreatorID, REFIID riid, _COM_Outptr_ void **ppCommandQueue) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Device10 : Stub_ID3D12Device9<T> {
  HRESULT STDMETHODCALLTYPE CreateCommittedResource3(_In_ const D3D12_HEAP_PROPERTIES *pHeapProperties, D3D12_HEAP_FLAGS HeapFlags, _In_ const D3D12_RESOURCE_DESC1 *pDesc, D3D12_BARRIER_LAYOUT InitialLayout, _In_opt_ const D3D12_CLEAR_VALUE *pOptimizedClearValue, _In_opt_ ID3D12ProtectedResourceSession *pProtectedSession, UINT32 NumCastableFormats, _In_opt_count_(NumCastableFormats) const DXGI_FORMAT *pCastableFormats, REFIID riidResource, _COM_Outptr_opt_ void **ppvResource) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreatePlacedResource2(_In_ ID3D12Heap *pHeap, UINT64 HeapOffset, _In_ const D3D12_RESOURCE_DESC1 *pDesc, D3D12_BARRIER_LAYOUT InitialLayout, _In_opt_ const D3D12_CLEAR_VALUE *pOptimizedClearValue, UINT32 NumCastableFormats, _In_opt_count_(NumCastableFormats) const DXGI_FORMAT *pCastableFormats, REFIID riid, _COM_Outptr_opt_ void **ppvResource) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateReservedResource2(_In_ const D3D12_RESOURCE_DESC *pDesc, D3D12_BARRIER_LAYOUT InitialLayout, _In_opt_ const D3D12_CLEAR_VALUE *pOptimizedClearValue, _In_opt_ ID3D12ProtectedResourceSession *pProtectedSession, UINT32 NumCastableFormats, _In_opt_count_(NumCastableFormats) const DXGI_FORMAT *pCastableFormats, REFIID riid, _COM_Outptr_opt_ void **ppvResource) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Device11 : Stub_ID3D12Device10<T> {
  void STDMETHODCALLTYPE CreateSampler2(_In_ const D3D12_SAMPLER_DESC2 *pDesc, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_ID3D12Device12 : Stub_ID3D12Device11<T> {
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo3(UINT visibleMask, UINT numResourceDescs, _In_reads_(numResourceDescs) const D3D12_RESOURCE_DESC1 *pResourceDescs, _In_opt_count_(numResourceDescs) const UINT32 *pNumCastableFormats, _In_opt_count_(numResourceDescs) const DXGI_FORMAT *const *ppCastableFormats, _Out_writes_opt_(numResourceDescs) D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1) override { D3D12MTL_STUB(); return {}; }
#else
  D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE GetResourceAllocationInfo3(D3D12_RESOURCE_ALLOCATION_INFO *RetVal, UINT visibleMask, UINT numResourceDescs, _In_reads_(numResourceDescs) const D3D12_RESOURCE_DESC1 *pResourceDescs, _In_opt_count_(numResourceDescs) const UINT32 *pNumCastableFormats, _In_opt_count_(numResourceDescs) const DXGI_FORMAT *const *ppCastableFormats, _Out_writes_opt_(numResourceDescs) D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1) override { D3D12MTL_STUB(); *RetVal = {}; return RetVal; }
#endif
};

template <class T> struct Stub_ID3D12Device13 : Stub_ID3D12Device12<T> {
  HRESULT STDMETHODCALLTYPE OpenExistingHeapFromAddress1(_In_ const void *pAddress, SIZE_T size, REFIID riid, _COM_Outptr_ void **ppvHeap) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Device14 : Stub_ID3D12Device13<T> {
  HRESULT STDMETHODCALLTYPE CreateRootSignatureFromSubobjectInLibrary(_In_ UINT nodeMask, _In_reads_(blobLengthInBytes) const void *pLibraryBlob, _In_ SIZE_T blobLengthInBytes, _In_opt_ LPCWSTR subobjectName, REFIID riid, _COM_Outptr_ void **ppvRootSignature) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Device15 : Stub_ID3D12Device14<T> {
  HRESULT STDMETHODCALLTYPE RegisterTrimNotificationCallback(_Inout_ D3D12_REGISTER_TRIM_NOTIFICATION *pData) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE UnregisterTrimNotificationCallback(DWORD CallbackCookie) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE TryCreateShaderResourceView(_In_opt_ ID3D12Resource *pResource, _In_opt_ const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE TryCreateUnorderedAccessView(_In_opt_ ID3D12Resource *pResource, _In_opt_ ID3D12Resource *pCounterResource, _In_opt_ const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE TryCreateConstantBufferView(_In_opt_ const D3D12_CONSTANT_BUFFER_VIEW_DESC *pDesc, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE TryCreateSampler2(_In_ const D3D12_SAMPLER_DESC2 *pDesc, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE TryCreateRenderTargetView(_In_opt_ ID3D12Resource *pResource, _In_opt_ const D3D12_RENDER_TARGET_VIEW_DESC *pDesc, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE TryCreateDepthStencilView(_In_opt_ ID3D12Resource *pResource, _In_opt_ const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE TryCreateSamplerFeedbackUnorderedAccessView(_In_opt_ ID3D12Resource *pTargetedResource, _In_opt_ ID3D12Resource *pFeedbackResource, _In_ D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateQueryHeap1(_In_ const D3D12_QUERY_HEAP_DESC *pDesc, _In_ D3D12_QUERY_HEAP_FLAGS Flags, _In_ REFIID riid, _COM_Outptr_ void **ppvHeap) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE ResolveQueryData(_In_ ID3D12QueryHeap *pQueryHeap, _In_ D3D12_QUERY_TYPE Type, _In_ UINT StartIndex, _In_ UINT NumQueries, _Inout_ void *pResolvedQueryData) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12DeviceChild : Stub_ID3D12Object<T> {
  HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, _COM_Outptr_opt_ void **ppvDevice) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Pageable : Stub_ID3D12DeviceChild<T> {
};

template <class T> struct Stub_ID3D12CommandQueue : Stub_ID3D12Pageable<T> {
  void STDMETHODCALLTYPE UpdateTileMappings(_In_ ID3D12Resource *pResource, UINT NumResourceRegions, _In_reads_opt_(NumResourceRegions) const D3D12_TILED_RESOURCE_COORDINATE *pResourceRegionStartCoordinates, _In_reads_opt_(NumResourceRegions) const D3D12_TILE_REGION_SIZE *pResourceRegionSizes, _In_opt_ ID3D12Heap *pHeap, UINT NumRanges, _In_reads_opt_(NumRanges) const D3D12_TILE_RANGE_FLAGS *pRangeFlags, _In_reads_opt_(NumRanges) const UINT *pHeapRangeStartOffsets, _In_reads_opt_(NumRanges) const UINT *pRangeTileCounts, D3D12_TILE_MAPPING_FLAGS Flags) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE CopyTileMappings(_In_ ID3D12Resource *pDstResource, _In_ const D3D12_TILED_RESOURCE_COORDINATE *pDstRegionStartCoordinate, _In_ ID3D12Resource *pSrcResource, _In_ const D3D12_TILED_RESOURCE_COORDINATE *pSrcRegionStartCoordinate, _In_ const D3D12_TILE_REGION_SIZE *pRegionSize, D3D12_TILE_MAPPING_FLAGS Flags) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE ExecuteCommandLists(_In_ UINT NumCommandLists, _In_reads_(NumCommandLists) ID3D12CommandList *const *ppCommandLists) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetMarker(UINT Metadata, _In_reads_bytes_opt_(Size) const void *pData, UINT Size) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE BeginEvent(UINT Metadata, _In_reads_bytes_opt_(Size) const void *pData, UINT Size) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE EndEvent(void) override { D3D12MTL_STUB(); }
  HRESULT STDMETHODCALLTYPE Signal(ID3D12Fence *pFence, UINT64 Value) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE Wait(ID3D12Fence *pFence, UINT64 Value) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetTimestampFrequency(_Out_ UINT64 *pFrequency) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetClockCalibration(_Out_ UINT64 *pGpuTimestamp, _Out_ UINT64 *pCpuTimestamp) override { D3D12MTL_STUB(); return E_NOTIMPL; }
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_COMMAND_QUEUE_DESC STDMETHODCALLTYPE GetDesc(void) override { D3D12MTL_STUB(); return {}; }
#else
  D3D12_COMMAND_QUEUE_DESC * STDMETHODCALLTYPE GetDesc(D3D12_COMMAND_QUEUE_DESC * RetVal) override { D3D12MTL_STUB(); *RetVal = {}; return RetVal; }
#endif
};

template <class T> struct Stub_ID3D12CommandAllocator : Stub_ID3D12Pageable<T> {
  HRESULT STDMETHODCALLTYPE Reset(void) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12CommandList : Stub_ID3D12DeviceChild<T> {
  D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE GetType(void) override { D3D12MTL_STUB(); return {}; }
};

template <class T> struct Stub_ID3D12GraphicsCommandList : Stub_ID3D12CommandList<T> {
  HRESULT STDMETHODCALLTYPE Close(void) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE Reset(_In_ ID3D12CommandAllocator *pAllocator, _In_opt_ ID3D12PipelineState *pInitialState) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  void STDMETHODCALLTYPE ClearState(_In_opt_ ID3D12PipelineState *pPipelineState) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE DrawInstanced(_In_ UINT VertexCountPerInstance, _In_ UINT InstanceCount, _In_ UINT StartVertexLocation, _In_ UINT StartInstanceLocation) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE DrawIndexedInstanced(_In_ UINT IndexCountPerInstance, _In_ UINT InstanceCount, _In_ UINT StartIndexLocation, _In_ INT BaseVertexLocation, _In_ UINT StartInstanceLocation) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE Dispatch(_In_ UINT ThreadGroupCountX, _In_ UINT ThreadGroupCountY, _In_ UINT ThreadGroupCountZ) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE CopyBufferRegion(_In_ ID3D12Resource *pDstBuffer, UINT64 DstOffset, _In_ ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT64 NumBytes) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE CopyTextureRegion(_In_ const D3D12_TEXTURE_COPY_LOCATION *pDst, UINT DstX, UINT DstY, UINT DstZ, _In_ const D3D12_TEXTURE_COPY_LOCATION *pSrc, _In_opt_ const D3D12_BOX *pSrcBox) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE CopyResource(_In_ ID3D12Resource *pDstResource, _In_ ID3D12Resource *pSrcResource) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE CopyTiles(_In_ ID3D12Resource *pTiledResource, _In_ const D3D12_TILED_RESOURCE_COORDINATE *pTileRegionStartCoordinate, _In_ const D3D12_TILE_REGION_SIZE *pTileRegionSize, _In_ ID3D12Resource *pBuffer, UINT64 BufferStartOffsetInBytes, D3D12_TILE_COPY_FLAGS Flags) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE ResolveSubresource(_In_ ID3D12Resource *pDstResource, _In_ UINT DstSubresource, _In_ ID3D12Resource *pSrcResource, _In_ UINT SrcSubresource, _In_ DXGI_FORMAT Format) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE IASetPrimitiveTopology(_In_ D3D12_PRIMITIVE_TOPOLOGY PrimitiveTopology) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE RSSetViewports(_In_range_(0, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) UINT NumViewports, _In_reads_( NumViewports) const D3D12_VIEWPORT *pViewports) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE RSSetScissorRects(_In_range_(0, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) UINT NumRects, _In_reads_( NumRects) const D3D12_RECT *pRects) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE OMSetBlendFactor(_In_reads_opt_(4) const FLOAT BlendFactor[ 4 ]) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE OMSetStencilRef(_In_ UINT StencilRef) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetPipelineState(_In_ ID3D12PipelineState *pPipelineState) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE ResourceBarrier(_In_ UINT NumBarriers, _In_reads_(NumBarriers) const D3D12_RESOURCE_BARRIER *pBarriers) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE ExecuteBundle(_In_ ID3D12GraphicsCommandList *pCommandList) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetDescriptorHeaps(_In_ UINT NumDescriptorHeaps, _In_reads_(NumDescriptorHeaps) ID3D12DescriptorHeap *const *ppDescriptorHeaps) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetComputeRootSignature(_In_opt_ ID3D12RootSignature *pRootSignature) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetGraphicsRootSignature(_In_opt_ ID3D12RootSignature *pRootSignature) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetComputeRootDescriptorTable(_In_ UINT RootParameterIndex, _In_ D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetGraphicsRootDescriptorTable(_In_ UINT RootParameterIndex, _In_ D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetComputeRoot32BitConstant(_In_ UINT RootParameterIndex, _In_ UINT SrcData, _In_ UINT DestOffsetIn32BitValues) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetGraphicsRoot32BitConstant(_In_ UINT RootParameterIndex, _In_ UINT SrcData, _In_ UINT DestOffsetIn32BitValues) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetComputeRoot32BitConstants(_In_ UINT RootParameterIndex, _In_ UINT Num32BitValuesToSet, _In_reads_(Num32BitValuesToSet*sizeof(UINT)) const void *pSrcData, _In_ UINT DestOffsetIn32BitValues) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetGraphicsRoot32BitConstants(_In_ UINT RootParameterIndex, _In_ UINT Num32BitValuesToSet, _In_reads_(Num32BitValuesToSet*sizeof(UINT)) const void *pSrcData, _In_ UINT DestOffsetIn32BitValues) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetComputeRootConstantBufferView(_In_ UINT RootParameterIndex, _In_ D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetGraphicsRootConstantBufferView(_In_ UINT RootParameterIndex, _In_ D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetComputeRootShaderResourceView(_In_ UINT RootParameterIndex, _In_ D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetGraphicsRootShaderResourceView(_In_ UINT RootParameterIndex, _In_ D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetComputeRootUnorderedAccessView(_In_ UINT RootParameterIndex, _In_ D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetGraphicsRootUnorderedAccessView(_In_ UINT RootParameterIndex, _In_ D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE IASetIndexBuffer(_In_opt_ const D3D12_INDEX_BUFFER_VIEW *pView) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE IASetVertexBuffers(_In_ UINT StartSlot, _In_ UINT NumViews, _In_reads_opt_(NumViews) const D3D12_VERTEX_BUFFER_VIEW *pViews) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SOSetTargets(_In_ UINT StartSlot, _In_ UINT NumViews, _In_reads_opt_(NumViews) const D3D12_STREAM_OUTPUT_BUFFER_VIEW *pViews) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE OMSetRenderTargets(_In_ UINT NumRenderTargetDescriptors, _In_opt_ const D3D12_CPU_DESCRIPTOR_HANDLE *pRenderTargetDescriptors, _In_ BOOL RTsSingleHandleToDescriptorRange, _In_opt_ const D3D12_CPU_DESCRIPTOR_HANDLE *pDepthStencilDescriptor) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE ClearDepthStencilView(_In_ D3D12_CPU_DESCRIPTOR_HANDLE DepthStencilView, _In_ D3D12_CLEAR_FLAGS ClearFlags, _In_ FLOAT Depth, _In_ UINT8 Stencil, _In_ UINT NumRects, _In_reads_(NumRects) const D3D12_RECT *pRects) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE ClearRenderTargetView(_In_ D3D12_CPU_DESCRIPTOR_HANDLE RenderTargetView, _In_ const FLOAT ColorRGBA[ 4 ], _In_ UINT NumRects, _In_reads_(NumRects) const D3D12_RECT *pRects) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(_In_ D3D12_GPU_DESCRIPTOR_HANDLE ViewGPUHandleInCurrentHeap, _In_ D3D12_CPU_DESCRIPTOR_HANDLE ViewCPUHandle, _In_ ID3D12Resource *pResource, _In_ const UINT Values[ 4 ], _In_ UINT NumRects, _In_reads_(NumRects) const D3D12_RECT *pRects) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(_In_ D3D12_GPU_DESCRIPTOR_HANDLE ViewGPUHandleInCurrentHeap, _In_ D3D12_CPU_DESCRIPTOR_HANDLE ViewCPUHandle, _In_ ID3D12Resource *pResource, _In_ const FLOAT Values[ 4 ], _In_ UINT NumRects, _In_reads_(NumRects) const D3D12_RECT *pRects) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE DiscardResource(_In_ ID3D12Resource *pResource, _In_opt_ const D3D12_DISCARD_REGION *pRegion) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE BeginQuery(_In_ ID3D12QueryHeap *pQueryHeap, _In_ D3D12_QUERY_TYPE Type, _In_ UINT Index) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE EndQuery(_In_ ID3D12QueryHeap *pQueryHeap, _In_ D3D12_QUERY_TYPE Type, _In_ UINT Index) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE ResolveQueryData(_In_ ID3D12QueryHeap *pQueryHeap, _In_ D3D12_QUERY_TYPE Type, _In_ UINT StartIndex, _In_ UINT NumQueries, _In_ ID3D12Resource *pDestinationBuffer, _In_ UINT64 AlignedDestinationBufferOffset) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetPredication(_In_opt_ ID3D12Resource *pBuffer, _In_ UINT64 AlignedBufferOffset, _In_ D3D12_PREDICATION_OP Operation) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetMarker(UINT Metadata, _In_reads_bytes_opt_(Size) const void *pData, UINT Size) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE BeginEvent(UINT Metadata, _In_reads_bytes_opt_(Size) const void *pData, UINT Size) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE EndEvent(void) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE ExecuteIndirect(_In_ ID3D12CommandSignature *pCommandSignature, _In_ UINT MaxCommandCount, _In_ ID3D12Resource *pArgumentBuffer, _In_ UINT64 ArgumentBufferOffset, _In_opt_ ID3D12Resource *pCountBuffer, _In_ UINT64 CountBufferOffset) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_ID3D12GraphicsCommandList1 : Stub_ID3D12GraphicsCommandList<T> {
  void STDMETHODCALLTYPE AtomicCopyBufferUINT(_In_ ID3D12Resource *pDstBuffer, UINT64 DstOffset, _In_ ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT Dependencies, _In_reads_(Dependencies) ID3D12Resource *const *ppDependentResources, _In_reads_(Dependencies) const D3D12_SUBRESOURCE_RANGE_UINT64 *pDependentSubresourceRanges) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE AtomicCopyBufferUINT64(_In_ ID3D12Resource *pDstBuffer, UINT64 DstOffset, _In_ ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT Dependencies, _In_reads_(Dependencies) ID3D12Resource *const *ppDependentResources, _In_reads_(Dependencies) const D3D12_SUBRESOURCE_RANGE_UINT64 *pDependentSubresourceRanges) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE OMSetDepthBounds(_In_ FLOAT Min, _In_ FLOAT Max) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetSamplePositions(_In_ UINT NumSamplesPerPixel, _In_ UINT NumPixels, _In_reads_(NumSamplesPerPixel*NumPixels) D3D12_SAMPLE_POSITION *pSamplePositions) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE ResolveSubresourceRegion(_In_ ID3D12Resource *pDstResource, _In_ UINT DstSubresource, _In_ UINT DstX, _In_ UINT DstY, _In_ ID3D12Resource *pSrcResource, _In_ UINT SrcSubresource, _In_opt_ D3D12_RECT *pSrcRect, _In_ DXGI_FORMAT Format, _In_ D3D12_RESOLVE_MODE ResolveMode) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetViewInstanceMask(_In_ UINT Mask) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_ID3D12GraphicsCommandList2 : Stub_ID3D12GraphicsCommandList1<T> {
  void STDMETHODCALLTYPE WriteBufferImmediate(UINT Count, _In_reads_(Count) const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *pParams, _In_reads_opt_(Count) const D3D12_WRITEBUFFERIMMEDIATE_MODE *pModes) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_ID3D12GraphicsCommandList3 : Stub_ID3D12GraphicsCommandList2<T> {
  void STDMETHODCALLTYPE SetProtectedResourceSession(_In_opt_ ID3D12ProtectedResourceSession *pProtectedResourceSession) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_ID3D12GraphicsCommandList4 : Stub_ID3D12GraphicsCommandList3<T> {
  void STDMETHODCALLTYPE BeginRenderPass(_In_ UINT NumRenderTargets, _In_reads_opt_(NumRenderTargets) const D3D12_RENDER_PASS_RENDER_TARGET_DESC *pRenderTargets, _In_opt_ const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *pDepthStencil, D3D12_RENDER_PASS_FLAGS Flags) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE EndRenderPass(void) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE InitializeMetaCommand(_In_ ID3D12MetaCommand *pMetaCommand, _In_reads_bytes_opt_(InitializationParametersDataSizeInBytes) const void *pInitializationParametersData, _In_ SIZE_T InitializationParametersDataSizeInBytes) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE ExecuteMetaCommand(_In_ ID3D12MetaCommand *pMetaCommand, _In_reads_bytes_opt_(ExecutionParametersDataSizeInBytes) const void *pExecutionParametersData, _In_ SIZE_T ExecutionParametersDataSizeInBytes) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE BuildRaytracingAccelerationStructure(_In_ const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *pDesc, _In_ UINT NumPostbuildInfoDescs, _In_reads_opt_(NumPostbuildInfoDescs) const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *pPostbuildInfoDescs) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE EmitRaytracingAccelerationStructurePostbuildInfo(_In_ const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *pDesc, _In_ UINT NumSourceAccelerationStructures, _In_reads_( NumSourceAccelerationStructures ) const D3D12_GPU_VIRTUAL_ADDRESS *pSourceAccelerationStructureData) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE CopyRaytracingAccelerationStructure(_In_ D3D12_GPU_VIRTUAL_ADDRESS DestAccelerationStructureData, _In_ D3D12_GPU_VIRTUAL_ADDRESS SourceAccelerationStructureData, _In_ D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE Mode) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE SetPipelineState1(_In_ ID3D12StateObject *pStateObject) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE DispatchRays(_In_ const D3D12_DISPATCH_RAYS_DESC *pDesc) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_ID3D12GraphicsCommandList5 : Stub_ID3D12GraphicsCommandList4<T> {
  void STDMETHODCALLTYPE RSSetShadingRate(_In_ D3D12_SHADING_RATE baseShadingRate, _In_reads_opt_(D3D12_RS_SET_SHADING_RATE_COMBINER_COUNT) const D3D12_SHADING_RATE_COMBINER *combiners) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE RSSetShadingRateImage(_In_opt_ ID3D12Resource *shadingRateImage) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_ID3D12GraphicsCommandList6 : Stub_ID3D12GraphicsCommandList5<T> {
  void STDMETHODCALLTYPE DispatchMesh(_In_ UINT ThreadGroupCountX, _In_ UINT ThreadGroupCountY, _In_ UINT ThreadGroupCountZ) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_ID3D12GraphicsCommandList7 : Stub_ID3D12GraphicsCommandList6<T> {
  void STDMETHODCALLTYPE Barrier(UINT32 NumBarrierGroups, _In_reads_(NumBarrierGroups) const D3D12_BARRIER_GROUP *pBarrierGroups) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_ID3D12GraphicsCommandList8 : Stub_ID3D12GraphicsCommandList7<T> {
  void STDMETHODCALLTYPE OMSetFrontAndBackStencilRef(_In_ UINT FrontStencilRef, _In_ UINT BackStencilRef) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_ID3D12GraphicsCommandList9 : Stub_ID3D12GraphicsCommandList8<T> {
  void STDMETHODCALLTYPE RSSetDepthBias(_In_ FLOAT DepthBias, _In_ FLOAT DepthBiasClamp, _In_ FLOAT SlopeScaledDepthBias) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE IASetIndexBufferStripCutValue(_In_ D3D12_INDEX_BUFFER_STRIP_CUT_VALUE IBStripCutValue) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_ID3D12GraphicsCommandList10 : Stub_ID3D12GraphicsCommandList9<T> {
  void STDMETHODCALLTYPE SetProgram(_In_ const D3D12_SET_PROGRAM_DESC *pDesc) override { D3D12MTL_STUB(); }
  void STDMETHODCALLTYPE DispatchGraph(_In_ const D3D12_DISPATCH_GRAPH_DESC *pDesc) override { D3D12MTL_STUB(); }
};

template <class T> struct Stub_ID3D12Resource : Stub_ID3D12Pageable<T> {
  HRESULT STDMETHODCALLTYPE Map(UINT Subresource, _In_opt_ const D3D12_RANGE *pReadRange, _Outptr_opt_result_bytebuffer_(_Inexpressible_("Dependent on resource")) void **ppData) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  void STDMETHODCALLTYPE Unmap(UINT Subresource, _In_opt_ const D3D12_RANGE *pWrittenRange) override { D3D12MTL_STUB(); }
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc(void) override { D3D12MTL_STUB(); return {}; }
#else
  D3D12_RESOURCE_DESC * STDMETHODCALLTYPE GetDesc(D3D12_RESOURCE_DESC * RetVal) override { D3D12MTL_STUB(); *RetVal = {}; return RetVal; }
#endif
  D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress(void) override { D3D12MTL_STUB(); return {}; }
  HRESULT STDMETHODCALLTYPE WriteToSubresource(UINT DstSubresource, _In_opt_ const D3D12_BOX *pDstBox, _In_ const void *pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE ReadFromSubresource(_Out_ void *pDstData, UINT DstRowPitch, UINT DstDepthPitch, UINT SrcSubresource, _In_opt_ const D3D12_BOX *pSrcBox) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetHeapProperties(_Out_opt_ D3D12_HEAP_PROPERTIES *pHeapProperties, _Out_opt_ D3D12_HEAP_FLAGS *pHeapFlags) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Resource1 : Stub_ID3D12Resource<T> {
  HRESULT STDMETHODCALLTYPE GetProtectedResourceSession(REFIID riid, _COM_Outptr_opt_ void **ppProtectedSession) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Resource2 : Stub_ID3D12Resource1<T> {
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_RESOURCE_DESC1 STDMETHODCALLTYPE GetDesc1(void) override { D3D12MTL_STUB(); return {}; }
#else
  D3D12_RESOURCE_DESC1 * STDMETHODCALLTYPE GetDesc1(D3D12_RESOURCE_DESC1 * RetVal) override { D3D12MTL_STUB(); *RetVal = {}; return RetVal; }
#endif
};

template <class T> struct Stub_ID3D12Fence : Stub_ID3D12Pageable<T> {
  UINT64 STDMETHODCALLTYPE GetCompletedValue(void) override { D3D12MTL_STUB(); return {}; }
  HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64 Value, HANDLE hEvent) override { D3D12MTL_STUB(); return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE Signal(UINT64 Value) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Fence1 : Stub_ID3D12Fence<T> {
  D3D12_FENCE_FLAGS STDMETHODCALLTYPE GetCreationFlags(void) override { D3D12MTL_STUB(); return {}; }
};

template <class T> struct Stub_ID3D12DescriptorHeap : Stub_ID3D12Pageable<T> {
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_DESCRIPTOR_HEAP_DESC STDMETHODCALLTYPE GetDesc(void) override { D3D12MTL_STUB(); return {}; }
#else
  D3D12_DESCRIPTOR_HEAP_DESC * STDMETHODCALLTYPE GetDesc(D3D12_DESCRIPTOR_HEAP_DESC * RetVal) override { D3D12MTL_STUB(); *RetVal = {}; return RetVal; }
#endif
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_CPU_DESCRIPTOR_HANDLE STDMETHODCALLTYPE GetCPUDescriptorHandleForHeapStart(void) override { D3D12MTL_STUB(); return {}; }
#else
  D3D12_CPU_DESCRIPTOR_HANDLE * STDMETHODCALLTYPE GetCPUDescriptorHandleForHeapStart(D3D12_CPU_DESCRIPTOR_HANDLE * RetVal) override { D3D12MTL_STUB(); *RetVal = {}; return RetVal; }
#endif
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_GPU_DESCRIPTOR_HANDLE STDMETHODCALLTYPE GetGPUDescriptorHandleForHeapStart(void) override { D3D12MTL_STUB(); return {}; }
#else
  D3D12_GPU_DESCRIPTOR_HANDLE * STDMETHODCALLTYPE GetGPUDescriptorHandleForHeapStart(D3D12_GPU_DESCRIPTOR_HANDLE * RetVal) override { D3D12MTL_STUB(); *RetVal = {}; return RetVal; }
#endif
};

template <class T> struct Stub_ID3D12RootSignature : Stub_ID3D12DeviceChild<T> {
};

template <class T> struct Stub_ID3D12PipelineState : Stub_ID3D12Pageable<T> {
  HRESULT STDMETHODCALLTYPE GetCachedBlob(_COM_Outptr_ ID3DBlob **ppBlob) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12Heap : Stub_ID3D12Pageable<T> {
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_HEAP_DESC STDMETHODCALLTYPE GetDesc(void) override { D3D12MTL_STUB(); return {}; }
#else
  D3D12_HEAP_DESC * STDMETHODCALLTYPE GetDesc(D3D12_HEAP_DESC * RetVal) override { D3D12MTL_STUB(); *RetVal = {}; return RetVal; }
#endif
};

template <class T> struct Stub_ID3D12Heap1 : Stub_ID3D12Heap<T> {
  HRESULT STDMETHODCALLTYPE GetProtectedResourceSession(REFIID riid, _COM_Outptr_opt_ void **ppProtectedSession) override { D3D12MTL_STUB(); return E_NOTIMPL; }
};

template <class T> struct Stub_ID3D12CommandSignature : Stub_ID3D12Pageable<T> {
};

template <class T> struct Stub_ID3D12QueryHeap : Stub_ID3D12Pageable<T> {
};

}
