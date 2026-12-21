#include "submitted_image_process.h"

#include <algorithm>
#include <cstring>

#include "postfx_ps_both.h"
#include "postfx_ps_both_linear.h"
#include "postfx_ps_color.h"
#include "postfx_ps_color_linear.h"
#include "postfx_ps_neutral.h"
#include "postfx_ps_sharpen.h"
#include "postfx_vs.h"

namespace depthxr {
using Microsoft::WRL::ComPtr;
namespace {

std::string Failure(const char* operation, HRESULT result) {
    char code[16];
    sprintf_s(code, "0x%08lX", static_cast<unsigned long>(result));
    return std::string(operation) + " failed (" + code + ")";
}

// Texels of an sRGB format's view and of half-float images are linear;
// 8-bit and 10-bit UNORM images hold display-encoded values, as far as the
// color math goes (what Frame Generation takes them for as well).
bool LinearTexels(const SubmittedFormat& format) {
    return format.srgb || format.kind == SubmittedPixelKind::kFloat16;
}

struct ShaderBytecode {
    const void* data;
    std::size_t size;
};

int PostFxVariant(std::uint32_t flags) {
    const bool sharpen = (flags & kPostFxFlagSharpen) != 0u;
    const bool color = (flags & kPostFxFlagColor) != 0u;
    const bool linear = color && (flags & kPostFxFlagLinear) != 0u;
    if (!sharpen && !color) return 0;
    if (!sharpen && !linear) return 1;
    if (!sharpen && linear) return 2;
    if (sharpen && !color) return 3;
    if (sharpen && !linear) return 4;
    return 5;
}

ShaderBytecode PostFxPixelShader(int variant) {
    switch (variant) {
    case 0: return {kPostFxPsNeutralDxbc, sizeof(kPostFxPsNeutralDxbc)};
    case 1: return {kPostFxPsColorDxbc, sizeof(kPostFxPsColorDxbc)};
    case 2: return {kPostFxPsColorLinearDxbc, sizeof(kPostFxPsColorLinearDxbc)};
    case 3: return {kPostFxPsSharpenDxbc, sizeof(kPostFxPsSharpenDxbc)};
    case 4: return {kPostFxPsBothDxbc, sizeof(kPostFxPsBothDxbc)};
    default: return {kPostFxPsBothLinearDxbc, sizeof(kPostFxPsBothLinearDxbc)};
    }
}

// What both backends check before a draw.
bool CheckDraw(const SubmittedView& view, const SubmittedFormat& source_format, std::int64_t source_resource_format,
               std::uint64_t source_width, std::uint32_t source_height, std::uint32_t source_array,
               std::uint32_t source_samples, const LayerSwapchainTarget& target, const SubmittedFormat& target_format,
               std::int64_t target_resource_format, std::uint64_t target_width, std::uint32_t target_height,
               std::string& error) {
    if (source_format.kind == SubmittedPixelKind::kUnknown || target_format.kind == SubmittedPixelKind::kUnknown) {
        error = "format " + std::to_string(view.format) + " is not one that can be processed";
        return false;
    }
    if (!SameDxgiFamily(source_resource_format, source_format.view_format) ||
        !SameDxgiFamily(target_resource_format, target_format.view_format)) {
        error = "an image's format is not of its swapchain's format";
        return false;
    }
    if (source_samples > 1) {
        error = "multisampled images are not processed";
        return false;
    }
    if (view.array_slice >= source_array) {
        error = "array slice " + std::to_string(view.array_slice) + " is outside the image's " +
                std::to_string(source_array);
        return false;
    }
    const XrRect2Di& rect = view.rect;
    if (rect.offset.x < 0 || rect.offset.y < 0 || rect.extent.width <= 0 || rect.extent.height <= 0 ||
        static_cast<std::uint64_t>(rect.offset.x) + static_cast<std::uint64_t>(rect.extent.width) > source_width ||
        static_cast<std::uint64_t>(rect.offset.y) + static_cast<std::uint64_t>(rect.extent.height) > source_height) {
        error = "the rectangle is empty or outside the image";
        return false;
    }
    if (target.offset_x < 0 || target.offset_y < 0 ||
        static_cast<std::uint64_t>(target.width) <
            static_cast<std::uint64_t>(target.offset_x) + static_cast<std::uint64_t>(rect.extent.width) ||
        static_cast<std::uint64_t>(target.height) <
            static_cast<std::uint64_t>(target.offset_y) + static_cast<std::uint64_t>(rect.extent.height) ||
        target_width < target.width || target_height < target.height) {
        error = "the target is smaller than the rectangle";
        return false;
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------- Direct3D 11

D3D11PostFx::D3D11PostFx(ID3D11Device* device, ID3D11DeviceContext* context, bool context_states)
    : device_(device), context_(context), context_states_(context_states) {}

bool D3D11PostFx::Ensure(std::string& error) {
    if (ready_) return true;
    if (failed_) {
        error = "the Direct3D 11 pass could not be set up";
        return false;
    }
    failed_ = true;
    HRESULT result = device_->CreateVertexShader(kPostFxVsDxbc, sizeof(kPostFxVsDxbc), nullptr, &vertex_shader_);
    if (FAILED(result)) {
        error = Failure("Creating the shaders", result);
        return false;
    }
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(PostFxShaderConstants);
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    result = device_->CreateBuffer(&buffer, nullptr, &constants_);
    if (FAILED(result)) {
        error = Failure("Creating the constant buffer", result);
        return false;
    }
    // A context state of the pass's own, where the device has them: the
    // game's whole state comes back with one swap. Without, the draw's own
    // state is saved and restored.
    ComPtr<ID3D11Device1> device1;
    if (context_states_ && SUCCEEDED(device_.As(&device1)) && SUCCEEDED(context_.As(&context1_))) {
        const D3D_FEATURE_LEVEL level = device_->GetFeatureLevel();
        const UINT flags = (device_->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)
                               ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED
                               : 0;
        if (FAILED(device1->CreateDeviceContextState(flags, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device),
                                                     nullptr, &state_))) {
            state_.Reset();
        }
    }
    if (!state_) context1_.Reset();
    failed_ = false;
    ready_ = true;
    return true;
}

bool D3D11PostFx::Begin(std::string& error) {
    if (begun_) return true;
    if (!Ensure(error)) return false;
    if (state_) {
        context1_->SwapDeviceContextState(state_.Get(), &game_state_);
        context_->ClearState();
    } else {
        unpredicated_.emplace(context_.Get());
        Saved& s = saved_;
        s = {};
        context_->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, s.render_targets, &s.depth_stencil);
        context_->OMGetBlendState(&s.blend, s.blend_factor, &s.sample_mask);
        context_->OMGetDepthStencilState(&s.depth_state, &s.stencil_ref);
        context_->RSGetState(&s.rasterizer);
        s.viewport_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context_->RSGetViewports(&s.viewport_count, s.viewports);
        context_->VSGetShader(&s.vertex_shader, nullptr, nullptr);
        context_->PSGetShader(&s.pixel_shader, nullptr, nullptr);
        // The stages between the pass's two shaders: a geometry, hull or
        // domain shader the game left bound would take the pass's triangle.
        context_->GSGetShader(&s.geometry_shader, nullptr, nullptr);
        context_->HSGetShader(&s.hull_shader, nullptr, nullptr);
        context_->DSGetShader(&s.domain_shader, nullptr, nullptr);
        context_->GSSetShader(nullptr, nullptr, 0);
        context_->HSSetShader(nullptr, nullptr, 0);
        context_->DSSetShader(nullptr, nullptr, 0);
        context_->IAGetInputLayout(&s.input_layout);
        context_->IAGetPrimitiveTopology(&s.topology);
        context_->PSGetShaderResources(0, 1, &s.shader_resource);
        context_->PSGetConstantBuffers(0, 1, &s.constant_buffer);
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
        context_->OMSetDepthStencilState(nullptr, 0);
        // The default rasterizer state has no scissor test, so the game's
        // scissor rectangles stay set and unused; its vertex and index
        // buffers stay bound and unread (no input layout, Draw).
        context_->RSSetState(nullptr);
    }
    begun_ = true;
    return true;
}

void D3D11PostFx::End() {
    if (!begun_) return;
    begun_ = false;
    ID3D11ShaderResourceView* no_source = nullptr;
    context_->PSSetShaderResources(0, 1, &no_source);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    if (state_) {
        context1_->SwapDeviceContextState(game_state_.Get(), nullptr);
        game_state_.Reset();
        return;
    }
    Saved& s = saved_;
    context_->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, s.render_targets, s.depth_stencil);
    context_->OMSetBlendState(s.blend, s.blend_factor, s.sample_mask);
    context_->OMSetDepthStencilState(s.depth_state, s.stencil_ref);
    context_->RSSetState(s.rasterizer);
    context_->RSSetViewports(s.viewport_count, s.viewports);
    context_->VSSetShader(s.vertex_shader, nullptr, 0);
    context_->PSSetShader(s.pixel_shader, nullptr, 0);
    context_->GSSetShader(s.geometry_shader, nullptr, 0);
    context_->HSSetShader(s.hull_shader, nullptr, 0);
    context_->DSSetShader(s.domain_shader, nullptr, 0);
    context_->IASetInputLayout(s.input_layout);
    context_->IASetPrimitiveTopology(s.topology);
    context_->PSSetShaderResources(0, 1, &s.shader_resource);
    context_->PSSetConstantBuffers(0, 1, &s.constant_buffer);
    for (ID3D11RenderTargetView* view : s.render_targets) {
        if (view) view->Release();
    }
    const auto release = [](IUnknown* object) {
        if (object) object->Release();
    };
    release(s.depth_stencil);
    release(s.blend);
    release(s.depth_state);
    release(s.rasterizer);
    release(s.vertex_shader);
    release(s.pixel_shader);
    release(s.geometry_shader);
    release(s.hull_shader);
    release(s.domain_shader);
    release(s.input_layout);
    release(s.shader_resource);
    release(s.constant_buffer);
    s = {};
    unpredicated_.reset();
}

bool D3D11PostFx::Draw(ID3D11Texture2D* source, const SubmittedView& view, const SubmittedFormat& source_format,
                       ID3D11Texture2D* target, const LayerSwapchainTarget& target_info,
                       const PostFxConstants& constants, std::string& error) {
    if (!begun_) {
        error = "the pass was not begun";
        return false;
    }
    D3D11_TEXTURE2D_DESC source_desc{};
    source->GetDesc(&source_desc);
    D3D11_TEXTURE2D_DESC target_desc{};
    target->GetDesc(&target_desc);
    const SubmittedFormat target_format = ClassifyFormat(SubmittedImageApi::kD3D11, target_info.format);
    if (!CheckDraw(view, source_format, source_desc.Format, source_desc.Width, source_desc.Height,
                   source_desc.ArraySize, source_desc.SampleDesc.Count, target_info, target_format, target_desc.Format,
                   target_desc.Width, target_desc.Height, error)) {
        return false;
    }
    if (!(target_desc.BindFlags & D3D11_BIND_RENDER_TARGET) || target_desc.SampleDesc.Count != 1) {
        error = "the target image cannot be drawn into";
        return false;
    }
    const auto source_view_format = static_cast<DXGI_FORMAT>(source_format.view_format);
    const auto target_view_format = static_cast<DXGI_FORMAT>(target_format.view_format);

    ID3D11ShaderResourceView* source_view = nullptr;
    std::int32_t offset_x = view.rect.offset.x;
    std::int32_t offset_y = view.rect.offset.y;
    if (source_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
        Views& views = views_[source];
        const std::uint64_t key = (static_cast<std::uint64_t>(view.array_slice) << 32) |
                                  static_cast<std::uint32_t>(source_view_format);
        for (auto& [existing, existing_view] : views.sources) {
            if (existing == key) source_view = existing_view.Get();
        }
        if (!source_view) {
            D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
            desc.Format = source_view_format;
            desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            desc.Texture2DArray.MipLevels = 1;
            desc.Texture2DArray.FirstArraySlice = view.array_slice;
            desc.Texture2DArray.ArraySize = 1;
            ComPtr<ID3D11ShaderResourceView> created;
            const HRESULT result = device_->CreateShaderResourceView(source, &desc, &created);
            if (FAILED(result)) {
                error = Failure("Creating the source view", result);
                return false;
            }
            source_view = created.Get();
            views.sources.emplace_back(key, std::move(created));
        }
    } else {
        // Not bindable for reading: the rectangle is copied to a texture
        // that is, kept while the rectangle fits in it (as the target is).
        Copy& copy = copies_[view.view_index % copies_.size()];
        const auto rect_width = static_cast<std::uint32_t>(view.rect.extent.width);
        const auto rect_height = static_cast<std::uint32_t>(view.rect.extent.height);
        if (!copy.texture || copy.width < rect_width || copy.height < rect_height ||
            copy.format != source_view_format) {
            copy = {};
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = std::max(rect_width, target_info.width);
            desc.Height = std::max(rect_height, target_info.height);
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = source_view_format;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            HRESULT result = device_->CreateTexture2D(&desc, nullptr, &copy.texture);
            if (SUCCEEDED(result)) {
                D3D11_SHADER_RESOURCE_VIEW_DESC view_desc{};
                view_desc.Format = source_view_format;
                view_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
                view_desc.Texture2DArray.MipLevels = 1;
                view_desc.Texture2DArray.ArraySize = 1;
                result = device_->CreateShaderResourceView(copy.texture.Get(), &view_desc, &copy.view);
            }
            if (FAILED(result)) {
                copy = {};
                error = Failure("Creating the source copy", result);
                return false;
            }
            copy.width = desc.Width;
            copy.height = desc.Height;
            copy.format = source_view_format;
        }
        const D3D11_BOX box{static_cast<UINT>(view.rect.offset.x),
                            static_cast<UINT>(view.rect.offset.y),
                            0,
                            static_cast<UINT>(view.rect.offset.x + view.rect.extent.width),
                            static_cast<UINT>(view.rect.offset.y + view.rect.extent.height),
                            1};
        context_->CopySubresourceRegion(copy.texture.Get(), 0, 0, 0, 0, source,
                                        D3D11CalcSubresource(0, view.array_slice, source_desc.MipLevels), &box);
        source_view = copy.view.Get();
        offset_x = 0;
        offset_y = 0;
    }

    Views& target_views = views_[target];
    if (!target_views.target || target_views.target_format != target_view_format) {
        D3D11_RENDER_TARGET_VIEW_DESC desc{};
        desc.Format = target_view_format;
        if (target_desc.ArraySize > 1) {
            desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            desc.Texture2DArray.ArraySize = 1;
        } else {
            desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        }
        target_views.target.Reset();
        const HRESULT result = device_->CreateRenderTargetView(target, &desc, &target_views.target);
        if (FAILED(result)) {
            error = Failure("Creating the target view", result);
            return false;
        }
        target_views.target_format = target_view_format;
    }

    const PostFxShaderConstants packed =
        PackPostFxConstants(constants, offset_x, offset_y, view.rect.extent.width, view.rect.extent.height,
                            LinearTexels(source_format), target_info.offset_x, target_info.offset_y);
    ID3D11PixelShader* pixel_shader = PixelShader(packed.flags, error);
    if (!pixel_shader) return false;
    context_->UpdateSubresource(constants_.Get(), 0, nullptr, &packed, 0, 0);
    ID3D11RenderTargetView* render_target = target_views.target.Get();
    context_->OMSetRenderTargets(1, &render_target, nullptr);
    // The rectangle's size at the target's offset (its top-left corner
    // unless set): a larger target keeps the rest of its image.
    D3D11_VIEWPORT viewport{};
    viewport.TopLeftX = static_cast<float>(target_info.offset_x);
    viewport.TopLeftY = static_cast<float>(target_info.offset_y);
    viewport.Width = static_cast<float>(view.rect.extent.width);
    viewport.Height = static_cast<float>(view.rect.extent.height);
    viewport.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &viewport);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertex_shader_.Get(), nullptr, 0);
    context_->PSSetShader(pixel_shader, nullptr, 0);
    context_->PSSetShaderResources(0, 1, &source_view);
    ID3D11Buffer* buffer = constants_.Get();
    context_->PSSetConstantBuffers(0, 1, &buffer);
    context_->Draw(3, 0);
    // The source may be the next draw's target's neighbour: nothing stays bound.
    ID3D11ShaderResourceView* no_source = nullptr;
    context_->PSSetShaderResources(0, 1, &no_source);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    return true;
}

