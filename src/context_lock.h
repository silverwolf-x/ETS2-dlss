#pragma once

#include <d3d11_4.h>
#include <wrl/client.h>

namespace ets2dlss {

// ETS2 draws on a render thread and presents on its main thread. While a ContextLock lives, our calls on the immediate
// context, NGX's included, run as one block: with multithread protection on, the other thread's Present and draws wait
// until it ends. With it off, the game keeps its threads apart itself, and the lock is not taken at all.
class ContextLock {
 public:
  explicit ContextLock(ID3D11DeviceContext* context) {
    if (FAILED(context->QueryInterface(IID_PPV_ARGS(&lock_)))) return;
    if (lock_->GetMultithreadProtected() == FALSE) {
      lock_.Reset();
      return;
    }
    lock_->Enter();
  }
  ~ContextLock() {
    if (lock_) lock_->Leave();
  }
  ContextLock(const ContextLock&) = delete;
  ContextLock& operator=(const ContextLock&) = delete;

 private:
  Microsoft::WRL::ComPtr<ID3D11Multithread> lock_;
};

}  // namespace ets2dlss
