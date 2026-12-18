#include "../../shaders/color/pq.hlsl"
#include "../../shaders/color/rgb.hlsl"

Texture2D<float4> scene : register(t0);
Texture2D<float4> ui : register(t1);

float4 main(float4 position : SV_Position) : SV_Target {
  int3 pixel = int3(position.xy, 0);
  float4 background = scene.Load(pixel);
  float4 layer = ui.Load(pixel);
  if (layer.a == 0.f) return background;

  // The ImGui blend state already accumulated premultiplied scRGB in the layer.
  float3 blended = renodx::color::pq::Decode(background.rgb, 80.f) * (1.f - layer.a)
                  + renodx::color::bt2020::from::BT709(layer.rgb);
  return float4(renodx::color::pq::EncodeSafe(blended, 80.f), background.a);
}