ID3D11PixelShader* D3D11PostFx::PixelShader(std::uint32_t flags, std::string& error) {
    const int variant = PostFxVariant(flags);
    ComPtr<ID3D11PixelShader>& shader = pixel_shaders_[static_cast<std::size_t>(variant)];
    if (shader) return shader.Get();
    const ShaderBytecode bytecode = PostFxPixelShader(variant);
    const HRESULT result = device_->CreatePixelShader(bytecode.data, bytecode.size, nullptr, &shader);
    if (FAILED(result)) {
        error = Failure("Creating the pixel shader", result);
        return nullptr;
    }
    return shader.Get();
}

void D3D11PostFx::Forget(ID3D11Texture2D* texture) {
    views_.erase(texture);
}

void D3D11PostFx::Reset() {
    End();
    views_.clear();
    for (Copy& copy : copies_) copy = {};
}

// ---------------------------------------------------------------- Direct3D 12

namespace {

constexpr UINT kSourceSlots = 128;
constexpr UINT kDrawsPerPass = 16;
constexpr UINT kConstantStride = 256;
constexpr size_t kMaxAllocators = 8;
constexpr UINT kTargetSlots = static_cast<UINT>(kMaxAllocators) * kDrawsPerPass;
static_assert(sizeof(PostFxShaderConstants) <= kConstantStride);

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, UINT subresource, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = subresource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

} // namespace

