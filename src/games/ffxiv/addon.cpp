/*
 * Copyright (C) 2024 Ersh
 * SPDX-License-Identifier: MIT
 */

#define ImTextureID ImU64

#define DEBUG_LEVEL_0

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <vector>

#include <deps/imgui/imgui.h>
#include <include/reshade.hpp>

#include <embed/shaders.h>

#include "../../mods/shader.hpp"
#include "../../mods/swapchain.hpp"
#include "../../utils/data.hpp"
#include "../../utils/resource.hpp"
#include "../../utils/settings.hpp"
#include "../../utils/swapchain.hpp"
#include "./dalamud_overlay.hpp"
#include "./shared.h"

ShaderInjectData shader_injection;

static bool track_next_copy = false;

bool saturate_on_replace(reshade::api::command_list* cmd_list) {
  track_next_copy = true;
  return true;
}

bool copy_on_replace(reshade::api::command_list* cmd_list) {
  if (track_next_copy) {
    ++shader_injection.copyTracker;
  }
  return true;
}

namespace {

namespace dalamud = renodx::games::ffxiv::dalamud;

renodx::utils::settings::Setting* output_mode_setting = nullptr;
float active_output_mode = 0.f;
float reshade_before_ui = 0.f;
bool dalamud_overlay_active = false;

renodx::mods::shader::CustomShaders custom_shaders = {
    CustomShaderEntry(0x27EBC404),
    CustomShaderEntry(0x1F264D17), //new LUT permutation, added with 7.2
    CustomShaderEntryCallback(0xF8F57F0A, &saturate_on_replace),
    CustomShaderEntry(0x85E777EF),
    CustomShaderEntry(0xFE5B6B3E),  // BloomPass1 vs
    // CustomShaderEntry(0xBF06786C), // BloomPass1 ps
    CustomShaderEntry(0x9B242D09),  // BloomPass2 vs
    // CustomShaderEntry(0x5E42F039), // BloomPass2 ps
    CustomShaderEntry(0xCDC56365),                            // Vignette
    CustomShaderEntryCallback(0x6CFFD968, &copy_on_replace),  // Copy
    CustomShaderEntryCallback(0xB0CE42B9, &copy_on_replace),  // Copy
    CustomShaderEntry(0xF6E81A1B)};                           // FullscreenGammaCorrection

renodx::utils::settings::Settings settings = {
    output_mode_setting = new renodx::utils::settings::Setting{
        .key = "outputMode",
        .value_type = renodx::utils::settings::SettingValueType::INTEGER,
        .default_value = 1.f,
        .can_reset = false,
        .label = "Presentation Output",
        .section = "Tone Mapping",
        .tooltip = "Selects the presentation format used after restarting the game.",
        .labels = {"scRGB (FP16)", "HDR10 (10-bit PQ)"},
        .parse = [](float value) { return value >= 0.5f ? 1.f : 0.f; },
    },
    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::TEXT,
        .label = "Restart the game to apply the presentation output change.",
        .section = "Tone Mapping",
        .tint = 0xFF5F5F,
        .is_visible = []() { return output_mode_setting->GetValue() != active_output_mode; },
        .is_sticky = true,
    },
    new renodx::utils::settings::Setting{
        .key = "reshadeBeforeUi",
        .binding = &reshade_before_ui,
        .value_type = renodx::utils::settings::SettingValueType::BOOLEAN,
        .default_value = 0.f,
        .label = "ReShade Before UI",
        .section = "Tone Mapping",
        .tooltip = "Apply ReShade effects to the scene before drawing the game UI.",
        .is_global = true,
        .is_visible = []() { return active_output_mode < 0.5f; },
    },
    new renodx::utils::settings::Setting{
        .key = "toneMapType",
        .binding = &shader_injection.toneMapType,
        .value_type = renodx::utils::settings::SettingValueType::INTEGER,
        .default_value = 2.f,
        .can_reset = true,
        .label = "Tone Mapper",
        .section = "Tone Mapping",
        .tooltip = "Sets the tone mapper type",
        .labels = {"Vanilla", "None", "DICE"},
        .parse = [](float value) { return std::fmin(std::fmax(value, 0.f), 2.f); },
    },
    new renodx::utils::settings::Setting{
        .key = "toneMapPeakNits",
        .binding = &shader_injection.toneMapPeakNits,
        .default_value = 1000.f,
        .can_reset = false,
        .label = "Peak Brightness",
        .section = "Tone Mapping",
        .tooltip = "Sets the value of peak white in nits",
        .min = 48.f,
        .max = 4000.f,
        .is_enabled = []() { return shader_injection.toneMapType > 0; },
    },
    new renodx::utils::settings::Setting{
        .key = "toneMapGameNits",
        .binding = &shader_injection.toneMapGameNits,
        .default_value = 203.f,
        .label = "Game Brightness",
        .section = "Tone Mapping",
        .tooltip = "Sets the value of 100% white in nits",
        .min = 48.f,
        .max = 500.f,
    },
    new renodx::utils::settings::Setting{
        .key = "toneMapUINits",
        .binding = &shader_injection.toneMapUINits,
        .default_value = 203.f,
        .label = "UI Brightness",
        .section = "Tone Mapping",
        .tooltip = "Sets the brightness of UI and HUD elements in nits",
        .min = 48.f,
        .max = 500.f,
    },
    new renodx::utils::settings::Setting{
        .key = "diceShoulderStart",
        .binding = &shader_injection.diceShoulderStart,
        .default_value = 0.33f,
        .label = "DICE Shoulder Start",
        .section = "Tone Mapping",
        .tooltip = "Determines where the highlights curve (shoulder) starts in the DICE tonemapper.",
        .max = 1.f,
        .format = "%.2f",
        .is_enabled = []() { return shader_injection.toneMapType == 2; },
    },
    new renodx::utils::settings::Setting{
        .key = "colorGradeExposure",
        .binding = &shader_injection.colorGradeExposure,
        .default_value = 1.f,
        .label = "Exposure",
        .section = "Color Grading",
        .max = 10.f,
        .format = "%.2f",
        .is_enabled = []() { return shader_injection.toneMapType > 1; },
    },
    new renodx::utils::settings::Setting{
        .key = "colorGradeHighlights",
        .binding = &shader_injection.colorGradeHighlights,
        .default_value = 55.f,
        .label = "Highlights",
        .section = "Color Grading",
        .max = 100.f,
        .is_enabled = []() { return shader_injection.toneMapType > 1; },
        .parse = [](float value) { return value * 0.02f; },
    },
    new renodx::utils::settings::Setting{
        .key = "colorGradeShadows",
        .binding = &shader_injection.colorGradeShadows,
        .default_value = 50.f,
        .label = "Shadows",
        .section = "Color Grading",
        .max = 100.f,
        .is_enabled = []() { return shader_injection.toneMapType > 1; },
        .parse = [](float value) { return value * 0.02f; },
    },
    new renodx::utils::settings::Setting{
        .key = "colorGradeContrast",
        .binding = &shader_injection.colorGradeContrast,
        .default_value = 55.f,
        .label = "Contrast",
        .section = "Color Grading",
        .max = 100.f,
        .is_enabled = []() { return shader_injection.toneMapType > 1; },
        .parse = [](float value) { return value * 0.02f; },
    },
    new renodx::utils::settings::Setting{
        .key = "colorGradeSaturation",
        .binding = &shader_injection.colorGradeSaturation,
        .default_value = 55.f,
        .label = "Saturation",
        .section = "Color Grading",
        .max = 100.f,
        .is_enabled = []() { return shader_injection.toneMapType > 1; },
        .parse = [](float value) { return value * 0.02f; },
    },
    new renodx::utils::settings::Setting{
        .key = "colorGradeBlowout",
        .binding = &shader_injection.colorGradeBlowout,
        .default_value = 55.f,
        .label = "Blowout",
        .section = "Color Grading",
        .tooltip = "Controls highlight desaturation due to overexposure.",
        .max = 100.f,
        .is_enabled = []() { return shader_injection.toneMapType > 1; },
        .parse = [](float value) { return value * 0.01f; },
    },
    new renodx::utils::settings::Setting{
        .key = "hueCorrectionStrength",
        .binding = &shader_injection.hueCorrectionStrength,
        .default_value = 50.f,
        .label = "Hue Correction",
        .section = "Color Grading",
        .tooltip = "Controls the strength of the hue correction.",
        .max = 100.f,
        .is_enabled = []() { return shader_injection.toneMapType > 1; },
        .parse = [](float value) { return value * 0.01f; },
    },
    new renodx::utils::settings::Setting{
        .key = "gamutExpansion",
        .binding = &shader_injection.gamutExpansion,
        .default_value = 20.f,
        .label = "Gamut Expansion",
        .section = "Color Grading",
        .tooltip = "Generates HDR colors (BT.2020) from bright saturated SDR (BT.709) ones.",
        .max = 100.f,
        .is_enabled = []() { return shader_injection.toneMapType > 1; },
        .parse = [](float value) { return value * 0.01f; },
    },
    new renodx::utils::settings::Setting{
        .key = "blackFloorOffset",
        .binding = &shader_injection.blackFloorOffset,
        .default_value = -0.02f,
        .label = "Black Floor Offset",
        .section = "Miscellaneous",
        .tooltip = "An offset to apply to the black floor value in the LUT shader. \nThe final value will not go negative so you can set this to the minimum value to ensure the black floor is never raised.\nUnfortunately, the parameter is often used to raise the overall brightness in darker scenes, so you might end up darkening the game too much at times.\nThe game often uses around 0.02 to slightly raise the brightness, so something like -0.02 is a rather safe conservative value to use.",
        .min = -0.1f,
        .max = 0.f,
        .format = "%.3f",
    },
    new renodx::utils::settings::Setting{
        .key = "bloomRadiusMult",
        .binding = &shader_injection.bloomRadiusMult,
        .default_value = 1.f,
        .label = "Bloom Radius Multiplier",
        .section = "Miscellaneous",
        .tooltip = "Controls the radius of the game's bloom.",
        .max = 1.f,
        .format = "%.2f",
    },
    new renodx::utils::settings::Setting{
        .key = "vignetteStrength",
        .binding = &shader_injection.vignetteStrength,
        .default_value = 100.f,
        .label = "Vignette Strength",
        .section = "Miscellaneous",
        .tooltip = "Controls the vignette strength, if enabled in the game options.",
        .max = 100.f,
        .parse = [](float value) { return value * 0.01f; },
    },
    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::TEXT,
        .label = "RenoDX by ShortFuse. FFXIV mod by Ersh with a lot of help from Pumbo.",
        .section = "About",
    },
    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::BUTTON,
        .label = "HDR Den Discord",
        .section = "About",
        .group = "button-line-1",
        .tint = 0x5865F2,
        .on_change = []() {
          renodx::utils::platform::LaunchURL("https://discord.gg/Z7kXxw5VDR");
        },
    },
    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::BUTTON,
        .label = "Ersh's Ko-Fi",
        .section = "About",
        .group = "button-line-1",
        .tint = 0xFF5F5F,
        .on_change = []() {
          renodx::utils::platform::LaunchURL("https://ko-fi.com/ershin");
        },
    },
    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::BUTTON,
        .label = "Pumbo's Ko-Fi",
        .section = "About",
        .group = "button-line-1",
        .tint = 0xFF5F5F,
        .on_change = []() {
          renodx::utils::platform::LaunchURL("https://buymeacoffee.com/realfiloppi");
        },
    },
    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::BUTTON,
        .label = "ShortFuse's Ko-Fi",
        .section = "About",
        .group = "button-line-1",
        .tint = 0xFF5F5F,
        .on_change = []() {
          renodx::utils::platform::LaunchURL("https://ko-fi.com/shortfuse");
        },
    },
};

