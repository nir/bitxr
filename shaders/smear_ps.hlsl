// [fov] smear_deg: DCS's picture sits in the middle of a frame covering the headset's whole
// view. Past its edges the picture is mirrored back across each edge (in degrees, side by
// side), blurred through its mipmaps and fading to black over smear_deg degrees. The blur
// starts smear_inside_px pixels inside the edge and grows evenly from smear_blur to
// smear_blur_end, as in the headset setup. Drawn only over the border, by scissor rects.
cbuffer Smear : register(b1)
{
    float4 full;   // the frame's view as tangents: left, right, up, down
    float4 rect;   // DCS's picture in the frame: x0, y0, x1, y1 (pixels)
    float4 size;   // the frame's width, height; 1 for colour only
    float4 smear;  // degrees, pixels inside, blur at the start, blur at the end (0..1)
};
Texture2D<float4> pic : register(t0);  // DCS's picture, with mipmaps
SamplerState lin : register(s0);

float2 tanAt(float2 q)
{
    float2 uv = q / size.xy;
    return float2(lerp(full.x, full.y, uv.x), lerp(full.z, full.w, uv.y));
}

float2 pixAt(float2 t)
{
    return float2((t.x - full.x) / (full.y - full.x), (full.z - t.y) / (full.z - full.w)) * size.xy;
}

float4 main(float4 pos : SV_Position) : SV_Target
{
    float2 q = pos.xy;
    float2 t = tanAt(q);
    float2 ad = degrees(atan(t));
    float2 tl = tanAt(rect.xy), br = tanAt(rect.zw);
    float4 ed = degrees(atan(float4(tl.x, br.x, tl.y, br.y)));  // the picture's edges: left, right, up, down
    float degPx = degrees((full.y - full.x) / size.x / (1 + t.x * t.x));  // one pixel, in degrees
    float inside = min(min(q.x - rect.x, rect.z - q.x), min(q.y - rect.y, rect.w - q.y));
    float s0 = -smear.y * degPx;  // where the blur starts (degrees from the edge)
    float span = max(smear.x - s0, 1e-4);
    float2 am = ad;
    if (ad.x > ed.y) am.x = 2 * ed.y - ad.x;
    if (ad.x < ed.x) am.x = 2 * ed.x - ad.x;
    if (ad.y > ed.z) am.y = 2 * ed.z - ad.y;
    if (ad.y < ed.w) am.y = 2 * ed.w - ad.y;
    float past = max(abs(am.x - ad.x), abs(am.y - ad.y)) * 0.5;  // degrees past the edge
    float s;
    if (inside >= 0) {
        if (inside >= smear.y + 0.5) discard;
        s = -inside * degPx;
    } else {
        if (past >= smear.x) return float4(0, 0, 0, 1);
        s = past;
    }
    float lod = log2(1 + 128 * lerp(smear.z, smear.w, saturate((s - s0) / span)));
    if (size.z > 0.5 && inside < 0) {
        // Colour only: the nearest point on the edge, ever more blurred over the first third
        // of the smear (from where the picture's own blur left off), so it joins without a seam.
        am = clamp(ad, float2(ed.x, ed.w), float2(ed.y, ed.z));
        lod = lerp(lod, max(lod, log2(48.0)), saturate(past / (smear.x / 3)));
    }
    float2 uv = (pixAt(tan(radians(am))) - rect.xy) / (rect.zw - rect.xy);
    float3 c = pic.SampleLevel(lin, uv, lod).rgb;
    if (inside >= 0) {
        float3 sharp = pic.SampleLevel(lin, uv, 0).rgb;
        return float4(lerp(c, sharp, smoothstep(smear.y - 0.5, smear.y + 0.5, inside)), 1);
    }
    return float4(c * (1 - smoothstep(0, 1, past / smear.x)), 1);
}