D3D12PostFx::D3D12PostFx(ID3D12Device* device, ID3D12CommandQueue* queue) : device_(device), queue_(queue) {}

bool D3D12PostFx::Ensure(std::string& error) {
    if (ready_) return true;
    if (failed_) {
        error = "the Direct3D 12 pass could not be set up";
        return false;
    }
    failed_ = true;
    HRESULT result = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    if (FAILED(result)) {
        error = Failure("Creating the fence", result);
        return false;
    }
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[0].Descriptor.ShaderRegister = 0;
    parameters[0].Descriptor.RegisterSpace = 0;
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable.NumDescriptorRanges = 1;
    parameters[1].DescriptorTable.pDescriptorRanges = &range;
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC root{};
    root.NumParameters = 2;
    root.pParameters = parameters;
    ComPtr<ID3DBlob> serialized;
    ComPtr<ID3DBlob> diagnostics;
    result = D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &diagnostics);
    if (SUCCEEDED(result)) {
        result = device_->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                              IID_PPV_ARGS(&root_));
    }
    if (FAILED(result)) {
        error = Failure("Creating the root signature", result);
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = kSourceSlots;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    result = device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&source_heap_));
    if (SUCCEEDED(result)) {
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap.NumDescriptors = kTargetSlots;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        result = device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&target_heap_));
    }
    if (FAILED(result)) {
        error = Failure("Creating the descriptor heaps", result);
        return false;
    }
    source_step_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    target_step_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    sources_.assign(kSourceSlots, {});
    failed_ = false;
    ready_ = true;
    return true;
}