void OnPresetOff() {
  renodx::utils::settings::UpdateSetting("toneMapType", 0.f);
  renodx::utils::settings::UpdateSetting("toneMapPeakNits", 203.f);
  renodx::utils::settings::UpdateSetting("toneMapGameNits", 203.f);
  renodx::utils::settings::UpdateSetting("toneMapUINits", 203.f);
  renodx::utils::settings::UpdateSetting("colorGradeExposure", 1.f);
  renodx::utils::settings::UpdateSetting("colorGradeHighlights", 50.f);
  renodx::utils::settings::UpdateSetting("colorGradeShadows", 50.f);
  renodx::utils::settings::UpdateSetting("colorGradeContrast", 50.f);
  renodx::utils::settings::UpdateSetting("colorGradeSaturation", 50.f);
  renodx::utils::settings::UpdateSetting("colorGradeBlowout", 0.f);
  renodx::utils::settings::UpdateSetting("hueCorrectionStrength", 0.f);
  renodx::utils::settings::UpdateSetting("gamutExpansion", 0.f);
  renodx::utils::settings::UpdateSetting("blackFloorOffset", 0.f);
  renodx::utils::settings::UpdateSetting("vignetteStrength", 100.f);
  renodx::utils::settings::UpdateSetting("bloomRadiusMult", 1.f);
}

}  // namespace

