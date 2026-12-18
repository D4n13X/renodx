#include "../../shaders/color/srgb.hlsl"

#ifdef DALAMUD_PQ_TEXTURE
#include "../../shaders/color/pq.hlsl"
#include "../../shaders/color/rgb.hlsl"
#endif

Texture2D<float4> ui_texture : register(t0);
Texture1D<float> paper_white : register(t1);
SamplerState ui_sampler : register(s0);

float4 main(float4 position : SV_Position, float4 color : COLOR0, float2 uv : TEXCOORD0) : SV_Target {
  float4 texel = ui_texture.Sample(ui_sampler, uv);
#ifdef DALAMUD_PQ_TEXTURE
  texel.rgb = renodx::color::bt709::from::BT2020(renodx::color::pq::Decode(texel.rgb, 80.f));
#elif !DALAMUD_LINEAR_TEXTURE
  texel.rgb = renodx::color::srgb::DecodeSafe(texel.rgb);
#endif
  float3 rgb = renodx::color::srgb::DecodeSafe(color.rgb) * texel.rgb;
  return float4(rgb * paper_white.Load(int2(0, 0)), color.a * texel.a);
}
