// Shared constants for the upscale passes.
cbuffer Params : register(b0)
{
    float4 srcRect;     // source image rect in texels: x, y, width, height
    float4 dstRect;     // destination rect in the current render target: x, y, width, height
    float2 srcTexSize;  // full source texture size in texels
    float  sharpness;   // 0..1
    float  pad0;
};