extern "C" __declspec(dllexport) constexpr const char* NAME = "RenoDX";
extern "C" __declspec(dllexport) constexpr const char* DESCRIPTION = "RenoDX for Final Fantasy XIV Online";

struct __declspec(uuid("60D3CA3B-45F0-484C-BA37-A90B8558B5C9")) DeviceData {
  reshade::api::pipeline final_pipeline = {};
  reshade::api::pipeline_layout final_layout = {};
  reshade::api::resource ui_effects_buffer = {};
  bool logged_pre_ui = false;
  bool logged_post_ui = false;
};

struct __declspec(uuid("3EC2A492-53CA-4B58-AEBE-42AB55649A06")) SwapchainData {
  std::vector<reshade::api::resource_view> swapchain_rtvs;
  reshade::api::resource final_texture = {};
  reshade::api::resource_view final_texture_view = {};
  reshade::api::sampler final_texture_sampler = {};
};

constexpr reshade::api::pipeline_layout PIPELINE_LAYOUT{0};

void OnInitDevice(reshade::api::device* device) {
  if (device->get_api() != reshade::api::device_api::d3d11) return;
  auto* data = device->create_private_data<DeviceData>();

  // create pipeline
  {
    std::vector<reshade::api::pipeline_subobject> subobjects;

    reshade::api::shader_desc vs_desc = {};
    vs_desc.code = __final_vertex_shader.data();
    vs_desc.code_size = __final_vertex_shader.size();
    subobjects.push_back({reshade::api::pipeline_subobject_type::vertex_shader, 1, &vs_desc});

    reshade::api::shader_desc ps_desc = {};
    ps_desc.code = __final_pixel_shader.data();
    ps_desc.code_size = __final_pixel_shader.size();
    subobjects.push_back({reshade::api::pipeline_subobject_type::pixel_shader, 1, &ps_desc});

    reshade::api::format format = reshade::api::format::r16g16b16a16_float;
    subobjects.push_back({reshade::api::pipeline_subobject_type::render_target_formats, 1, &format});

    uint32_t num_vertices = 3;
    subobjects.push_back({reshade::api::pipeline_subobject_type::max_vertex_count, 1, &num_vertices});

    auto topology = reshade::api::primitive_topology::triangle_list;
    subobjects.push_back({reshade::api::pipeline_subobject_type::primitive_topology, 1, &topology});

    reshade::api::blend_desc blend_state = {};
    subobjects.push_back({reshade::api::pipeline_subobject_type::blend_state, 1, &blend_state});

    reshade::api::rasterizer_desc rasterizer_state = {};
    rasterizer_state.cull_mode = reshade::api::cull_mode::none;
    subobjects.push_back({reshade::api::pipeline_subobject_type::rasterizer_state, 1, &rasterizer_state});

    reshade::api::depth_stencil_desc depth_stencil_state = {};
    depth_stencil_state.depth_enable = false;
    depth_stencil_state.depth_write_mask = false;
    depth_stencil_state.depth_func = reshade::api::compare_op::always;
    depth_stencil_state.stencil_enable = false;
    depth_stencil_state.front_stencil_read_mask = 0xFF;
    depth_stencil_state.front_stencil_write_mask = 0xFF;
    depth_stencil_state.front_stencil_func = depth_stencil_state.back_stencil_func;
    depth_stencil_state.front_stencil_fail_op = depth_stencil_state.back_stencil_fail_op;
    depth_stencil_state.front_stencil_depth_fail_op = depth_stencil_state.back_stencil_depth_fail_op;
    depth_stencil_state.front_stencil_pass_op = depth_stencil_state.back_stencil_pass_op;
    depth_stencil_state.back_stencil_read_mask = 0xFF;
    depth_stencil_state.back_stencil_write_mask = 0xFF;
    depth_stencil_state.back_stencil_func = reshade::api::compare_op::always;
    depth_stencil_state.back_stencil_fail_op = reshade::api::stencil_op::keep;
    depth_stencil_state.back_stencil_depth_fail_op = reshade::api::stencil_op::keep;
    depth_stencil_state.back_stencil_pass_op = reshade::api::stencil_op::keep;

    subobjects.push_back({reshade::api::pipeline_subobject_type::depth_stencil_state, 1, &depth_stencil_state});

    device->create_pipeline(PIPELINE_LAYOUT, static_cast<uint32_t>(subobjects.size()), subobjects.data(), &data->final_pipeline);
  }

  // create layout
  {
    reshade::api::pipeline_layout_param new_params;
    new_params.type = reshade::api::pipeline_layout_param_type::push_constants;
    new_params.push_constants.count = 1;
    new_params.push_constants.dx_register_index = 13;
    new_params.push_constants.visibility = reshade::api::shader_stage::vertex | reshade::api::shader_stage::pixel | reshade::api::shader_stage::compute;
    device->create_pipeline_layout(1, &new_params, &data->final_layout);
  }
}

