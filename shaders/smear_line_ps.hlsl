// [fov] soft edges: one edge's row of pixels, averaged down to a short line (smear_ps.hlsl).
// Each of the line's texels takes in two texels' length of the edge, so neighbours overlap.
cbuffer Line : register(b1)
{
    float4 len;   // the line's length (texels), 1 if the edge runs down (left and right)
};
Texture2D<float4> edge : register(t0);
SamplerState lin : register(s0);

float4 main(float4 pos : SV_Position) : SV_Target
{
    const int N = 48;
    float3 sum = 0;
    for (int i = 0; i < N; i++) {
        float u = (pos.x - 1 + 2 * (i + 0.5) / N) / len.x;
        sum += edge.SampleLevel(lin, len.y > 0.5 ? float2(0.5, u) : float2(u, 0.5), 0).rgb;
    }
    return float4(sum / N, 1);
}
