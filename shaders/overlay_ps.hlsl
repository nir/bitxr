// Debug overlay: tints the output by the VRS rate of the tile each pixel came
// from. Drawn with alpha blending over the final image at dstRect.
//   srcRect.zw = the app's per-eye render size (what the mask was built for)
#include "common.hlsli"

Texture2D<uint> mask : register(t0);

float4 main(float4 pos : SV_Position) : SV_Target
{
    float2 local = pos.xy - dstRect.xy;
    float2 srcPix = local * (srcRect.zw / dstRect.zw);
    int2 tile = int2(srcPix / 16.0);
    uint rate = mask.Load(int3(tile, 0));

    // Border mode (with the SSAO mask: full rate, 2x2, 4x4): a blue line on
    // the inner side of every edge where the rate gets coarser, about 0.15% of
    // the image width (5 px at 3328).
    if (border > 0.5) {
        if (rate >= 6) return float4(0, 0, 0, 0);
        float lw = max(2.0, srcRect.z * 0.0015);
        float2 inTile = srcPix - tile * 16.0;
        int2 size;
        mask.GetDimensions(size.x, size.y);
        bool edge = false;
        if (inTile.x < lw && tile.x > 0) edge = edge || mask.Load(int3(tile + int2(-1, 0), 0)) > rate;
        if (inTile.x >= 16.0 - lw && tile.x < size.x - 1) edge = edge || mask.Load(int3(tile + int2(1, 0), 0)) > rate;
        if (inTile.y < lw && tile.y > 0) edge = edge || mask.Load(int3(tile + int2(0, -1), 0)) > rate;
        if (inTile.y >= 16.0 - lw && tile.y < size.y - 1) edge = edge || mask.Load(int3(tile + int2(0, 1), 0)) > rate;
        // As the app's adaptive badge: border 1 blue (normal), 2 orange (stepped
        // down, performance), 3 grey (stage 2, SSAO off).
        float3 col = border > 2.5 ? float3(0.6, 0.6, 0.6)
                   : border > 1.5 ? float3(1.0, 0.55, 0.1) : float3(0.1, 0.45, 1.0);
        return edge ? float4(col, 1.0) : float4(0, 0, 0, 0);
    }

    // 0 1x1 clear, 1 2x1 blue, 2 1x2 green, 3 2x2 yellow, 4 4x2 / 5 2x4 and 6 4x4 orange.
    // w = opacity relative to the configured alpha (4x rates a little stronger).
    static const float4 colors[7] = {
        float4(0, 0, 0, 0),
        float4(0.1, 0.3, 1.0, 1.0),
        float4(0.1, 0.9, 0.2, 1.0),
        float4(1.0, 0.9, 0.1, 1.0),
        float4(1.0, 0.5, 0.0, 1.25),
        float4(1.0, 0.5, 0.0, 1.25),
        float4(1.0, 0.5, 0.0, 1.5),
    };
    float4 c = colors[min(rate, 6u)];
    return float4(c.rgb, saturate(c.w * alpha));
}
