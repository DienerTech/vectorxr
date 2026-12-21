#pragma once

#include <d3d12.h>
#include "depthxr/submitted_image.h"

namespace depthxr {

// One per native D3D12 session. All access is serialized by the layer.
class D3D12QuadViews {
  public:
    D3D12QuadViews(ID3D12Device* device, ID3D12CommandQueue* queue);
    ~D3D12QuadViews();
    bool Capture(XrSwapchain chain, ID3D12Resource* source, std::int64_t format, std::string& error);
    bool Draw(const XrCompositionLayerProjectionView* views, const FocusRectConstants* constants,
              ID3D12Resource* const* outputs, std::int64_t format, XrExtent2Di extent, std::string& error);
    void Forget(XrSwapchain chain);

  private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace depthxr