void OnDestroyDevice(reshade::api::device* device) {
  if (device->get_api() != reshade::api::device_api::d3d11) return;
  auto* data = device->get_private_data<DeviceData>();
  if (data == nullptr) return;

  device->destroy_pipeline(data->final_pipeline);
  device->destroy_pipeline_layout(data->final_layout);

  device->destroy_private_data<DeviceData>();
}

void OnDestroySwapchain(reshade::api::swapchain* swapchain, bool resize) {
  auto* data = swapchain->get_private_data<SwapchainData>();
  if (data == nullptr) return;

  auto device = swapchain->get_device();
  if (auto* device_data = device->get_private_data<DeviceData>()) {
    device_data->ui_effects_buffer = {};
  }
  for (const auto& rtv : data->swapchain_rtvs) {
    if (rtv.handle != 0u) {
      device->destroy_resource_view(rtv);
    }
  }
  if (data->final_texture_sampler.handle != 0u) {
    device->destroy_sampler(data->final_texture_sampler);
  }
  if (data->final_texture_view.handle != 0u) {
    device->destroy_resource_view(data->final_texture_view);
  }
  if (data->final_texture.handle != 0u) {
    device->destroy_resource(data->final_texture);
  }
  swapchain->destroy_private_data<SwapchainData>();
}

