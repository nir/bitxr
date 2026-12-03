// Pass 2: contrast-adaptive sharpening on the upscaled image.
//
// Reads the intermediate texture (destination-sized, origin at 0,0) and writes
// into the runtime swapchain at dstRect. Sharpening strength is reduced where
// local contrast is already high, to avoid halos and clipping.
#include "common.hlsli"

Texture2D<float4> mid : register(t0);

float4 main(float4 pos : SV_Position) : SV_Target
{
    int2 p = int2(pos.xy - dstRect.xy);
    int2 last = int2(dstRect.zw) - 1;

    float4 c = mid.Load(int3(p, 0));
    float3 n = mid.Load(int3(int2(p.x, max(p.y - 1, 0)), 0)).rgb;
    float3 s = mid.Load(int3(int2(p.x, min(p.y + 1, last.y)), 0)).rgb;
    float3 w = mid.Load(int3(int2(max(p.x - 1, 0), p.y), 0)).rgb;
    float3 e = mid.Load(int3(int2(min(p.x + 1, last.x), p.y), 0)).rgb;

    float3 mn = min(c.rgb, min(min(n, s), min(w, e)));
    float3 mx = max(c.rgb, max(max(n, s), max(w, e)));

    // How much headroom there is before clipping, relative to the local peak.
    float3 amp = sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 1e-5)));
    float peak = -1.0 / lerp(8.0, 5.0, saturate(sharpness));
    float3 wt = amp * peak;

    float3 r = (c.rgb + (n + s + w + e) * wt) / (1.0 + 4.0 * wt);
    return float4(saturate(r), c.a);
}
