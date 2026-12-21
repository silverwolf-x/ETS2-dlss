#pragma once

// COM vtable slot numbers, computed in vtbl_slots.c from the Windows SDK's C declarations.
#ifdef __cplusplus
extern "C" {
#endif

extern const unsigned kSlotFactoryCreateSwapChain;
extern const unsigned kSlotFactory2CreateSwapChainForHwnd;
extern const unsigned kSlotSwapChainPresent;
extern const unsigned kSlotSwapChainResizeBuffers;
extern const unsigned kSlotSwapChain1Present1;

#ifdef __cplusplus
}
#endif
