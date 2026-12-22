// [fov] soft edges: DCS's picture sits in a larger black frame, and its own pixels fade to black
// towards each of its edges. The output is a factor the picture is multiplied by (blending).
cbuffer Smear : register(b1)
{
    float4 rect;   // DCS's picture in the frame: x0, y0, x1, y1 (pixels)
    float4 band;   // the fade's width inside each edge: left, right, top, bottom (pixels)
};

float4 main(float4 pos : SV_Position) : SV_Target
{
    float2 q = pos.xy;
    float4 d = float4(q.x - rect.x, rect.z - q.x, q.y - rect.y, rect.w - q.y);  // to each edge
    float4 k = saturate(d / max(band, 1e-3));
    k = k * (2 - k);  // rises straight from the edge, eases into the full picture
    float f = min(min(k.x, k.y), min(k.z, k.w));
    return float4(f, f, f, 1);
}
