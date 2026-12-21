/* Slot numbers come from offsetof() on the SDK's C vtable structs, so none is typed by hand. */
#define CINTERFACE
#define DIRECTINPUT_VERSION 0x0800
#include <stddef.h>
#include <windows.h>
#include <d3d11.h>
#include <dinput.h>
#include <dxgi1_2.h>

#include "vtbl_slots.h"

#define SLOT(vtbl, method) ((unsigned)(offsetof(vtbl, method) / sizeof(void *)))

const unsigned kSlotSwapChainPresent = SLOT(IDXGISwapChainVtbl, Present);
const unsigned kSlotSwapChain1Present1 = SLOT(IDXGISwapChain1Vtbl, Present1);
/* IDirectInput8A and IDirectInputDevice8A have the same layouts. */
const unsigned kSlotInputCreateDevice = SLOT(IDirectInput8WVtbl, CreateDevice);
const unsigned kSlotDeviceGetDeviceState = SLOT(IDirectInputDevice8WVtbl, GetDeviceState);
const unsigned kSlotDeviceGetDeviceData = SLOT(IDirectInputDevice8WVtbl, GetDeviceData);

const unsigned kSlotD3DDeviceCreateVertexShader = SLOT(ID3D11DeviceVtbl, CreateVertexShader);
const unsigned kSlotD3DDeviceCreatePixelShader = SLOT(ID3D11DeviceVtbl, CreatePixelShader);
const unsigned kSlotD3DDeviceCreateComputeShader = SLOT(ID3D11DeviceVtbl, CreateComputeShader);
const unsigned kSlotD3DContextDraw = SLOT(ID3D11DeviceContextVtbl, Draw);
const unsigned kSlotD3DContextMap = SLOT(ID3D11DeviceContextVtbl, Map);
const unsigned kSlotD3DContextDrawIndexed = SLOT(ID3D11DeviceContextVtbl, DrawIndexed);
const unsigned kSlotD3DContextDrawInstanced = SLOT(ID3D11DeviceContextVtbl, DrawInstanced);
const unsigned kSlotD3DContextDrawIndexedInstanced = SLOT(ID3D11DeviceContextVtbl, DrawIndexedInstanced);
const unsigned kSlotD3DContextDrawInstancedIndirect = SLOT(ID3D11DeviceContextVtbl, DrawInstancedIndirect);
const unsigned kSlotD3DContextDrawIndexedInstancedIndirect = SLOT(ID3D11DeviceContextVtbl, DrawIndexedInstancedIndirect);
const unsigned kSlotD3DContextDispatch = SLOT(ID3D11DeviceContextVtbl, Dispatch);
const unsigned kSlotD3DContextDispatchIndirect = SLOT(ID3D11DeviceContextVtbl, DispatchIndirect);
const unsigned kSlotD3DContextCopyResource = SLOT(ID3D11DeviceContextVtbl, CopyResource);
const unsigned kSlotD3DContextCopySubresourceRegion = SLOT(ID3D11DeviceContextVtbl, CopySubresourceRegion);
const unsigned kSlotD3DContextExecuteCommandList = SLOT(ID3D11DeviceContextVtbl, ExecuteCommandList);
