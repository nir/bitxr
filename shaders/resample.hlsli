// Separable Lanczos-2 resampling, used when the source is larger than the
// destination. The kernel is stretched by the downscale ratio, so every
// source texel under an output pixel contributes (no skipped texels, no
// aliasing from a fixed 4-tap footprint). For ratios <= 1 it degrades to
// plain Lanczos-2 interpolation.
#include "common.hlsli"

static const float PI = 3.14159265;
static const int kMaxRadius = 32;  // texels each side; covers downscale ratios up to 16x

float lanczos2(float x)
{
    x = abs(x);
    if (x < 1e-4) return 1.0;
    if (x >= 2.0) return 0.0;
    float px = PI * x;
    return 2.0 * sin(px) * sin(px * 0.5) / (px * px);
}

// Weighted sum along one axis. 'center' is the continuous source coordinate
// (texel centres at i + 0.5), 'stretch' >= 1 widens the kernel, lo/hi are the
// inclusive texel bounds of the source rect on this axis.
#define RESAMPLE_AXIS(LOAD, center, stretch, lo, hi, result)                  \
    {                                                                         \
        float radius = 2.0 * stretch;                                         \
        int first = max(int(floor(center - radius)), lo);                     \
        int last = min(int(ceil(center + radius)), hi);                       \
        float4 sum = 0;                                                       \
        float wsum = 0;                                                       \
        [loop] for (int i = first; i <= last && i - first < 2 * kMaxRadius; i++) \
        {                                                                     \
            float w = lanczos2((float(i) + 0.5 - center) / stretch);          \
            sum += LOAD(i) * w;                                               \
            wsum += w;                                                        \
        }                                                                     \
        result = sum / max(wsum, 1e-6);                                       \
    }
