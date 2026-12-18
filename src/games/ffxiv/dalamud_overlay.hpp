/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>

#include <embed/shaders.h>
#include <include/reshade.hpp>

#include "../../utils/hash.hpp"
#include "../../utils/minhook.hpp"
#include "./dalamud_hdr10.hpp"

namespace renodx::games::ffxiv::dalamud {

namespace internal {

using Microsoft::WRL::ComPtr;

using CreatePixelShader = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
using SetShaderResources = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
using CopySubresourceRegion = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT,
                                                       ID3D11Resource*, UINT, const D3D11_BOX*);

// The native interfaces are required because stock Dalamud unwraps the ReShade device and context.
// These slots are fixed by the ID3D11Device and ID3D11DeviceContext COM ABI.
constexpr size_t CREATE_PIXEL_SHADER_SLOT = 15;
constexpr size_t PS_SET_SHADER_RESOURCES_SLOT = 8;
constexpr size_t COPY_SUBRESOURCE_REGION_SLOT = 46;
constexpr uint32_t STOCK_SHADER_CRC = 0xE95DEEC4;  // Dalamud 15.0.4.3
constexpr size_t STOCK_SHADER_SIZE = 740;
constexpr GUID STOCK_SHADER_TAG = {0x8ac7451f, 0x7d35, 0x4691, {0xa2, 0xd4, 0x37, 0xb5, 0xaa, 0x00, 0x40, 0x2d}};
constexpr GUID HDR_COPY_TAG = {0x20eef077, 0x3cde, 0x4259, {0x80, 0xde, 0x04, 0xde, 0x2c, 0x42, 0x9b, 0xae}};
// ReShade records SetColorSpace1 on the native swapchain under SKID_SwapChainColorSpace.
constexpr GUID SWAPCHAIN_COLOR_SPACE = {0x018b57e4, 0x1493, 0x4953, {0xad, 0xf2, 0xde, 0x6d, 0x99, 0xcc, 0x05, 0xe5}};

struct __declspec(uuid("F6E65759-935D-493A-B008-236E34B50C4C")) DeviceResources {
  ComPtr<ID3D11PixelShader> srgb_input;
  ComPtr<ID3D11PixelShader> linear_input;
  ComPtr<ID3D11Texture1D> main_white_texture;
  ComPtr<ID3D11ShaderResourceView> main_white;
  ComPtr<ID3D11ShaderResourceView> detached_white;
  float applied_white_nits = -1.f;
  Hdr10Layer hdr10;
};

struct Overlay {
  ID3D11DeviceContext* context = nullptr;
  DeviceResources* resources = nullptr;
  uint64_t back_buffer = 0;
  uint64_t swapchain = 0;
  DXGI_COLOR_SPACE_TYPE color_space = DXGI_COLOR_SPACE_CUSTOM;
};

static CreatePixelShader create_pixel_shader = nullptr;
static SetShaderResources set_shader_resources = nullptr;
static CopySubresourceRegion copy_subresource_region = nullptr;
static std::once_flag create_hook_once;
static std::once_flag context_hook_once;
static std::atomic_bool stock_shader_seen = false;
static std::atomic_uint logged_targets = 0;
static thread_local Overlay overlay;

template <typename Function>
bool InstallHook(void* object, size_t slot, Function replacement, Function* original) {
  const auto entry = reinterpret_cast<Function>((*reinterpret_cast<void***>(object))[slot]);
  const utils::minhook::Function hook(entry, replacement, original);
  try {
    utils::minhook::Create(hook);
    utils::minhook::Enable(hook);
    return true;
  } catch (const std::exception& error) {
    // Uninitialize releases any disabled hook left by an unsuccessful Enable.
    reshade::log::message(reshade::log::level::error, error.what());
    return false;
  }
}

static HRESULT STDMETHODCALLTYPE TagStockShader(
    ID3D11Device* device, const void* code, SIZE_T length, ID3D11ClassLinkage* linkage, ID3D11PixelShader** shader) {
  const HRESULT result = create_pixel_shader(device, code, length, linkage, shader);
  if (SUCCEEDED(result) && shader && *shader && !linkage && code && length == STOCK_SHADER_SIZE
      && utils::hash::ComputeCRC32(static_cast<const uint8_t*>(code), length) == STOCK_SHADER_CRC) {
    const uint32_t tag = 1;
    if (SUCCEEDED((*shader)->SetPrivateData(STOCK_SHADER_TAG, sizeof(tag), &tag))
        && !stock_shader_seen.exchange(true)) {
      reshade::log::message(reshade::log::level::info, "Dalamud HDR: recognized the stock pixel shader");
    }
  }
  return result;
}

static void STDMETHODCALLTYPE CopyOverlayTexture(ID3D11DeviceContext* context, ID3D11Resource* destination,
                                                 UINT destination_subresource, UINT x, UINT y, UINT z,
                                                 ID3D11Resource* source, UINT source_subresource, const D3D11_BOX* box) {
  copy_subresource_region(context, destination, destination_subresource, x, y, z, source, source_subresource, box);
  if (context == overlay.context && destination && source_subresource == 0
      && (overlay.color_space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
          || overlay.color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
      && overlay.back_buffer == reinterpret_cast<uint64_t>(source)) {
    // Dalamud's viewport texture API copies the HDR back buffer before drawing its UI.
    const uint32_t tag = 1;
    destination->SetPrivateData(HDR_COPY_TAG, sizeof(tag), &tag);
  }
}

static DXGI_COLOR_SPACE_TYPE GetColorSpace(IDXGISwapChain* chain, DXGI_COLOR_SPACE_TYPE fallback = DXGI_COLOR_SPACE_CUSTOM) {
  if (!chain) return DXGI_COLOR_SPACE_CUSTOM;
  DXGI_COLOR_SPACE_TYPE color_space = {};
  UINT size = sizeof(color_space);
  const HRESULT result = chain->GetPrivateData(SWAPCHAIN_COLOR_SPACE, &size, &color_space);
  if (result == DXGI_ERROR_NOT_FOUND) return fallback;
  if (FAILED(result) || size != sizeof(color_space)) return DXGI_COLOR_SPACE_CUSTOM;
  return color_space;
}

static bool HasTag(ID3D11DeviceChild* object, const GUID& key) {
  uint32_t tag = 0;
  UINT size = sizeof(tag);
  return SUCCEEDED(object->GetPrivateData(key, &size, &tag)) && size == sizeof(tag) && tag == 1;
}

static void STDMETHODCALLTYPE BindOverlayTexture(ID3D11DeviceContext* context, UINT start, UINT count,
                                                 ID3D11ShaderResourceView* const* views) {
  // Dalamud binds one t0 per ImGui command and restores all PS resources at the end of the pass.
  if (context == overlay.context && overlay.color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 && start == 0
      && (count == D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT || (count == 1 && views && !views[0]))) {
    overlay.resources->hdr10.Finish(context);
  }
  if (context != overlay.context || start != 0 || count != 1 || !views || !views[0]) {
    set_shader_resources(context, start, count, views);
    return;
  }

  auto* resources = overlay.resources;
  ComPtr<ID3D11PixelShader> shader;
  context->PSGetShader(&shader, nullptr, nullptr);
  auto& hdr10 = resources->hdr10;
  const bool corrected = shader.Get() == hdr10.pq_input.Get()
                         || shader.Get() == resources->srgb_input.Get()
                         || shader.Get() == resources->linear_input.Get();
  if (!shader || (!corrected && !HasTag(shader.Get(), STOCK_SHADER_TAG))) {
    set_shader_resources(context, start, count, views);
    return;
  }

  ComPtr<ID3D11RenderTargetView> target;
  context->OMGetRenderTargets(1, &target, nullptr);
  D3D11_RENDER_TARGET_VIEW_DESC target_desc = {};
  if (target) {
    target->GetDesc(&target_desc);
  }
  const bool pq = overlay.color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                  && target_desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
  if (!pq && target_desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
    set_shader_resources(context, start, count, views);
    return;
  }

  ComPtr<ID3D11Resource> resource;
  target->GetResource(&resource);
  const bool layer = hdr10.output && target.Get() == hdr10.layer_target.Get();
  const bool main = layer || reinterpret_cast<uint64_t>(resource.Get()) == overlay.back_buffer;
  if (pq) {
    if (!main || !hdr10.Begin(context, target.Get())) {
      set_shader_resources(context, start, count, views);
      return;
    }
  } else if (main) {
    if (!layer && overlay.color_space != DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
      set_shader_resources(context, start, count, views);
      return;
    }
  } else {
    // Detached viewports use premultiplied composition surfaces. Leave unrelated FP16 targets alone.
    ComPtr<IDXGISurface> surface;
    ComPtr<IDXGISwapChain1> chain;
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    HWND window = nullptr;
    if (FAILED(resource.As(&surface)) || FAILED(surface->GetParent(IID_PPV_ARGS(&chain)))
        || SUCCEEDED(chain->GetHwnd(&window)) || FAILED(chain->GetDesc1(&desc))
        || desc.Format != target_desc.Format || desc.AlphaMode != DXGI_ALPHA_MODE_PREMULTIPLIED
        || GetColorSpace(chain.Get(), DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) != DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
      set_shader_resources(context, start, count, views);
      return;
    }
  }

  auto* replacement = resources->srgb_input.Get();
  bool viewport_copy = false;
  D3D11_SHADER_RESOURCE_VIEW_DESC input = {};
  views[0]->GetDesc(&input);
  switch (input.Format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
      replacement = resources->linear_input.Get();
      break;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: {
      ComPtr<ID3D11Resource> texture;
      views[0]->GetResource(&texture);
      auto* decoder = (input.Format == DXGI_FORMAT_R10G10B10A2_UNORM
                           ? hdr10.pq_input.Get()
                           : resources->linear_input.Get());
      if (decoder && HasTag(texture.Get(), HDR_COPY_TAG)) {
        viewport_copy = true;
        replacement = decoder;
      }
      break;
    }
    default:
      break;
  }

  // Viewport copies already carry absolute HDR brightness. Detached windows use neutral SDR white.
  auto* white = (main && !viewport_copy ? resources->main_white.Get() : resources->detached_white.Get());
  if (shader.Get() != replacement) {
    context->PSSetShader(replacement, nullptr, 0);
  }
  ID3D11ShaderResourceView* bindings[] = {views[0], white};
  set_shader_resources(context, 0, 2, bindings);

  const unsigned flag = (main ? 1u : 2u);
  if (!(logged_targets.load(std::memory_order_relaxed) & flag) && !(logged_targets.fetch_or(flag) & flag)) {
    reshade::log::message(reshade::log::level::info, main
                                                         ? "Dalamud HDR: corrected the main HDR overlay"
                                                         : "Dalamud HDR: corrected a detached composition overlay at neutral SDR white");
  }
  if (viewport_copy && !(logged_targets.load(std::memory_order_relaxed) & 4u)
      && !(logged_targets.fetch_or(4u) & 4u)) {
    reshade::log::message(reshade::log::level::info, "Dalamud HDR: preserved HDR colors in a viewport capture texture");
  }
}

static void OnInitDevice(reshade::api::device* device) {
  if (device->get_api() != reshade::api::device_api::d3d11) return;
  auto* native = reinterpret_cast<ID3D11Device*>(device->get_native());
  std::call_once(create_hook_once, [native] {
    if (!InstallHook(native, CREATE_PIXEL_SHADER_SLOT, TagStockShader, &create_pixel_shader)) {
      reshade::log::message(reshade::log::level::error, "Dalamud HDR: could not install the shader creation hook");
    }
  });

  auto* resources = device->create_private_data<DeviceResources>();
  const float neutral_white = 1.f;
  const D3D11_SUBRESOURCE_DATA neutral_white_data = {.pSysMem = &neutral_white};
  D3D11_TEXTURE1D_DESC desc = {
      .Width = 1,
      .MipLevels = 1,
      .ArraySize = 1,
      .Format = DXGI_FORMAT_R32_FLOAT,
      .Usage = D3D11_USAGE_DEFAULT,
      .BindFlags = D3D11_BIND_SHADER_RESOURCE,
  };
  if (FAILED(native->CreatePixelShader(__dalamud_overlay_srgb.data(), __dalamud_overlay_srgb.size(), nullptr, &resources->srgb_input))
      || FAILED(native->CreatePixelShader(__dalamud_overlay_linear.data(), __dalamud_overlay_linear.size(), nullptr, &resources->linear_input))
      || FAILED(native->CreateTexture1D(&desc, nullptr, &resources->main_white_texture))
      || FAILED(native->CreateShaderResourceView(resources->main_white_texture.Get(), nullptr, &resources->main_white))) {
    reshade::log::message(reshade::log::level::error, "Dalamud HDR: could not create the overlay shaders and HDR white texture");
    return;
  }
  desc.Usage = D3D11_USAGE_IMMUTABLE;
  ComPtr<ID3D11Texture1D> detached_white_texture;
  if (FAILED(native->CreateTexture1D(&desc, &neutral_white_data, &detached_white_texture))
      || FAILED(native->CreateShaderResourceView(detached_white_texture.Get(), nullptr, &resources->detached_white))) {
    reshade::log::message(reshade::log::level::error, "Dalamud HDR: could not create the SDR white texture");
  }
}

static void OnDestroyDevice(reshade::api::device* device) {
  if (device->get_api() != reshade::api::device_api::d3d11) return;
  if (overlay.resources && overlay.resources == device->get_private_data<DeviceResources>()) {
    overlay = {};
  }
  device->destroy_private_data<DeviceResources>();
}

static void InstallContextHooks(ID3D11DeviceContext* context) {
  std::call_once(context_hook_once, [context] {
    if (!InstallHook(context, PS_SET_SHADER_RESOURCES_SLOT, BindOverlayTexture, &set_shader_resources)) {
      reshade::log::message(reshade::log::level::error, "Dalamud HDR: could not install the pixel shader resource hook");
    }
    if (!InstallHook(context, COPY_SUBRESOURCE_REGION_SLOT, CopyOverlayTexture, &copy_subresource_region)) {
      reshade::log::message(reshade::log::level::error, "Dalamud HDR: could not track viewport capture textures");
    }
  });
}

static void OnFinishPresent(reshade::api::command_queue*, reshade::api::swapchain* swapchain) {
  if (!overlay.context || swapchain->get_native() != overlay.swapchain) return;
  // Drop any unfinished pass before a possible resize.
  overlay.resources->hdr10.output.Reset();
  // Default Dalamud draws during native Present. Resolve the context methods after
  // ReShade releases its multithread lock, which can change the D3D11 entry points.
  InstallContextHooks(overlay.context);
  overlay = {};
}

}  // namespace internal

static void BeginPresent(reshade::api::command_list* cmd_list, reshade::api::swapchain* swapchain, uint64_t back_buffer, float ui_nits) {
  using namespace internal;
  if (!stock_shader_seen.load(std::memory_order_relaxed) || !back_buffer) return;
  auto* device = cmd_list->get_device();
  if (device->get_api() != reshade::api::device_api::d3d11) return;
  auto* resources = device->get_private_data<DeviceResources>();
  if (!resources || !resources->detached_white) return;

  auto* context = reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native());
  if (resources->applied_white_nits != ui_nits) {
    const float scale = ui_nits / 80.f;
    context->UpdateSubresource(resources->main_white_texture.Get(), 0, nullptr, &scale, sizeof(scale), 0);
    resources->applied_white_nits = ui_nits;
  }
  auto* native = reinterpret_cast<IDXGISwapChain*>(swapchain->get_native());
  overlay = {.context = context,
             .resources = resources,
             .back_buffer = back_buffer,
             .swapchain = swapchain->get_native(),
             .color_space = GetColorSpace(native)};
}

static bool Use(DWORD reason) {
  switch (reason) {
    case DLL_PROCESS_ATTACH:
      try {
        utils::minhook::Initialize();
      } catch (const std::exception& error) {
        reshade::log::message(reshade::log::level::error, error.what());
        return false;
      }
      reshade::register_event<reshade::addon_event::init_device>(internal::OnInitDevice);
      reshade::register_event<reshade::addon_event::destroy_device>(internal::OnDestroyDevice);
      reshade::register_event<reshade::addon_event::finish_present>(internal::OnFinishPresent);
      break;
    case DLL_PROCESS_DETACH:
      reshade::unregister_event<reshade::addon_event::finish_present>(internal::OnFinishPresent);
      reshade::unregister_event<reshade::addon_event::destroy_device>(internal::OnDestroyDevice);
      reshade::unregister_event<reshade::addon_event::init_device>(internal::OnInitDevice);
      try {
        utils::minhook::Uninitialize();
      } catch (const std::exception& error) {
        reshade::log::message(reshade::log::level::error, error.what());
        return false;
      }
      break;
  }
  return true;
}

}  // namespace renodx::games::ffxiv::dalamud
