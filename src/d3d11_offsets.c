/* vtable slots of ID3D11DeviceContext methods, taken from the C interface
   declarations in d3d11.h rather than hardcoded. */
#define CINTERFACE
#include <d3d11.h>
#include <stddef.h>

size_t bitxr_vtbl_OMSetRenderTargets(void) {
    return offsetof(ID3D11DeviceContextVtbl, OMSetRenderTargets) / sizeof(void*);
}

size_t bitxr_vtbl_Dispatch(void) {
    return offsetof(ID3D11DeviceContextVtbl, Dispatch) / sizeof(void*);
}

size_t bitxr_vtbl_DispatchIndirect(void) {
    return offsetof(ID3D11DeviceContextVtbl, DispatchIndirect) / sizeof(void*);
}

size_t bitxr_vtbl_RSSetViewports(void) {
    return offsetof(ID3D11DeviceContextVtbl, RSSetViewports) / sizeof(void*);
}

size_t bitxr_vtbl_OMSetRenderTargetsAndUnorderedAccessViews(void) {
    return offsetof(ID3D11DeviceContextVtbl, OMSetRenderTargetsAndUnorderedAccessViews) / sizeof(void*);
}