void D3D12PostFx::Sweep() {
    if (!fence_) return;
    const std::uint64_t completed = fence_->GetCompletedValue();
    std::erase_if(retired_, [&](const auto& entry) { return entry.first <= completed; });
}

void D3D12PostFx::Retire(ComPtr<ID3D12Resource> image) {
    if (!ready_ || !image) return;
    for (SourceView& slot : sources_) {
        if (slot.used && slot.image == image.Get()) {
            slot.image = nullptr;
            slot.free_after = serial_;
        }
    }
    if (fence_->GetCompletedValue() < serial_) {
        retired_.emplace_back(serial_, std::move(image));
    }
}

int D3D12PostFx::SourceSlot(ID3D12Resource* image, std::uint32_t slice, DXGI_FORMAT format) {
    int free_slot = -1;
    const std::uint64_t completed = fence_->GetCompletedValue();
    for (int i = 0; i < static_cast<int>(sources_.size()); ++i) {
        SourceView& slot = sources_[i];
        if (slot.used && slot.image == image && slot.slice == slice && slot.format == format) return i;
        if (free_slot < 0 && (!slot.used || (!slot.image && slot.free_after <= completed))) free_slot = i;
    }
    if (free_slot < 0) return -1;
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = format;
    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    desc.Texture2DArray.MipLevels = 1;
    desc.Texture2DArray.FirstArraySlice = slice;
    desc.Texture2DArray.ArraySize = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE handle = source_heap_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(free_slot) * source_step_;
    device_->CreateShaderResourceView(image, &desc, handle);
    sources_[free_slot] = SourceView{image, slice, format, 0, true};
    return free_slot;
}

