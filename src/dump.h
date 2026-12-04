#pragma once
#include <d3d11.h>

#include <string>

#include "gpu.h"

namespace oxring {

// Saves rect r of one slice of tex as a PNG (8-bit RGBA/BGRA formats only).
// Reads the pixels back right away, which waits for the GPU once, then encodes
// and writes the file on a background thread. Returns false if the format is
// not supported or the readback failed.
bool dumpPng(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, UINT slice, const Rect& r,
             const std::wstring& path);

}  // namespace oxring
