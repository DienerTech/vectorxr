#pragma once

// Post-processing's draws for the Direct3D backends of submitted_image_gpu.cpp
// (shaders/postfx.hlsl). Internal to the imaging library.

#include <windows.h>
#include <d3d11_1.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "depthxr/d3d11_predication.h"
#include "depthxr/submitted_image.h"

namespace depthxr {

// Direct3D 11: a draw on the game's immediate context, whose state is put
// back as it was (a device context state of the pass's own swapped in, or,
// without ID3D11DeviceContext1, what the draw sets saved and restored).
class D3D11PostFx {
  public:
    D3D11PostFx(ID3D11Device* device, ID3D11DeviceContext* context, bool context_states);
    bool Begin(std::string& error);
    bool Draw(ID3D11Texture2D* source, const SubmittedView& view, const SubmittedFormat& source_format,
              ID3D11Texture2D* target, const LayerSwapchainTarget& target_info, const PostFxConstants& constants,
              std::string& error);
    void End();
    // The views made of an image go with it.
    void Forget(ID3D11Texture2D* texture);
    void Reset();

  private:
    struct Views {
        // Keyed by array slice and view format.
        std::vector<std::pair<std::uint64_t, Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>>> sources;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> target;
        DXGI_FORMAT target_format{DXGI_FORMAT_UNKNOWN};
    };
    // A source the runtime made without shader-resource binding is copied
    // here first, one texture per view of the frame.
    struct Copy {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
        std::uint32_t width{0};
        std::uint32_t height{0};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    };
    struct Saved {
        ID3D11RenderTargetView* render_targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ID3D11DepthStencilView* depth_stencil{nullptr};
        ID3D11VertexShader* vertex_shader{nullptr};
        ID3D11PixelShader* pixel_shader{nullptr};
        ID3D11GeometryShader* geometry_shader{nullptr};
        ID3D11HullShader* hull_shader{nullptr};
        ID3D11DomainShader* domain_shader{nullptr};
        ID3D11InputLayout* input_layout{nullptr};
        ID3D11ShaderResourceView* shader_resource{nullptr};
        ID3D11Buffer* constant_buffer{nullptr};
        ID3D11BlendState* blend{nullptr};
        float blend_factor[4]{};
        UINT sample_mask{0};
        ID3D11DepthStencilState* depth_state{nullptr};
        UINT stencil_ref{0};
        ID3D11RasterizerState* rasterizer{nullptr};
        D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        UINT viewport_count{0};
        D3D11_PRIMITIVE_TOPOLOGY topology{D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED};
    };

    bool Ensure(std::string& error);
    ID3D11PixelShader* PixelShader(std::uint32_t flags, std::string& error);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context1_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> state_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> game_state_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader_;
    std::array<Microsoft::WRL::ComPtr<ID3D11PixelShader>, 6> pixel_shaders_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    std::unordered_map<ID3D11Texture2D*, Views> views_;
    std::array<Copy, 4> copies_;
    Saved saved_;
    std::optional<ScopedD3D11Unpredicated> unpredicated_;
    bool context_states_{true};
    bool ready_{false};
    bool failed_{false};
    bool begun_{false};
};

// Direct3D 12: one command list per frame on the session's queue, with its
// own fence. Source and target rest in RENDER_TARGET.
class D3D12PostFx {
  public:
    D3D12PostFx(ID3D12Device* device, ID3D12CommandQueue* queue);
    bool Begin(std::string& error);
    bool Draw(ID3D12Resource* source, const SubmittedView& view, const SubmittedFormat& source_format,
              ID3D12Resource* target, const LayerSwapchainTarget& target_info, const PostFxConstants& constants,
              std::string& error);
    bool End(std::string& error);
    // An image let go of while the GPU may still read it: kept until it has.
    void Retire(Microsoft::WRL::ComPtr<ID3D12Resource> image);
    // Waits (bounded) for the last commands, then frees everything.
    void Reset();

  private:
    struct Allocator {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> commands;
        Microsoft::WRL::ComPtr<ID3D12Resource> constants;
        std::uint8_t* constants_mapped{nullptr};
        UINT draws{0};
        std::uint64_t serial{0}; // the fence value after which it may be reset
    };
    struct SourceView {
        ID3D12Resource* image{nullptr};
        std::uint32_t slice{0};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
        std::uint64_t free_after{0}; // nonzero: retired, reusable once the fence passed it
        bool used{false};
    };

    bool Ensure(std::string& error);
    void Sweep();
    int SourceSlot(ID3D12Resource* image, std::uint32_t slice, DXGI_FORMAT format);
    ID3D12PipelineState* Pipeline(DXGI_FORMAT target_format, std::uint32_t flags, std::string& error);

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> source_heap_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> target_heap_;
    std::unordered_map<std::uint64_t, Microsoft::WRL::ComPtr<ID3D12PipelineState>> pipelines_;
    std::vector<Allocator> allocators_;
    std::vector<SourceView> sources_;
    std::vector<std::pair<std::uint64_t, Microsoft::WRL::ComPtr<ID3D12Resource>>> retired_;
    std::uint64_t serial_{0};
    UINT source_step_{0};
    UINT target_step_{0};
    int allocator_in_use_{-1};
    bool ready_{false};
    bool failed_{false};
    bool begun_{false};
};

} // namespace depthxr
