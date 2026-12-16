#pragma once
#include "frontend.hpp"
#include "dxbc_validate.hpp"

namespace d3d12mtl {

inline constexpr GUID kIidDeviceConfig = {
    0x78dbf87b, 0xf766, 0x422b, {0xa6, 0x1c, 0xc8, 0xc4, 0x46, 0xbd, 0xb9, 0xad}};
inline constexpr GUID kIidDeviceConfig1 = {
    0xed342442, 0x6343, 0x4e16, {0xbb, 0x82, 0xa3, 0xa5, 0x77, 0x87, 0x4e, 0x56}};

bool validate_parsed_root_signature(const ParsedRootSignature &rs, uint32_t version, const char **out_err = nullptr);
std::vector<uint8_t> build_dxbc_rts0_container(const ParsedRootSignature &rs, uint32_t version,
                                               const std::vector<uint32_t> *sampler_flags = nullptr,
                                               const std::vector<uint32_t> *param_desc_flags = nullptr);
HRESULT create_rootsig_deserializer_impl(const void *data, SIZE_T size, REFIID riid, void **ppv, bool versioned);
HRESULT serialize_versioned_rootsig_impl(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *pDesc, ID3DBlob **ppBlob,
                                         ID3DBlob **ppErrorBlob);
ID3D12DeviceConfiguration1 *get_device_configuration_tearoff(class Device *dev);
void destroy_device_configuration_tearoff(class Device *dev);

}