void OnInitSwapchain(reshade::api::swapchain* swapchain, bool resize) {
  if (swapchain->get_device()->get_api() != reshade::api::device_api::d3d11) return;
  // Composition surfaces and ImGui tool windows do not contain the FFXIV scene.
  if (renodx::mods::swapchain::IsAuxiliaryWindow(swapchain->get_hwnd())) return;
  if (swapchain->get_private_data<SwapchainData>() != nullptr) return;

  const auto buffer_count = swapchain->get_back_buffer_count();
  if (buffer_count == 0) return;
  auto device = swapchain->get_device();
  auto* data = swapchain->create_private_data<SwapchainData>();
  data->swapchain_rtvs.reserve(buffer_count);

  for (uint32_t i = 0; i < buffer_count; ++i) {
    auto back_buffer_resource = swapchain->get_back_buffer(i);
    auto back_buffer_desc = device->get_resource_desc(back_buffer_resource);
    const reshade::api::resource_view_desc desc(
        reshade::api::resource_view_type::texture_2d,
        reshade::api::format_to_default_typed(back_buffer_desc.texture.format), 0, 1, 0, 1);
    if (!device->create_resource_view(back_buffer_resource, reshade::api::resource_usage::render_target,
                                      desc, &data->swapchain_rtvs.emplace_back())) {
      OnDestroySwapchain(swapchain, resize);
      return;
    }
  }

  // create copy target
  {
    auto back_buffer_resource = swapchain->get_back_buffer(0);
    auto back_buffer_desc = device->get_resource_desc(back_buffer_resource);
    reshade::api::resource_desc desc = {};
    desc.type = reshade::api::resource_type::texture_2d;
    desc.texture = {
        back_buffer_desc.texture.width,
        back_buffer_desc.texture.height,
        1,
        1,
        reshade::api::format_to_typeless(back_buffer_desc.texture.format),
        1,
    };
    desc.heap = reshade::api::memory_heap::gpu_only;
    desc.usage = reshade::api::resource_usage::copy_dest | reshade::api::resource_usage::shader_resource;
    desc.flags = reshade::api::resource_flags::none;
    if (!device->create_resource(desc, nullptr, reshade::api::resource_usage::shader_resource, &data->final_texture)
        || !device->create_resource_view(
            data->final_texture,
            reshade::api::resource_usage::shader_resource,
            reshade::api::resource_view_desc(reshade::api::format_to_default_typed(desc.texture.format)),
            &data->final_texture_view)
        || !device->create_sampler({}, &data->final_texture_sampler)) {
      OnDestroySwapchain(swapchain, resize);
    }
  }
}

namespace {

reshade::api::effect_runtime* FindMainRuntime(reshade::api::command_list* cmd_list,
                                             reshade::api::resource scene, void* window = nullptr) {
  auto* runtime_data = renodx::utils::data::Get<renodx::utils::swapchain::DeviceData>(cmd_list->get_device());
  if (runtime_data == nullptr) return nullptr;
  const std::shared_lock lock(runtime_data->mutex);
  for (auto* runtime : runtime_data->effect_runtimes) {
    auto* runtime_window = runtime->get_hwnd();
    if ((window == nullptr || runtime_window == window)
        && !renodx::mods::swapchain::IsAuxiliaryWindow(runtime_window)
        && runtime->get_current_back_buffer() == scene
        && runtime->get_command_queue()->get_immediate_command_list() == cmd_list) {
      return runtime;
    }
  }
  return nullptr;
}

void SubmitCleanCapture(reshade::api::command_list* cmd_list, reshade::api::resource scene, void* window) {
  // The optional capture driver owns the OBS transport and its GPU resources.
  const auto module = GetModuleHandleW(L"ffxiv-obs-clean-capture.addon64");
  if (module == nullptr) return;
  using SubmitScene = void(WINAPI*)(ID3D11DeviceContext*, ID3D11Resource*, HWND, float, BOOL);
  const auto submit = reinterpret_cast<SubmitScene>(GetProcAddress(module, "FFXIVSubmitCleanSceneV1"));
  if (submit != nullptr) {
    submit(reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native()),
           reinterpret_cast<ID3D11Resource*>(scene.handle), static_cast<HWND>(window),
           shader_injection.toneMapUINits, shader_injection.toneMapType == 0.f);
  }
}

