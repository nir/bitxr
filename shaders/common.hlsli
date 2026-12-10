// Shared constants for bitxr's passes (only the VRS debug overlay now).
cbuffer Params : register(b0)
{
    float4 srcRect;     // source image rect in texels: x, y, width, height
    float4 dstRect;     // destination rect in the current render target: x, y, width, height
    float2 srcTexSize;  // unused
    float  alpha;       // overlay tint opacity
    float  border;      // overlay: 1 = only the soft mask's borders, as blue lines; 2 = orange; 3 = grey
};