ID3D12PipelineState* D3D12PostFx::Pipeline(DXGI_FORMAT target_format, std::uint32_t flags, std::string& error) {
    const int variant = PostFxVariant(flags);
    const std::uint64_t key =
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(target_format)) << 4) | static_cast<std::uint64_t>(variant);
    if (const auto found = pipelines_.find(key); found != pipelines_.end()) {
        return found->second.Get();
    }
    const ShaderBytecode ps = PostFxPixelShader(variant);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root_.Get();
    desc.VS = {kPostFxVsDxbc, sizeof(kPostFxVsDxbc)};
    desc.PS = {ps.data, ps.size};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = 0xffffffffu;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = target_format;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pipeline;
    const HRESULT result = device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline));
    if (FAILED(result)) {
        error = Failure("Creating the pipeline", result);
        return nullptr;
    }
    return (pipelines_[key] = std::move(pipeline)).Get();
}

bool D3D12PostFx::Begin(std::string& error) {
    if (begun_) return true;
    if (!Ensure(error)) return false;
    HRESULT result = device_->GetDeviceRemovedReason();
    if (FAILED(result)) {
        error = Failure("The Direct3D 12 device", result);
        return false;
    }
    Sweep();
    // An allocator the GPU is done with, or a new one while few are in use
    // (the GPU a few frames behind).
    const std::uint64_t completed = fence_->GetCompletedValue();
    allocator_in_use_ = -1;
    for (int i = 0; i < static_cast<int>(allocators_.size()); ++i) {
        if (allocators_[i].serial <= completed) {
            allocator_in_use_ = i;
            break;
        }
    }
    if (allocator_in_use_ < 0) {
        if (allocators_.size() >= kMaxAllocators) {
            error = "the GPU has not finished the last frames' passes";
            return false;
        }
        Allocator created;
        result = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&created.allocator));
        if (FAILED(result)) {
            error = Failure("Creating the command allocator", result);
            return false;
        }
        result = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, created.allocator.Get(), nullptr,
                                            IID_PPV_ARGS(&created.commands));
        if (FAILED(result)) {
            error = Failure("Creating the command list", result);
            return false;
        }
        D3D12_HEAP_PROPERTIES upload_heap{};
        upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC buffer_desc{};
        buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer_desc.Width = static_cast<UINT64>(kDrawsPerPass) * kConstantStride;
        buffer_desc.Height = 1;
        buffer_desc.DepthOrArraySize = 1;
        buffer_desc.MipLevels = 1;
        buffer_desc.SampleDesc.Count = 1;
        buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        result = device_->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
                                                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  IID_PPV_ARGS(&created.constants));
        if (FAILED(result)) {
            error = Failure("Creating the constant buffer", result);
            return false;
        }
        const D3D12_RANGE no_read{0, 0};
        result = created.constants->Map(0, &no_read, reinterpret_cast<void**>(&created.constants_mapped));
        if (FAILED(result)) {
            created.constants_mapped = nullptr;
            error = Failure("Mapping the constant buffer", result);
            return false;
        }
        allocators_.push_back(std::move(created));
        allocator_in_use_ = static_cast<int>(allocators_.size()) - 1;
    } else {
        Allocator& alloc = allocators_[allocator_in_use_];
        result = alloc.allocator->Reset();
        if (SUCCEEDED(result)) {
            if (!alloc.commands) {
                result = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.allocator.Get(), nullptr,
                                                    IID_PPV_ARGS(&alloc.commands));
            } else {
                result = alloc.commands->Reset(alloc.allocator.Get(), nullptr);
            }
        }
        if (FAILED(result)) {
            error = Failure("Starting the command list", result);
            return false;
        }
        alloc.draws = 0;
    }
    ID3D12GraphicsCommandList* commands = allocators_[allocator_in_use_].commands.Get();
    ID3D12DescriptorHeap* heaps[] = {source_heap_.Get()};
    commands->SetDescriptorHeaps(1, heaps);
    commands->SetGraphicsRootSignature(root_.Get());
    commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    begun_ = true;
    return true;
}

