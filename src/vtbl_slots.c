/* Slot numbers come from offsetof() on the SDK's C vtable structs, so none is typed by hand. */
#define CINTERFACE
#define DIRECTINPUT_VERSION 0x0800
#include <stddef.h>
#include <windows.h>
#include <dinput.h>
#include <dxgi1_2.h>

#include "vtbl_slots.h"

#define SLOT(vtbl, method) ((unsigned)(offsetof(vtbl, method) / sizeof(void *)))

const unsigned kSlotSwapChainPresent = SLOT(IDXGISwapChainVtbl, Present);
const unsigned kSlotSwapChain1Present1 = SLOT(IDXGISwapChain1Vtbl, Present1);
/* IDirectInputDevice8A has the same layout. */
const unsigned kSlotDeviceGetDeviceState = SLOT(IDirectInputDevice8WVtbl, GetDeviceState);
const unsigned kSlotDeviceGetDeviceData = SLOT(IDirectInputDevice8WVtbl, GetDeviceData);