bool OnBeforeUiDraw(reshade::api::command_list* cmd_list) {
  // Keep the original HUD shader and execute the effects before its draw.
  if (reshade_before_ui == 0.f) return false;
  auto* device = cmd_list->get_device();
  if (device->get_api() != reshade::api::device_api::d3d11) return false;
  auto* device_data = device->get_private_data<DeviceData>();
  if (device_data == nullptr || device_data->ui_effects_buffer.handle != 0u) return false;

  auto* context = reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native());
  if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return false;
  // Use the actually bound target, since other add-ons can change it without a bind event.
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> target;
  context->OMGetRenderTargets(1, &target, nullptr);
  if (!target) return false;
  const reshade::api::resource_view rtv{reinterpret_cast<uint64_t>(target.Get())};
  const auto resource = device->get_resource_from_view(rtv);
  if (!resource.handle) return false;

  auto* main_runtime = FindMainRuntime(cmd_list, resource);
  if (main_runtime == nullptr) return false;

  device_data->ui_effects_buffer = resource;
  if (!device_data->logged_pre_ui) {
    reshade::log::message(reshade::log::level::info, "FFXIV: rendering ReShade effects before the game UI");
    device_data->logged_pre_ui = true;
  }
  // The runtime captures/restores D3D11 state and renders at most once per frame.
  main_runtime->render_effects(cmd_list, rtv, rtv);
  SubmitCleanCapture(cmd_list, resource, main_runtime->get_hwnd());
  return false;
}

}  // namespace

// more or less the same as what reshade does to render its techniques
void OnPresent(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain, const reshade::api::rect* source_rect, const reshade::api::rect* dest_rect, uint32_t dirty_rect_count, const reshade::api::rect* dirty_rects) {
  auto* data = swapchain->get_private_data<SwapchainData>();
  if (data == nullptr) return;
  const auto back_buffer_index = swapchain->get_current_back_buffer_index();
  if (back_buffer_index >= data->swapchain_rtvs.size()) return;

  auto device = queue->get_device();
  auto cmd_list = queue->get_immediate_command_list();

  auto* device_data = device->get_private_data<DeviceData>();
  if (device_data == nullptr || device_data->final_pipeline.handle == 0 || device_data->final_layout.handle == 0) return;

  auto back_buffer_resource = swapchain->get_current_back_buffer();
  auto back_buffer_desc = device->get_resource_desc(back_buffer_resource);

  if (device_data->ui_effects_buffer != back_buffer_resource) {
    // Both UI placement modes use the same scene encoding. With UI exclusion
    // disabled, render after the HUD but before the final scRGB conversion.
    if (auto* main_runtime = FindMainRuntime(cmd_list, back_buffer_resource, swapchain->get_hwnd())) {
      if (reshade_before_ui == 0.f && !device_data->logged_post_ui) {
        reshade::log::message(reshade::log::level::info, "FFXIV: rendering ReShade effects after game UI before scRGB conversion");
        device_data->logged_post_ui = true;
      }
      main_runtime->render_effects(cmd_list, data->swapchain_rtvs[back_buffer_index], data->swapchain_rtvs[back_buffer_index]);
      if (reshade_before_ui != 0.f) {
        // A HUD-free frame can still be submitted to the clean capture driver.
        SubmitCleanCapture(cmd_list, back_buffer_resource, swapchain->get_hwnd());
      }
    }
  }
  if (device_data->ui_effects_buffer == back_buffer_resource) device_data->ui_effects_buffer = {};

  // copy backbuffer
  {
    const reshade::api::resource resources[2] = {back_buffer_resource, data->final_texture};
    const reshade::api::resource_usage state_old[2] = {reshade::api::resource_usage::render_target, reshade::api::resource_usage::shader_resource};
    const reshade::api::resource_usage state_new[2] = {reshade::api::resource_usage::copy_source, reshade::api::resource_usage::copy_dest};

    cmd_list->barrier(2, resources, state_old, state_new);
    cmd_list->copy_texture_region(back_buffer_resource, 0, nullptr, data->final_texture, 0, nullptr);
    cmd_list->barrier(2, resources, state_new, state_old);
  }

  cmd_list->bind_pipeline(reshade::api::pipeline_stage::all_graphics, device_data->final_pipeline);

  cmd_list->barrier(back_buffer_resource, reshade::api::resource_usage::shader_resource, reshade::api::resource_usage::render_target);

  reshade::api::render_pass_render_target_desc render_target = {};
  render_target.view = data->swapchain_rtvs[back_buffer_index];
  cmd_list->begin_render_pass(1, &render_target, nullptr);

  cmd_list->push_descriptors(reshade::api::shader_stage::all_graphics, PIPELINE_LAYOUT, 0, reshade::api::descriptor_table_update{{}, 0, 0, 1, reshade::api::descriptor_type::texture_shader_resource_view, &data->final_texture_view});
  cmd_list->push_descriptors(reshade::api::shader_stage::all_graphics, PIPELINE_LAYOUT, 0, reshade::api::descriptor_table_update{{}, 0, 0, 1, reshade::api::descriptor_type::sampler, &data->final_texture_sampler});

  // push the renodx settings
  cmd_list->push_constants(reshade::api::shader_stage::all_graphics, device_data->final_layout, 0, 0, sizeof(shader_injection) / 4, &shader_injection);

  const reshade::api::viewport viewport = {
      0.0f, 0.0f,
      static_cast<float>(back_buffer_desc.texture.width),
      static_cast<float>(back_buffer_desc.texture.height),
      0.0f, 1.0f};
  cmd_list->bind_viewports(0, 1, &viewport);

  cmd_list->draw(3, 1, 0, 0);
  cmd_list->end_render_pass();

  cmd_list->barrier(back_buffer_resource, reshade::api::resource_usage::render_target, reshade::api::resource_usage::shader_resource);
}

