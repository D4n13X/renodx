/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>

#include <embed/shaders.h>

namespace renodx::games::ffxiv::dalamud::internal {

using Microsoft::WRL::ComPtr;

// PQ cannot be alpha blended directly. Collect the UI in a transparent linear
// layer, then composite it with a copy of the encoded scene once per UI pass.
struct Hdr10Layer {
  ComPtr<ID3DDeviceContextState> state;
  ComPtr<ID3D11VertexShader> vertex;
  ComPtr<ID3D11PixelShader> composite;
  ComPtr<ID3D11PixelShader> pq_input;
  ComPtr<ID3D11Texture2D> scene;
  ComPtr<ID3D11ShaderResourceView> scene_view;
  ComPtr<ID3D11ShaderResourceView> layer_view;
  ComPtr<ID3D11RenderTargetView> layer_target;
  ComPtr<ID3D11RenderTargetView> output;
  UINT width = 0;
  UINT height = 0;

  bool Begin(ID3D11DeviceContext* context, ID3D11RenderTargetView* target) {
    ComPtr<ID3D11DeviceContext1> immediate;
    if (FAILED(context->QueryInterface(IID_PPV_ARGS(&immediate)))) return false;

    ComPtr<ID3D11Resource> resource;
    target->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(resource.As(&texture))) return false;
    D3D11_TEXTURE2D_DESC desc = {};
    texture->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.MipLevels != 1) return false;

    if (width != desc.Width || height != desc.Height) {
      ComPtr<ID3D11Device> device;
      immediate->GetDevice(&device);
      if (!state) {
        ComPtr<ID3D11Device1> device1;
        const auto level = device->GetFeatureLevel();
        if (FAILED(device.As(&device1))
            || FAILED(device->CreateVertexShader(__final_vertex_shader.data(), __final_vertex_shader.size(), nullptr, &vertex))
            || FAILED(device->CreatePixelShader(__dalamud_composite.data(), __dalamud_composite.size(), nullptr, &composite))
            || FAILED(device->CreatePixelShader(__dalamud_overlay_pq.data(), __dalamud_overlay_pq.size(), nullptr, &pq_input))
            || FAILED(device1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &state))) return false;
      }

      // Invalidate the cached size until both surfaces and all views exist.
      width = 0;
      height = 0;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      desc.MiscFlags = 0;
      desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &scene))
          || FAILED(device->CreateShaderResourceView(scene.Get(), nullptr, &scene_view))) return false;
      desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
      ComPtr<ID3D11Texture2D> layer;
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &layer))
          || FAILED(device->CreateShaderResourceView(layer.Get(), nullptr, &layer_view))
          || FAILED(device->CreateRenderTargetView(layer.Get(), nullptr, &layer_target))) return false;
      width = desc.Width;
      height = desc.Height;
    }

    if (!output) {
      const float clear[4] = {};
      context->ClearRenderTargetView(layer_target.Get(), clear);
      output = target;
    }
    context->OMSetRenderTargets(1, layer_target.GetAddressOf(), nullptr);
    return true;
  }

  void Finish(ID3D11DeviceContext* context) {
    if (!output) return;
    ComPtr<ID3D11DeviceContext1> immediate;
    if (FAILED(context->QueryInterface(IID_PPV_ARGS(&immediate)))) {
      output.Reset();
      return;
    }
    ComPtr<ID3D11Resource> back_buffer;
    output->GetResource(&back_buffer);
    ComPtr<ID3DDeviceContextState> previous;
    // Isolate the fullscreen draw from the game's state, including ImGui scissor rectangles.
    immediate->SwapDeviceContextState(state.Get(), &previous);
    immediate->CopyResource(scene.Get(), back_buffer.Get());
    immediate->OMSetRenderTargets(1, output.GetAddressOf(), nullptr);
    const D3D11_VIEWPORT viewport = {
        .Width = static_cast<float>(width),
        .Height = static_cast<float>(height),
        .MaxDepth = 1.f,
    };
    immediate->RSSetViewports(1, &viewport);
    immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    immediate->VSSetShader(vertex.Get(), nullptr, 0);
    immediate->PSSetShader(composite.Get(), nullptr, 0);
    ID3D11ShaderResourceView* inputs[] = {scene_view.Get(), layer_view.Get()};
    immediate->PSSetShaderResources(0, 2, inputs);
    immediate->Draw(3, 0);
    // Release the back buffer before caching the context state across resizes.
    immediate->ClearState();
    immediate->SwapDeviceContextState(previous.Get(), nullptr);
    output.Reset();
  }
};

}  // namespace renodx::games::ffxiv::dalamud::internal
