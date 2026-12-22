// [fov] soft edges: DCS's picture sits in a larger black frame, and past each of its edges the
// colour at that edge is stretched outwards, fading to black across a narrow band. Only the
// band is drawn (scissor rects), from two tiny strips per edge: the edge's own row of pixels,
// and a heavily blurred line of it (smear_line_ps.hlsl) that takes over across the first third.
cbuffer Smear : register(b1)
{
    float4 rect;  // DCS's picture in the frame: x0, y0, x1, y1 (pixels)
    float4 band;  // the band's width past each edge: left, right, top, bottom (pixels)
};
// The edges' rows of pixels: top and bottom (its width x 1), left and right (1 x its height).
Texture2D<float4> top : register(t0);
Texture2D<float4> bottom : register(t1);
Texture2D<float4> left : register(t2);
Texture2D<float4> right : register(t3);
// The same, blurred, each a line along u.
Texture2D<float4> topSoft : register(t4);
Texture2D<float4> bottomSoft : register(t5);
Texture2D<float4> leftSoft : register(t6);
Texture2D<float4> rightSoft : register(t7);
SamplerState lin : register(s0);

float4 main(float4 pos : SV_Position) : SV_Target
{
    float2 q = pos.xy;
    float2 uv = saturate((q - rect.xy) / (rect.zw - rect.xy));  // the nearest point of the picture
    bool before = q.x < rect.x, above = q.y < rect.y;
    // How far across the band, past a side edge and past the top or bottom: 0 at the edge, 1 at the end.
    float kx = max(rect.x - q.x, q.x - rect.z) / max(before ? band.x : band.y, 1e-3);
    float ky = max(rect.y - q.y, q.y - rect.w) / max(above ? band.z : band.w, 1e-3);
    float k = max(kx, ky);
    if (k >= 1) return float4(0, 0, 0, 1);
    float2 h = float2(uv.x, 0.5), v = float2(0.5, uv.y);
    float3 sharp, soft;
    if (ky >= kx) {
        sharp = above ? top.SampleLevel(lin, h, 0).rgb : bottom.SampleLevel(lin, h, 0).rgb;
        soft = above ? topSoft.SampleLevel(lin, h, 0).rgb : bottomSoft.SampleLevel(lin, h, 0).rgb;
    } else {
        sharp = before ? left.SampleLevel(lin, v, 0).rgb : right.SampleLevel(lin, v, 0).rgb;
        float2 a = float2(uv.y, 0.5);
        soft = before ? leftSoft.SampleLevel(lin, a, 0).rgb : rightSoft.SampleLevel(lin, a, 0).rgb;
    }
    float3 c = lerp(sharp, soft, saturate(k * 3));
    return float4(c * (1 - smoothstep(0, 1, saturate(k))), 1);
}
