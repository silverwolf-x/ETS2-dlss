#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>

namespace ets2dlss {

// The immediate context's whole pipeline state as the game left it: taken on construction and put back exactly once,
// by Restore() or, if that never ran, by the destructor. Every slot, empty ones included, gets the captured value.
// About 40 Get calls and as many Set calls: kept for the one call whose bindings we cannot know (NGX's evaluate).
class StateGuard {
 public:
  explicit StateGuard(ID3D11DeviceContext1* context);
  ~StateGuard();
  StateGuard(const StateGuard&) = delete;
  StateGuard& operator=(const StateGuard&) = delete;

  // Puts the state back; later calls, and the destructor, do nothing.
  void Restore();

 private:
  template <typename T, std::size_t N>
  using Refs = std::array<Microsoft::WRL::ComPtr<T>, N>;

  static constexpr UINT kViews = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
  static constexpr UINT kSamplers = D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT;
  static constexpr UINT kBuffers = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
  static constexpr UINT kUavs = D3D11_1_UAV_SLOT_COUNT;
  static constexpr UINT kBaseUavs = D3D11_PS_CS_UAV_REGISTER_COUNT;
  static constexpr UINT kTargets = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
  static constexpr UINT kVertexBuffers = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
  static constexpr UINT kRects = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
  static constexpr std::size_t kStages = 6;  // VS, HS, DS, GS, PS, CS

  // Resources one shader stage reads.
  struct Stage {
    Refs<ID3D11ShaderResourceView, kViews> views;
    Refs<ID3D11SamplerState, kSamplers> samplers;
    Refs<ID3D11Buffer, kBuffers> buffers;
    std::array<UINT, kBuffers> firstConstants{};
    std::array<UINT, kBuffers> constantCounts{};
  };

  ID3D11DeviceContext1* context_;
  bool restored_ = false;
  UINT uavCount_ = kBaseUavs;  // UAV slots the device has: kUavs at feature level 11_1 and up, kBaseUavs below
  std::array<Stage, kStages> stages_;
  Microsoft::WRL::ComPtr<ID3D11VertexShader> vertexShader_;
  Microsoft::WRL::ComPtr<ID3D11HullShader> hullShader_;
  Microsoft::WRL::ComPtr<ID3D11DomainShader> domainShader_;
  Microsoft::WRL::ComPtr<ID3D11GeometryShader> geometryShader_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> pixelShader_;
  Microsoft::WRL::ComPtr<ID3D11ComputeShader> computeShader_;
  Refs<ID3D11UnorderedAccessView, kUavs> computeUavs_;
  Refs<ID3D11UnorderedAccessView, kUavs> pixelUavs_;
  Refs<ID3D11RenderTargetView, kTargets> targets_;
  Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depthTarget_;
  Microsoft::WRL::ComPtr<ID3D11BlendState> blend_;
  std::array<FLOAT, 4> blendFactor_{};
  UINT sampleMask_ = 0;
  Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depthStencil_;
  UINT stencilRef_ = 0;
  Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizer_;
  UINT viewportCount_ = 0;
  std::array<D3D11_VIEWPORT, kRects> viewports_{};
  UINT scissorCount_ = 0;
  std::array<D3D11_RECT, kRects> scissors_{};
  D3D11_PRIMITIVE_TOPOLOGY topology_ = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
  Microsoft::WRL::ComPtr<ID3D11InputLayout> inputLayout_;
  Microsoft::WRL::ComPtr<ID3D11Buffer> indexBuffer_;
  DXGI_FORMAT indexFormat_ = DXGI_FORMAT_UNKNOWN;
  UINT indexOffset_ = 0;
  Refs<ID3D11Buffer, kVertexBuffers> vertexBuffers_;
  std::array<UINT, kVertexBuffers> strides_{};
  std::array<UINT, kVertexBuffers> offsets_{};
};

// The compute bindings our inputs pass replaces, and nothing else: CS shader, t0, u0-u1 and b0 with its offset. Saved
// on construction, put back on destruction: five Get calls and five Set calls.
class ComputeBindingGuard {
 public:
  explicit ComputeBindingGuard(ID3D11DeviceContext1* context);
  ~ComputeBindingGuard();
  ComputeBindingGuard(const ComputeBindingGuard&) = delete;
  ComputeBindingGuard& operator=(const ComputeBindingGuard&) = delete;

 private:
  static constexpr UINT kUavs = 2;

  ID3D11DeviceContext1* context_;
  Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view_;
  std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>, kUavs> uavs_;
  Microsoft::WRL::ComPtr<ID3D11Buffer> buffer_;
  UINT firstConstant_ = 0;
  UINT constantCount_ = 0;
};

// The pixel bindings the resolve draw replaces: the PS shader and one SRV slot. Two Get calls, two Set calls.
class PixelBindingGuard {
 public:
  PixelBindingGuard(ID3D11DeviceContext* context, UINT viewSlot);
  ~PixelBindingGuard();
  PixelBindingGuard(const PixelBindingGuard&) = delete;
  PixelBindingGuard& operator=(const PixelBindingGuard&) = delete;

 private:
  ID3D11DeviceContext* context_;
  UINT viewSlot_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> shader_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view_;
};

}  // namespace ets2dlss
