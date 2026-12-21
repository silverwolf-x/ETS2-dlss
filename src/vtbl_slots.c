/* Slot numbers come from offsetof() on the SDK's C vtable structs, so none is typed by hand. */
#define CINTERFACE
#include <stddef.h>
#include <windows.h>
#include <dxgi1_2.h>

#include "vtbl_slots.h"

#define SLOT(vtbl, method) ((unsigned)(offsetof(vtbl, method) / sizeof(void *)))

const unsigned kSlotFactoryCreateSwapChain = SLOT(IDXGIFactoryVtbl, CreateSwapChain);
const unsigned kSlotFactory2CreateSwapChainForHwnd = SLOT(IDXGIFactory2Vtbl, CreateSwapChainForHwnd);
const unsigned kSlotSwapChainPresent = SLOT(IDXGISwapChainVtbl, Present);
const unsigned kSlotSwapChainResizeBuffers = SLOT(IDXGISwapChainVtbl, ResizeBuffers);
const unsigned kSlotSwapChain1Present1 = SLOT(IDXGISwapChain1Vtbl, Present1);