namespace {

// HDR10 renders into an FP16 clone. Add-ons that save the application's RTV
// and restore it before drawing the HUD would otherwise bypass the clone.
void OnBindHdr10Target(reshade::api::command_list* cmd_list, uint32_t count,
                       const reshade::api::resource_view* rtvs, reshade::api::resource_view) {
  using Microsoft::WRL::ComPtr;
  if (count != 1 || !rtvs || !rtvs[0].handle) return;
  reshade::api::resource_view clone = {};
  renodx::utils::resource::GetResourceViewInfo(rtvs[0], [&](const auto& info) {
    if (info.is_swap_chain && !info.is_clone && !info.destroyed && info.clone_enabled) {
      clone = info.clone;
    }
  });
  if (!clone.handle || clone.handle == rtvs[0].handle) return;
  auto* device = cmd_list->get_device();
  if (device->get_api() != reshade::api::device_api::d3d11) return;
  auto* context = reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native());
  if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;

  // An earlier callback may already have selected a different target.
  ComPtr<ID3D11RenderTargetView> target;
  ComPtr<ID3D11DepthStencilView> depth;
  context->OMGetRenderTargets(1, &target, &depth);
  if (reinterpret_cast<uint64_t>(target.Get()) != clone.handle) return;

  // ReShade stores its D3D11Device on the native device. Rebind through
  // the application context so observers see the actual target. The clone
  // itself has no clone, so the nested bind terminates here.
  constexpr GUID RESHADE_D3D11_DEVICE = {0x72299288, 0x2c68, 0x4ad8, {0x94, 0x5d, 0x2b, 0xfb, 0x5a, 0xa9, 0xc6, 0x09}};
  auto* native = reinterpret_cast<ID3D11Device*>(device->get_native());
  IUnknown* proxy = nullptr;
  UINT size = sizeof(proxy);
  if (FAILED(native->GetPrivateData(RESHADE_D3D11_DEVICE, &size, &proxy)) || size != sizeof(proxy) || !proxy) return;
  ComPtr<ID3D11Device> wrapped;
  if (FAILED(proxy->QueryInterface(IID_PPV_ARGS(&wrapped))) || wrapped.Get() == native) return;
  ComPtr<ID3D11DeviceContext> immediate;
  wrapped->GetImmediateContext(&immediate);
  immediate->OMSetRenderTargets(1, target.GetAddressOf(), depth.Get());
}

void OnInitHdr10Device(reshade::api::device* device) {
  if (device->get_api() != reshade::api::device_api::d3d11) return;
  // Register after the other add-ons have installed their target tracking.
  static std::once_flag once;
  std::call_once(once, [] {
    reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(OnBindHdr10Target);
  });
}

}  // namespace

