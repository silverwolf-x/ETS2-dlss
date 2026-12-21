#pragma once

#include <d3d11_4.h>
#include <wrl/client.h>

namespace ets2dlss {

// The ID3D11Multithread of a context, or null. Callers query it once per context and keep it: a frame then costs only
// GetMultithreadProtected.
inline Microsoft::WRL::ComPtr<ID3D11Multithread> MultithreadOf(ID3D11DeviceContext* context) {
  Microsoft::WRL::ComPtr<ID3D11Multithread> multithread;
  if (context == nullptr || FAILED(context->QueryInterface(IID_PPV_ARGS(&multithread)))) multithread.Reset();
  return multithread;
}

// ETS2 draws on a render thread and presents on its main thread. While a ContextLock lives, our calls on the immediate
// context, NGX's included, run as one block: with multithread protection on, the other thread's Present and draws wait
// until it ends. With it off, the game keeps its threads apart itself, and the lock is not taken at all.
class ContextLock {
 public:
  // multithread: from MultithreadOf, kept by the caller for at least as long as the lock.
  explicit ContextLock(ID3D11Multithread* multithread) {
    if (multithread == nullptr || multithread->GetMultithreadProtected() == FALSE) return;
    multithread->Enter();
    lock_ = multithread;
  }
  ~ContextLock() {
    if (lock_ != nullptr) lock_->Leave();
  }
  ContextLock(const ContextLock&) = delete;
  ContextLock& operator=(const ContextLock&) = delete;

 private:
  ID3D11Multithread* lock_ = nullptr;
};

}  // namespace ets2dlss
