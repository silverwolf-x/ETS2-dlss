#pragma once

// COM vtable slot numbers, computed in vtbl_slots.c from the Windows SDK's C declarations.
#ifdef __cplusplus
extern "C" {
#endif

extern const unsigned kSlotSwapChainPresent;
extern const unsigned kSlotSwapChain1Present1;
extern const unsigned kSlotInputCreateDevice;
extern const unsigned kSlotDeviceGetDeviceState;
extern const unsigned kSlotDeviceGetDeviceData;

extern const unsigned kSlotD3DDeviceCreateVertexShader;
extern const unsigned kSlotD3DDeviceCreatePixelShader;
extern const unsigned kSlotD3DDeviceCreateComputeShader;
extern const unsigned kSlotD3DContextDraw;
extern const unsigned kSlotD3DContextMap;
extern const unsigned kSlotD3DContextDrawIndexed;
extern const unsigned kSlotD3DContextDrawInstanced;
extern const unsigned kSlotD3DContextDrawIndexedInstanced;
extern const unsigned kSlotD3DContextDrawInstancedIndirect;
extern const unsigned kSlotD3DContextDrawIndexedInstancedIndirect;
extern const unsigned kSlotD3DContextDispatch;
extern const unsigned kSlotD3DContextDispatchIndirect;
extern const unsigned kSlotD3DContextCopyResource;
extern const unsigned kSlotD3DContextCopySubresourceRegion;
extern const unsigned kSlotD3DContextExecuteCommandList;

#ifdef __cplusplus
}
#endif
