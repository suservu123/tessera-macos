#define InitializePipelineCache InitializePipelineCache_orig
#include "d3d11_pipeline_cache.cpp"
#undef InitializePipelineCache

namespace dxmt {

class PipelineCacheExt final : public MTLD3D11PipelineCacheBase {
public:
  explicit PipelineCacheExt(std::unique_ptr<MTLD3D11PipelineCacheBase> inner)
      : inner_(std::move(inner)) {}

  HRESULT AddVertexShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11VertexShader **ppShader) override {
    return inner_->AddVertexShader(pBytecode, BytecodeLength, ppShader);
  }
  HRESULT AddPixelShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11PixelShader **ppShader) override {
    return inner_->AddPixelShader(pBytecode, BytecodeLength, ppShader);
  }
  HRESULT AddHullShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11HullShader **ppShader) override {
    return inner_->AddHullShader(pBytecode, BytecodeLength, ppShader);
  }
  HRESULT AddDomainShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11DomainShader **ppShader) override {
    return inner_->AddDomainShader(pBytecode, BytecodeLength, ppShader);
  }
  HRESULT AddGeometryShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11GeometryShader **ppShader) override {
    return inner_->AddGeometryShader(pBytecode, BytecodeLength, ppShader);
  }
  HRESULT AddComputeShader(const void *pBytecode, uint32_t BytecodeLength, ID3D11ComputeShader **ppShader) override {
    HRESULT hr = inner_->AddComputeShader(pBytecode, BytecodeLength, ppShader);
    if (SUCCEEDED(hr) && ppShader && *ppShader) {
      auto *sh = static_cast<TShaderBase<ID3D11ComputeShader> *>(*ppShader);
      MTL_COMPUTE_PIPELINE_DESC desc{};
      desc.ComputeShader = sh->GetManagedShader();
      if (desc.ComputeShader) {
        MTLCompiledComputePipeline *pso = nullptr;
        inner_->GetComputePipeline(&desc, &pso);
      }
    }
    return hr;
  }
  HRESULT AddInputLayout(const void *pShaderBytecodeWithInputSignature, const D3D11_INPUT_ELEMENT_DESC *pInputElementDesc,
                         UINT NumElements, IMTLD3D11InputLayout **ppInputLayout) override {
    return inner_->AddInputLayout(pShaderBytecodeWithInputSignature, pInputElementDesc, NumElements, ppInputLayout);
  }
  HRESULT AddStreamOutputLayout(const void *pShaderBytecode, UINT NumEntries, const D3D11_SO_DECLARATION_ENTRY *pEntries,
                                UINT NumStrides, const UINT *pStrides, UINT RasterizedStream,
                                IMTLD3D11StreamOutputLayout **ppSOLayout) override {
    return inner_->AddStreamOutputLayout(pShaderBytecode, NumEntries, pEntries, NumStrides, pStrides, RasterizedStream, ppSOLayout);
  }
  HRESULT AddBlendState(const D3D11_BLEND_DESC1 *pBlendDesc, IMTLD3D11BlendState **ppBlendState) override {
    return inner_->AddBlendState(pBlendDesc, ppBlendState);
  }
  void GetGraphicsPipeline(MTL_GRAPHICS_PIPELINE_DESC *pPipelineDesc, MTLCompiledGraphicsPipeline **ppPipeline) override {
    inner_->GetGraphicsPipeline(pPipelineDesc, ppPipeline);
  }
  void GetGeometryPipeline(MTL_GRAPHICS_PIPELINE_DESC *pDesc, MTLCompiledGeometryPipeline **ppPipeline) override {
    inner_->GetGeometryPipeline(pDesc, ppPipeline);
  }
  void GetTessellationPipeline(MTL_GRAPHICS_PIPELINE_DESC *pDesc, MTLCompiledTessellationMeshPipeline **ppPipeline) override {
    inner_->GetTessellationPipeline(pDesc, ppPipeline);
  }
  void GetComputePipeline(MTL_COMPUTE_PIPELINE_DESC *pDesc, MTLCompiledComputePipeline **ppPipeline) override {
    inner_->GetComputePipeline(pDesc, ppPipeline);
  }

private:
  std::unique_ptr<MTLD3D11PipelineCacheBase> inner_;
};

std::unique_ptr<MTLD3D11PipelineCacheBase> InitializePipelineCache(MTLD3D11Device *device) {
  return std::make_unique<PipelineCacheExt>(InitializePipelineCache_orig(device));
}

}
