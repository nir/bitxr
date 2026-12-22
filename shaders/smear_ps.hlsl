// [fov] soft edges: DCS's picture sits in a larger black frame, and each of its edges has a
// narrow band past it showing the last strip of the picture, as wide as the band, shifted
// outwards (not mirrored, so it moves as the picture does), blurred, and fading to black.
// Only the bands are drawn (scissor rects), from small soft copies of the four strips
// (smear_soft_ps.hlsl). Stretching the edge's own pixels instead made streaks.
cbuffer Smear : register(b1)
{
    float4 rect;   // DCS's picture in the frame: x0, y0, x1, y1 (pixels)
    float4 band;   // the band's width past each edge: left, right, top, bottom (pixels)
    float4 depth;  // how far into the picture each strip goes: left, right, top, bottom (pixels)
};
Texture2D<float4> top : register(t0);
Texture2D<float4> bottom : register(t1);
Texture2D<float4> left : register(t2);
Texture2D<float4> right : register(t3);
SamplerState lin : register(s0);

float4 main(float4 pos : SV_Position) : SV_Target
{
    float2 q = pos.xy;
    bool before = q.x < rect.x, above = q.y < rect.y;
    // How far across the band, past a side edge and past the top or bottom: 0 at the edge, 1 at the end.
    float kx = max(rect.x - q.x, q.x - rect.z) / max(before ? band.x : band.y, 1e-3);
    float ky = max(rect.y - q.y, q.y - rect.w) / max(above ? band.z : band.w, 1e-3);
    float k = max(kx, ky);
    if (k >= 1) return float4(0, 0, 0, 1);
    float2 size = rect.zw - rect.xy;
    float2 p = clamp(q - rect.xy, 0, size);  // the nearest point of the picture
    float3 c;
    if (ky >= kx) {  // past the top or bottom: that strip, shifted by the band's width
        if (above) c = top.SampleLevel(lin, float2(p.x / size.x, (q.y + band.z - rect.y) / depth.z), 0).rgb;
        else c = bottom.SampleLevel(lin, float2(p.x / size.x, (q.y - band.w - rect.w + depth.w) / depth.w), 0).rgb;
    } else {
        if (before) c = left.SampleLevel(lin, float2((q.x + band.x - rect.x) / depth.x, p.y / size.y), 0).rgb;
        else c = right.SampleLevel(lin, float2((q.x - band.y - rect.z + depth.y) / depth.y, p.y / size.y), 0).rgb;
    }
    return float4(c * (1 - smoothstep(0, 1, saturate(k))), 1);
}
