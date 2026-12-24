#pragma once

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <utility>

#include "cefhost_protocol.h"

class BrowserD3D
{
  using Context = Microsoft::WRL::ComPtr<ID3D11DeviceContext1>;
  template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;

public:
  struct Texture
  {
    Ptr<ID3D11Texture2D> image;
    Ptr<ID3D11ShaderResourceView> view;
    int width = 0, height = 0;
    bool shared = false;
  };

  bool Init(ID3D11DeviceContext* context)
  {
    if (!context || FAILED(context->QueryInterface(IID_PPV_ARGS(&m_context))))
      return false;
    Ptr<ID3D11Device> device;
    m_context->GetDevice(&device);
    if (FAILED(device.As(&m_device)))
      return false;
    // No device-context state swap: Kodi renders the GUI into a deferred
    // context and reapplies its own state after our control, and swapping
    // state there loses the backbuffer render target for later controls.
    static constexpr char shader[] = R"(
      cbuffer Layer : register(b0) { float4 rect; float4 mode; };
      Texture2D image : register(t0);
      SamplerState linearClamp : register(s0);
      struct Vertex { float4 position : SV_Position; float2 uv : TEXCOORD; };
      Vertex VS(uint id : SV_VertexID) {
        Vertex v;
        v.uv = float2(id & 1, id >> 1);
        float2 p = lerp(rect.xy, rect.zw, v.uv);
        v.position = float4(p.x * 2 - 1, 1 - p.y * 2, 0, 1);
        return v;
      }
      float4 PS(Vertex v) : SV_Target {
        if (mode.x == 2) {
          float d = length(v.uv - 0.5) * 2;
          clip(1 - d);
          return d > 0.65 ? float4(0, 0, 0, 0.85) : float4(0.9, 0.9, 0.9, 0.9);
        }
        float4 p = image.Sample(linearClamp, v.uv);
        return float4(p.rgb, mode.x == 0 ? 1.0 : p.a);
      })";
    Ptr<ID3DBlob> vertex, pixel;
    if (FAILED(D3DCompile(shader, sizeof shader - 1, nullptr, nullptr, nullptr, "VS", "vs_4_0",
                          0, 0, &vertex, nullptr)) ||
        FAILED(D3DCompile(shader, sizeof shader - 1, nullptr, nullptr, nullptr, "PS", "ps_4_0",
                          0, 0, &pixel, nullptr)) ||
        FAILED(device->CreateVertexShader(vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, &m_vs)) ||
        FAILED(device->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, &m_ps)))
      return false;
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(float) * 8;
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.DepthClipEnable = TRUE;
    raster.ScissorEnable = FALSE;  // the control viewport already clips us
    D3D11_BLEND_DESC blend{};
    auto& target = blend.RenderTarget[0];
    target.BlendEnable = TRUE;
    target.SrcBlend = target.SrcBlendAlpha = D3D11_BLEND_ONE;
    target.DestBlend = target.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    target.BlendOp = target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    D3D11_DEPTH_STENCIL_DESC depth{};
    depth.DepthEnable = FALSE;
    depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
    return SUCCEEDED(device->CreateBuffer(&buffer, nullptr, &m_constants)) &&
           SUCCEEDED(device->CreateSamplerState(&sampler, &m_sampler)) &&
           SUCCEEDED(device->CreateRasterizerState(&raster, &m_raster)) &&
           SUCCEEDED(device->CreateBlendState(&blend, &m_blend)) &&
           SUCCEEDED(device->CreateDepthStencilState(&depth, &m_depth));
  }

  void Upload(Texture& texture, const ch_frame& info, HANDLE section)
  {
    if (info.width <= 0 || info.height <= 0)
      return;
    if (info.fourcc == CH_FRAME_D3D11)
    {
      Texture updated;
      if (SUCCEEDED(m_device->OpenSharedResource1(section, IID_PPV_ARGS(&updated.image))) &&
          SUCCEEDED(m_device->CreateShaderResourceView(updated.image.Get(), nullptr, &updated.view)))
      {
        updated.width = info.width;
        updated.height = info.height;
        updated.shared = true;
        texture = std::move(updated);
      }
      return;
    }
    const uint64_t size = static_cast<uint64_t>(info.width) * info.height * 4;
    if (size > CH_FRAME_MAX_BYTES || info.stride[0] != static_cast<uint64_t>(info.width) * 4)
      return;
    const void* pixels = MapViewOfFile(section, FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(size));
    if (!pixels)
      return;
    if (texture.shared || texture.width != info.width || texture.height != info.height)
    {
      D3D11_TEXTURE2D_DESC desc{};
      desc.Width = info.width;
      desc.Height = info.height;
      desc.MipLevels = desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      desc.SampleDesc.Count = 1;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      Texture updated;
      if (SUCCEEDED(m_device->CreateTexture2D(&desc, nullptr, &updated.image)) &&
          SUCCEEDED(m_device->CreateShaderResourceView(updated.image.Get(), nullptr, &updated.view)))
      {
        updated.width = info.width;
        updated.height = info.height;
        texture = std::move(updated);
      }
    }
    if (!texture.shared && texture.width == info.width && texture.height == info.height)
      m_context->UpdateSubresource(texture.image.Get(), 0, nullptr, pixels, info.stride[0], 0);
    UnmapViewOfFile(pixels);
  }

  // Kodi has bound the backbuffer and the control's viewport on this
  // deferred context and reapplies its GUI state (shaders, blend,
  // rasterizer, depth) after our control, so only set what we need here.
  bool Begin()
  {
    m_context->IASetInputLayout(nullptr);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    m_context->VSSetShader(m_vs.Get(), nullptr, 0);
    m_context->PSSetShader(m_ps.Get(), nullptr, 0);
    m_context->VSSetConstantBuffers(0, 1, m_constants.GetAddressOf());
    m_context->PSSetConstantBuffers(0, 1, m_constants.GetAddressOf());
    m_context->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
    m_context->RSSetState(m_raster.Get());
    m_context->OMSetDepthStencilState(m_depth.Get(), 0);
    return true;
  }

  void Draw(const Texture& texture, float left, float top, float right, float bottom, int mode)
  {
    const float layer[] = {left, top, right, bottom, static_cast<float>(mode), 0, 0, 0};
    m_context->UpdateSubresource(m_constants.Get(), 0, nullptr, layer, 0, 0);
    m_context->OMSetBlendState(mode ? m_blend.Get() : nullptr, nullptr, ~0u);
    m_context->PSSetShaderResources(0, 1, texture.view.GetAddressOf());
    m_context->Draw(4, 0);
  }

  void End()
  {
    ID3D11ShaderResourceView* none = nullptr;
    m_context->PSSetShaderResources(0, 1, &none);
  }

private:
  Context m_context;
  Ptr<ID3D11Device1> m_device;
  Ptr<ID3D11VertexShader> m_vs;
  Ptr<ID3D11PixelShader> m_ps;
  Ptr<ID3D11Buffer> m_constants;
  Ptr<ID3D11SamplerState> m_sampler;
  Ptr<ID3D11RasterizerState> m_raster;
  Ptr<ID3D11BlendState> m_blend;
  Ptr<ID3D11DepthStencilState> m_depth;
};
