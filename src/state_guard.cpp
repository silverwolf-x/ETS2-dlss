#include "state_guard.h"

#include <climits>

namespace ets2dlss {
namespace {

using Microsoft::WRL::ComPtr;

// The calls one shader stage's resources go through, in the order of StateGuard::stages_.
struct StageCalls {
  decltype(&ID3D11DeviceContext::PSGetShaderResources) getViews;
  decltype(&ID3D11DeviceContext::PSSetShaderResources) setViews;
  decltype(&ID3D11DeviceContext::PSGetSamplers) getSamplers;
  decltype(&ID3D11DeviceContext::PSSetSamplers) setSamplers;
  decltype(&ID3D11DeviceContext1::PSGetConstantBuffers1) getBuffers;
  decltype(&ID3D11DeviceContext1::PSSetConstantBuffers1) setBuffers;
  decltype(&ID3D11DeviceContext::PSSetConstantBuffers) setPlainBuffers;
};

const std::array<StageCalls, 6> kStageCalls{{
    {&ID3D11DeviceContext::VSGetShaderResources, &ID3D11DeviceContext::VSSetShaderResources,
     &ID3D11DeviceContext::VSGetSamplers, &ID3D11DeviceContext::VSSetSamplers, &ID3D11DeviceContext1::VSGetConstantBuffers1,
     &ID3D11DeviceContext1::VSSetConstantBuffers1, &ID3D11DeviceContext::VSSetConstantBuffers},
    {&ID3D11DeviceContext::HSGetShaderResources, &ID3D11DeviceContext::HSSetShaderResources,
     &ID3D11DeviceContext::HSGetSamplers, &ID3D11DeviceContext::HSSetSamplers, &ID3D11DeviceContext1::HSGetConstantBuffers1,
     &ID3D11DeviceContext1::HSSetConstantBuffers1, &ID3D11DeviceContext::HSSetConstantBuffers},
    {&ID3D11DeviceContext::DSGetShaderResources, &ID3D11DeviceContext::DSSetShaderResources,
     &ID3D11DeviceContext::DSGetSamplers, &ID3D11DeviceContext::DSSetSamplers, &ID3D11DeviceContext1::DSGetConstantBuffers1,
     &ID3D11DeviceContext1::DSSetConstantBuffers1, &ID3D11DeviceContext::DSSetConstantBuffers},
    {&ID3D11DeviceContext::GSGetShaderResources, &ID3D11DeviceContext::GSSetShaderResources,
     &ID3D11DeviceContext::GSGetSamplers, &ID3D11DeviceContext::GSSetSamplers, &ID3D11DeviceContext1::GSGetConstantBuffers1,
     &ID3D11DeviceContext1::GSSetConstantBuffers1, &ID3D11DeviceContext::GSSetConstantBuffers},
    {&ID3D11DeviceContext::PSGetShaderResources, &ID3D11DeviceContext::PSSetShaderResources,
     &ID3D11DeviceContext::PSGetSamplers, &ID3D11DeviceContext::PSSetSamplers, &ID3D11DeviceContext1::PSGetConstantBuffers1,
     &ID3D11DeviceContext1::PSSetConstantBuffers1, &ID3D11DeviceContext::PSSetConstantBuffers},
    {&ID3D11DeviceContext::CSGetShaderResources, &ID3D11DeviceContext::CSSetShaderResources,
     &ID3D11DeviceContext::CSGetSamplers, &ID3D11DeviceContext::CSSetSamplers, &ID3D11DeviceContext1::CSGetConstantBuffers1,
     &ID3D11DeviceContext1::CSSetConstantBuffers1, &ID3D11DeviceContext::CSSetConstantBuffers},
}};
constexpr std::size_t kComputeStage = 5;

// UAV initial counts that leave append/consume counters as they are, for up to D3D11_1_UAV_SLOT_COUNT slots.
constexpr std::array<UINT, D3D11_1_UAV_SLOT_COUNT> kKeepCounts = [] {
  std::array<UINT, D3D11_1_UAV_SLOT_COUNT> counts{};
  counts.fill(UINT_MAX);
  return counts;
}();

// Get* hands out raw pointers with a reference each: the ComPtrs take them over.
template <typename T, std::size_t N>
void Adopt(std::array<ComPtr<T>, N>& refs, const std::array<T*, N>& raw) {
  for (std::size_t i = 0; i < N; ++i) refs[i].Attach(raw[i]);
}

// Set* wants plain pointers; empty slots go back as nullptr.
template <typename T, std::size_t N>
std::array<T*, N> Raw(const std::array<ComPtr<T>, N>& refs) {
  std::array<T*, N> raw{};
  for (std::size_t i = 0; i < N; ++i) raw[i] = refs[i].Get();
  return raw;
}

// One constant buffer slot back as it was. One invalid offset or count makes Set*ConstantBuffers1 drop the whole call,
// and a buffer the game bound without offsets reads back with an unspecified count: those go back through the plain
// call, which binds the buffer from its start. An empty slot goes back empty.
void RestoreConstantBuffer(ID3D11DeviceContext1* context, const StageCalls& calls, UINT slot, ID3D11Buffer* buffer,
                           UINT first, UINT count) {
  if (buffer == nullptr) {
    (context->*calls.setPlainBuffers)(slot, 1, &buffer);
    return;
  }
  D3D11_BUFFER_DESC desc{};
  buffer->GetDesc(&desc);
  const UINT constants = desc.ByteWidth / 16;
  if (first % 16 == 0 && count >= 16 && count % 16 == 0 && count <= constants && first <= constants - count) {
    (context->*calls.setBuffers)(slot, 1, &buffer, &first, &count);
  } else {
    (context->*calls.setPlainBuffers)(slot, 1, &buffer);
  }
}

}  // namespace

StateGuard::StateGuard(ID3D11DeviceContext1* context) : context_(context) {
  // 64 UAV slots from feature level 11_1 on; asking a device below it for more than its 8 gets the call dropped.
  ComPtr<ID3D11Device> device;
  context_->GetDevice(&device);
  uavCount_ = device && device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? kUavs : kBaseUavs;
  for (std::size_t i = 0; i < kStages; ++i) {
    const StageCalls& calls = kStageCalls[i];
    Stage& stage = stages_[i];
    std::array<ID3D11ShaderResourceView*, kViews> views{};
    (context_->*calls.getViews)(0, kViews, views.data());
    Adopt(stage.views, views);
    std::array<ID3D11SamplerState*, kSamplers> samplers{};
    (context_->*calls.getSamplers)(0, kSamplers, samplers.data());
    Adopt(stage.samplers, samplers);
    std::array<ID3D11Buffer*, kBuffers> buffers{};
    (context_->*calls.getBuffers)(0, kBuffers, buffers.data(), stage.firstConstants.data(), stage.constantCounts.data());
    Adopt(stage.buffers, buffers);
  }
  context_->VSGetShader(&vertexShader_, nullptr, nullptr);
  context_->HSGetShader(&hullShader_, nullptr, nullptr);
  context_->DSGetShader(&domainShader_, nullptr, nullptr);
  context_->GSGetShader(&geometryShader_, nullptr, nullptr);
  context_->PSGetShader(&pixelShader_, nullptr, nullptr);
  context_->CSGetShader(&computeShader_, nullptr, nullptr);

  std::array<ID3D11UnorderedAccessView*, kUavs> uavs{};
  context_->CSGetUnorderedAccessViews(0, uavCount_, uavs.data());
  Adopt(computeUavs_, uavs);
  uavs = {};
  context_->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, uavCount_, uavs.data());
  Adopt(pixelUavs_, uavs);
  std::array<ID3D11RenderTargetView*, kTargets> targets{};
  context_->OMGetRenderTargets(kTargets, targets.data(), &depthTarget_);
  Adopt(targets_, targets);
  context_->OMGetBlendState(&blend_, blendFactor_.data(), &sampleMask_);
  context_->OMGetDepthStencilState(&depthStencil_, &stencilRef_);

