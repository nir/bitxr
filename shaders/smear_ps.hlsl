// [fov] soft edges: DCS's picture sits in a larger black frame, and past each of its edges the
// colour along that edge, heavily blurred, is stretched outwards, fading to black across a
// narrow band. Only the band is drawn (scissor rects), from a short blurred line of each
// edge's row of pixels (smear_line_ps.hlsl). Blurred from the edge on: a pattern merely
// stretched outwards catches the eye as it moves.
cbuffer Smear : register(b1)
{
    float4 rect;  // DCS's picture in the frame: x0, y0, x1, y1 (pixels)
    float4 band;  // the band's width past each edge: left, right, top, bottom (pixels)
};
// The edges, blurred, each a line along u.
Texture2D<float4> top : register(t0);
Texture2D<float4> bottom : register(t1);
Texture2D<float4> left : register(t2);
Texture2D<float4> right : register(t3);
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
    float2 h = float2(uv.x, 0.5);
    float3 c;
    if (ky >= kx) {
        c = above ? top.SampleLevel(lin, h, 0).rgb : bottom.SampleLevel(lin, h, 0).rgb;
    } else {
        float2 a = float2(uv.y, 0.5);
        c = before ? left.SampleLevel(lin, a, 0).rgb : right.SampleLevel(lin, a, 0).rgb;
    }
    return float4(c * (1 - smoothstep(0, 1, saturate(k))), 1);
}
