// [fov] soft edges: one strip of DCS's picture along an edge, shrunk into a small soft copy
// (smear_ps.hlsl), in two steps: to a quarter, then to a quarter of that with neighbours
// overlapping. Each step takes a few bilinear taps, spread evenly over an area of the source.
cbuffer Soft : register(b1)
{
    float4 to;  // the target's width and height (texels), the area's width in its texels, taps each way
};
Texture2D<float4> strip : register(t0);
SamplerState lin : register(s0);

float4 main(float4 pos : SV_Position) : SV_Target
{
    const int n = (int)to.w;
    float3 sum = 0;
    for (int j = 0; j < n; j++)
        for (int i = 0; i < n; i++)
            sum += strip.SampleLevel(lin, (pos.xy + ((float2(i, j) + 0.5) / n - 0.5) * to.z) / to.xy, 0).rgb;
    return float4(sum / (n * n), 1);
}