  context_->RSGetState(&rasterizer_);
  context_->RSGetViewports(&viewportCount_, nullptr);
  if (viewportCount_ > kRects) viewportCount_ = kRects;
  context_->RSGetViewports(&viewportCount_, viewports_.data());
  context_->RSGetScissorRects(&scissorCount_, nullptr);
  if (scissorCount_ > kRects) scissorCount_ = kRects;
  context_->RSGetScissorRects(&scissorCount_, scissors_.data());

  context_->IAGetPrimitiveTopology(&topology_);
  context_->IAGetInputLayout(&inputLayout_);
  context_->IAGetIndexBuffer(&indexBuffer_, &indexFormat_, &indexOffset_);
  std::array<ID3D11Buffer*, kVertexBuffers> vertexBuffers{};
  context_->IAGetVertexBuffers(0, kVertexBuffers, vertexBuffers.data(), strides_.data(), offsets_.data());
  Adopt(vertexBuffers_, vertexBuffers);
}

StateGuard::~StateGuard() { Restore(); }

// Outputs first: binding them unbinds any of the same resources left bound as inputs, and the inputs that follow are
// the game's own, which never clash with its outputs.
void StateGuard::Restore() {
  if (restored_) return;
  restored_ = true;
  context_->CSSetUnorderedAccessViews(0, uavCount_, Raw(computeUavs_).data(), kKeepCounts.data());
  UINT targetCount = 0;
  for (UINT i = 0; i < kTargets; ++i) {
    if (targets_[i]) targetCount = i + 1;
  }
  const auto targets = Raw(targets_);
  const auto uavs = Raw(pixelUavs_);
  context_->OMSetRenderTargetsAndUnorderedAccessViews(targetCount, targets.data(), depthTarget_.Get(), targetCount,
                                                      uavCount_ - targetCount, uavs.data() + targetCount, kKeepCounts.data());

  const std::array<ID3D11Buffer*, kBuffers> noBuffers{};
  for (std::size_t i = 0; i < kStages; ++i) {
    const StageCalls& calls = kStageCalls[i];
    const Stage& stage = stages_[i];
    (context_->*calls.setViews)(0, kViews, Raw(stage.views).data());
    (context_->*calls.setSamplers)(0, kSamplers, Raw(stage.samplers).data());
    // Emptied in one call, then the bound slots one at a time (see RestoreConstantBuffer).
    (context_->*calls.setPlainBuffers)(0, kBuffers, noBuffers.data());
    for (UINT slot = 0; slot < kBuffers; ++slot) {
      if (!stage.buffers[slot]) continue;
      RestoreConstantBuffer(context_, calls, slot, stage.buffers[slot].Get(), stage.firstConstants[slot],
                            stage.constantCounts[slot]);
    }
  }
  context_->VSSetShader(vertexShader_.Get(), nullptr, 0);
  context_->HSSetShader(hullShader_.Get(), nullptr, 0);
  context_->DSSetShader(domainShader_.Get(), nullptr, 0);
  context_->GSSetShader(geometryShader_.Get(), nullptr, 0);
  context_->PSSetShader(pixelShader_.Get(), nullptr, 0);
  context_->CSSetShader(computeShader_.Get(), nullptr, 0);

  context_->IASetInputLayout(inputLayout_.Get());
  context_->IASetPrimitiveTopology(topology_);
  context_->IASetIndexBuffer(indexBuffer_.Get(), indexFormat_, indexOffset_);
  context_->IASetVertexBuffers(0, kVertexBuffers, Raw(vertexBuffers_).data(), strides_.data(), offsets_.data());

  context_->RSSetState(rasterizer_.Get());
  context_->RSSetViewports(viewportCount_, viewports_.data());
  context_->RSSetScissorRects(scissorCount_, scissors_.data());

  context_->OMSetBlendState(blend_.Get(), blendFactor_.data(), sampleMask_);
  context_->OMSetDepthStencilState(depthStencil_.Get(), stencilRef_);
}

