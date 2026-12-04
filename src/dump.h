#pragma once
#include <d3d11.h>

#include <cstdint>
#include <string>
#include <vector>

#include "gpu.h"

namespace oxring {

// Saves rect r of one slice of tex as a PNG (8-bit RGBA/BGRA formats only).
// Reads the pixels back right away, which waits for the GPU once, then encodes
// and writes the file on a background thread. Returns false if the format is
// not supported or the readback failed.
bool dumpPng(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, UINT slice, const Rect& r,
             const std::wstring& path);

// Saves a VRS shading-rate mask (one byte per 16x16 tile, Vrs::Rate values) as
// a colour-coded PNG, each tile 'scale' pixels square, on a background thread.
// Colours as the debug tint: dark grey 1x1, blue 2x1, green 1x2, yellow 2x2,
// orange 4x2/2x4, red 4x4.
void dumpMaskPng(const std::vector<uint8_t>& rates, int tw, int th, int scale, const std::wstring& path);

}  // namespace oxring