void OnPresentStateReset(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain, const reshade::api::rect*,
                         const reshade::api::rect*, uint32_t, const reshade::api::rect*) {
  if (renodx::mods::swapchain::IsAuxiliaryWindow(swapchain->get_hwnd())) return;
  if (dalamud_overlay_active) {
    auto* cmd_list = queue->get_immediate_command_list();
    const auto back_buffer = swapchain->get_current_back_buffer();
    dalamud::BeginPresent(cmd_list, swapchain, back_buffer.handle, shader_injection.toneMapUINits);
  }
  track_next_copy = false;
  shader_injection.copyTracker = 0;
}

BOOL APIENTRY DllMain(HMODULE h_module, DWORD fdw_reason, LPVOID lpv_reserved) {
  switch (fdw_reason) {
    case DLL_PROCESS_ATTACH: {
      if (!reshade::register_addon(h_module)) {
        return FALSE;
      }

      renodx::utils::settings::Use(fdw_reason, &settings, &OnPresetOff);

      active_output_mode = output_mode_setting->GetValue();
      const bool use_hdr10 = active_output_mode >= 0.5f;
      shader_injection.swapChainOutputPreset = use_hdr10 ? 1.f : 2.f;

      renodx::mods::swapchain::SetUseHDR10(use_hdr10);
      // FFXIV presents to a game HWND. Let detached overlay surfaces keep their own DXGI flags.
      renodx::mods::swapchain::ignore_auxiliary_windows = true;
      if (use_hdr10) {
        renodx::mods::swapchain::use_resource_cloning = true;
        renodx::mods::swapchain::swapchain_proxy_compatibility_mode = false;
        renodx::mods::swapchain::expected_constant_buffer_index = 13;
        renodx::mods::swapchain::swap_chain_proxy_vertex_shader = __final_vertex_shader;
        renodx::mods::swapchain::swap_chain_proxy_pixel_shader = __final_pixel_shader;
      }
      renodx::mods::swapchain::Use(fdw_reason, use_hdr10 ? &shader_injection : nullptr);
      if (!use_hdr10) {
        // FFXIV's native HUD pixel shader permutations, observed in the pre-UI group.
        for (const uint32_t hash : {0xE66DAE4Eu, 0xF2F6BDE8u, 0xB0D428D9u, 0x6CA9BB69u, 0xE00FBAFDu}) {
          custom_shaders.emplace(hash, renodx::mods::shader::CreateCallbackShader(hash, {}, OnBeforeUiDraw));
        }
      }
      renodx::mods::shader::Use(fdw_reason, custom_shaders, &shader_injection);

      renodx::mods::swapchain::swap_chain_upgrade_targets.push_back({
          .old_format = reshade::api::format::r8g8b8a8_unorm,
          .new_format = reshade::api::format::r16g16b16a16_float,
      });

      //Only needed if Gamma Correction is active?????? (GammaCorrection != 50)
      renodx::mods::swapchain::swap_chain_upgrade_targets.push_back({
          .old_format = reshade::api::format::b8g8r8a8_unorm,
          .new_format = reshade::api::format::r16g16b16a16_float,
      });

      dalamud_overlay_active = dalamud::Use(fdw_reason);
      if (use_hdr10) {
        reshade::register_event<reshade::addon_event::init_device>(OnInitHdr10Device);
      } else {
        reshade::register_event<reshade::addon_event::init_device>(OnInitDevice);
        reshade::register_event<reshade::addon_event::destroy_device>(OnDestroyDevice);
        reshade::register_event<reshade::addon_event::init_swapchain>(OnInitSwapchain);
        reshade::register_event<reshade::addon_event::destroy_swapchain>(OnDestroySwapchain);
        reshade::register_event<reshade::addon_event::present>(OnPresent);
      }
      reshade::register_event<reshade::addon_event::present>(OnPresentStateReset);

      break;
    }
    case DLL_PROCESS_DETACH:
      if (dalamud_overlay_active) {
        dalamud::Use(fdw_reason);
      }
      if (active_output_mode >= 0.5f) {
        reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(OnBindHdr10Target);
        reshade::unregister_event<reshade::addon_event::init_device>(OnInitHdr10Device);
      } else {
        reshade::unregister_event<reshade::addon_event::init_device>(OnInitDevice);
        reshade::unregister_event<reshade::addon_event::destroy_device>(OnDestroyDevice);
        reshade::unregister_event<reshade::addon_event::init_swapchain>(OnInitSwapchain);
        reshade::unregister_event<reshade::addon_event::destroy_swapchain>(OnDestroySwapchain);
        reshade::unregister_event<reshade::addon_event::present>(OnPresent);
      }
      reshade::unregister_event<reshade::addon_event::present>(OnPresentStateReset);

      reshade::unregister_addon(h_module);
      break;
    default:
      break;
  }

  return TRUE;
}