ComputeBindingGuard::ComputeBindingGuard(ID3D11DeviceContext1* context) : context_(context) {
  context_->CSGetShader(&shader_, nullptr, nullptr);
  context_->CSGetShaderResources(0, 1, &view_);
  std::array<ID3D11UnorderedAccessView*, kUavs> uavs{};
  context_->CSGetUnorderedAccessViews(0, kUavs, uavs.data());
  Adopt(uavs_, uavs);
  context_->CSGetConstantBuffers1(0, 1, &buffer_, &firstConstant_, &constantCount_);
}

// Outputs first, as in StateGuard::Restore.
ComputeBindingGuard::~ComputeBindingGuard() {
  context_->CSSetUnorderedAccessViews(0, kUavs, Raw(uavs_).data(), kKeepCounts.data());
  ID3D11ShaderResourceView* const view = view_.Get();
  context_->CSSetShaderResources(0, 1, &view);
  RestoreConstantBuffer(context_, kStageCalls[kComputeStage], 0, buffer_.Get(), firstConstant_, constantCount_);
  context_->CSSetShader(shader_.Get(), nullptr, 0);
}

PixelBindingGuard::PixelBindingGuard(ID3D11DeviceContext* context, UINT viewSlot)
    : context_(context), viewSlot_(viewSlot) {
  context_->PSGetShader(&shader_, nullptr, nullptr);
  context_->PSGetShaderResources(viewSlot_, 1, &view_);
}

PixelBindingGuard::~PixelBindingGuard() {
  ID3D11ShaderResourceView* const view = view_.Get();
  context_->PSSetShaderResources(viewSlot_, 1, &view);
  context_->PSSetShader(shader_.Get(), nullptr, 0);
}

}  // namespace ets2dlss