bool D3D12PostFx::Draw(ID3D12Resource* source, const SubmittedView& view, const SubmittedFormat& source_format,
                       ID3D12Resource* target, const LayerSwapchainTarget& target_info,
                       const PostFxConstants& constants, std::string& error) {
    if (!begun_) {
        error = "the pass was not begun";
        return false;
    }
    const D3D12_RESOURCE_DESC source_desc = source->GetDesc();
    const D3D12_RESOURCE_DESC target_desc = target->GetDesc();
    const SubmittedFormat target_format = ClassifyFormat(SubmittedImageApi::kD3D12, target_info.format);
    if (source_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        target_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        error = "an image is not a 2D texture";
        return false;
    }
    if (!CheckDraw(view, source_format, source_desc.Format, source_desc.Width, source_desc.Height,
                   source_desc.DepthOrArraySize, source_desc.SampleDesc.Count, target_info, target_format,
                   target_desc.Format, target_desc.Width, target_desc.Height, error)) {
        return false;
    }
    if ((source_desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
        !(target_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) || target_desc.SampleDesc.Count != 1) {
        error = "the source cannot be read or the target cannot be drawn into";
        return false;
    }
    const PostFxShaderConstants packed =
        PackPostFxConstants(constants, view.rect.offset.x, view.rect.offset.y, view.rect.extent.width,
                            view.rect.extent.height, LinearTexels(source_format), target_info.offset_x,
                            target_info.offset_y);
    const auto target_view_format = static_cast<DXGI_FORMAT>(target_format.view_format);
    ID3D12PipelineState* pipeline = Pipeline(target_view_format, packed.flags, error);
    if (!pipeline) return false;
    const int slot = SourceSlot(source, view.array_slice, static_cast<DXGI_FORMAT>(source_format.view_format));
    if (slot < 0) {
        error = "no descriptor is free for the source image";
        return false;
    }

    Allocator& alloc = allocators_[allocator_in_use_];
    if (alloc.draws >= kDrawsPerPass) {
        error = "too many draws in one post-processing pass";
        return false;
    }
    ID3D12GraphicsCommandList* commands = alloc.commands.Get();
    const UINT draw_slot = alloc.draws++;

    D3D12_RENDER_TARGET_VIEW_DESC target_view{};
    target_view.Format = target_view_format;
    if (target_desc.DepthOrArraySize > 1) {
        target_view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        target_view.Texture2DArray.ArraySize = 1;
    } else {
        target_view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    }
    const UINT target_slot = static_cast<UINT>(allocator_in_use_) * kDrawsPerPass + draw_slot;
    D3D12_CPU_DESCRIPTOR_HANDLE target_handle = target_heap_->GetCPUDescriptorHandleForHeapStart();
    target_handle.ptr += static_cast<SIZE_T>(target_slot) * target_step_;
    device_->CreateRenderTargetView(target, &target_view, target_handle);

    const UINT source_subresource = view.array_slice * std::max<UINT>(source_desc.MipLevels, 1);
    D3D12_RESOURCE_BARRIER barrier = Transition(source, source_subresource, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    commands->ResourceBarrier(1, &barrier);
    commands->OMSetRenderTargets(1, &target_handle, FALSE, nullptr);
    // The rectangle's size at the target's offset (its top-left corner
    // unless set): a larger target keeps the rest of its image.
    const D3D12_VIEWPORT viewport{static_cast<float>(target_info.offset_x), static_cast<float>(target_info.offset_y),
                                  static_cast<float>(view.rect.extent.width),
                                  static_cast<float>(view.rect.extent.height), 0.0f, 1.0f};
    const D3D12_RECT scissor{static_cast<LONG>(target_info.offset_x), static_cast<LONG>(target_info.offset_y),
                             static_cast<LONG>(target_info.offset_x + view.rect.extent.width),
                             static_cast<LONG>(target_info.offset_y + view.rect.extent.height)};
    commands->RSSetViewports(1, &viewport);
    commands->RSSetScissorRects(1, &scissor);
    commands->SetPipelineState(pipeline);
    const SIZE_T constant_offset = static_cast<SIZE_T>(draw_slot) * kConstantStride;
    std::memcpy(alloc.constants_mapped + constant_offset, &packed, sizeof(packed));
    commands->SetGraphicsRootConstantBufferView(0, alloc.constants->GetGPUVirtualAddress() + constant_offset);
    D3D12_GPU_DESCRIPTOR_HANDLE source_handle = source_heap_->GetGPUDescriptorHandleForHeapStart();
    source_handle.ptr += static_cast<UINT64>(slot) * source_step_;
    commands->SetGraphicsRootDescriptorTable(1, source_handle);
    commands->DrawInstanced(3, 1, 0, 0);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    commands->ResourceBarrier(1, &barrier);
    return true;
}

bool D3D12PostFx::End(std::string& error) {
    if (!begun_) {
        error = "the pass was not begun";
        return false;
    }
    begun_ = false;
    Allocator& alloc = allocators_[allocator_in_use_];
    HRESULT result = alloc.commands->Close();
    if (FAILED(result)) {
        // The list is unusable as it is: made again at the next Begin.
        alloc.commands.Reset();
        error = Failure("Closing the command list", result);
        return false;
    }
    ID3D12CommandList* lists[] = {alloc.commands.Get()};
    queue_->ExecuteCommandLists(1, lists);
    const std::uint64_t serial = ++serial_;
    result = queue_->Signal(fence_.Get(), serial);
    if (FAILED(result)) {
        // Executed with no way to learn when: the allocator is never reused.
        alloc.serial = UINT64_MAX;
        error = Failure("Signalling the fence", result);
        return false;
    }
    alloc.serial = serial;
    return true;
}

void D3D12PostFx::Reset() {
    if (begun_ && allocator_in_use_ >= 0 && allocator_in_use_ < static_cast<int>(allocators_.size())) {
        if (allocators_[allocator_in_use_].commands) allocators_[allocator_in_use_].commands->Close();
        begun_ = false;
    }
    bool done = true;
    if (fence_ && serial_ && fence_->GetCompletedValue() < serial_) {
        if (SUCCEEDED(device_->GetDeviceRemovedReason())) {
            if (HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
                if (SUCCEEDED(fence_->SetEventOnCompletion(serial_, event))) WaitForSingleObject(event, 5000);
                CloseHandle(event);
            }
            done = fence_->GetCompletedValue() >= serial_ || FAILED(device_->GetDeviceRemovedReason());
        }
    }
    for (const Allocator& allocator : allocators_) {
        if (allocator.serial == UINT64_MAX) done = false;
    }
    if (!done) {
        // Never freed under the GPU: left to the device.
        for (Allocator& allocator : allocators_) {
            allocator.allocator.Detach();
            allocator.commands.Detach();
            allocator.constants.Detach();
            allocator.constants_mapped = nullptr;
        }
        for (auto& [serial, image] : retired_) image.Detach();
        for (auto& [format, pipeline] : pipelines_) pipeline.Detach();
        source_heap_.Detach();
        target_heap_.Detach();
        root_.Detach();
    } else {
        for (Allocator& allocator : allocators_) {
            if (allocator.constants && allocator.constants_mapped) {
                allocator.constants->Unmap(0, nullptr);
                allocator.constants_mapped = nullptr;
            }
        }
    }
    allocators_.clear();
    retired_.clear();
    pipelines_.clear();
    source_heap_.Reset();
    target_heap_.Reset();
    root_.Reset();
    fence_.Reset();
    sources_.clear();
    serial_ = 0;
    allocator_in_use_ = -1;
    ready_ = false;
    failed_ = false;
}

} // namespace depthxr
