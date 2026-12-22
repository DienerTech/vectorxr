#include "quadviews_d3d12.h"

#include <array>
#include <cstring>
#include <unordered_map>
#include <d3dcompiler.h>
#include <wrl/client.h>

namespace depthxr {
using Microsoft::WRL::ComPtr;
namespace {

constexpr auto kSample = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
constexpr auto kRender = D3D12_RESOURCE_STATE_RENDER_TARGET;
constexpr UINT kWords = sizeof(FocusRectConstants) / sizeof(UINT);

bool Check(HRESULT hr, const char* operation, std::string& error) {
    if (SUCCEEDED(hr)) return true;
    error = std::string(operation) + " failed (" + std::to_string(hr) + ")";
    return false;
}

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* image, UINT subresource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {image, subresource, before, after};
    list->ResourceBarrier(1, &barrier);
}

bool Matches(const D3D12_RESOURCE_DESC& desc, DXGI_FORMAT format) {
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
           (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) &&
           !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) &&
           (desc.Format == format || (ClassifyFormat(SubmittedImageApi::kD3D12, desc.Format).typeless &&
                                      SameDxgiFamily(desc.Format, format)));
}

} // namespace

struct D3D12QuadViews::State {
    // An allocator, its descriptors, and every referenced image live through
    // the queue signal. Never reset a busy slot or stall the game's thread.
    struct Slot {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12DescriptorHeap> srvs, rtvs;
        std::vector<ComPtr<ID3D12Resource>> resources;
        UINT64 serial{};
    };
    std::array<Slot, 32> slots;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    UINT64 serial{};
    ComPtr<ID3D12RootSignature> root;
    std::unordered_map<int, ComPtr<ID3D12PipelineState>> pipelines;
    std::unordered_map<XrSwapchain, std::vector<ComPtr<ID3D12Resource>>> snapshots;

    Slot* Begin(std::string& error) {
        if (!fence && !Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)),
                             "CreateFence", error)) return nullptr;
        const UINT64 completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) {
            error = "device removed";
            return nullptr;
        }
        Slot* free = nullptr;
        for (auto& slot : slots) {
            if (slot.serial > completed) continue;
            if (!slot.resources.empty()) slot.resources.clear();
            if (!free) free = &slot;
        }
        if (!free) {
            error = "all Quadviews command allocators are in flight";
            return nullptr;
        }
        auto& slot = *free;
        constexpr auto direct = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (!slot.allocator) {
            if (!Check(device->CreateCommandAllocator(direct, IID_PPV_ARGS(&slot.allocator)), "CreateCommandAllocator", error) ||
                !Check(device->CreateCommandList(0, direct, slot.allocator.Get(), nullptr, IID_PPV_ARGS(&slot.list)),
                       "CreateCommandList", error)) return nullptr;
        } else if (!Check(slot.allocator->Reset(), "Reset allocator", error) ||
                   !Check(slot.list->Reset(slot.allocator.Get(), nullptr), "Reset list", error)) {
            return nullptr;
        }
        return free;
    }

    bool Submit(Slot& slot, std::string& error) {
        if (!Check(slot.list->Close(), "Close", error)) return false;
        ID3D12CommandList* lists[]{slot.list.Get()};
        queue->ExecuteCommandLists(1, lists);
        slot.serial = ++serial;
        return Check(queue->Signal(fence.Get(), serial), "Signal", error);
    }

    bool EnsurePipeline(DXGI_FORMAT format, std::string& error) {
        if (pipelines.contains(format)) return true;
        if (!root) {
            D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[0].DescriptorTable = {1, &range};
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[1].Constants = {0, 0, kWords};
            for (auto& param : params) param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_STATIC_SAMPLER_DESC sampler{};
            sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            sampler.MaxAnisotropy = 1;
            sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_ROOT_SIGNATURE_DESC desc{2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
            ComPtr<ID3DBlob> blob;
            if (!Check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr),
                       "SerializeRootSignature", error) ||
                !Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                   IID_PPV_ARGS(&root)), "CreateRootSignature", error)) return false;
        }
        const char* source = QuadViewsD3D11ShaderSource();
        const auto compile = [&](const char* entry, const char* profile, ComPtr<ID3DBlob>& shader) {
            return Check(D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, entry, profile,
                                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, nullptr), entry, error);
        };
        ComPtr<ID3DBlob> vs, ps;
        if (!compile("VSMain", "vs_5_0", vs) || !compile("PSMain", "ps_5_0", ps)) return false;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root.Get();
        desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask = UINT_MAX;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = format;
        desc.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> pipeline;
        if (!Check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)),
                   "CreateGraphicsPipelineState", error)) return false;
        pipelines.emplace(format, std::move(pipeline));
        return true;
    }
};

D3D12QuadViews::D3D12QuadViews(ID3D12Device* device, ID3D12CommandQueue* queue)
    : state_(std::make_unique<State>()) {
    state_->device = device;
    state_->queue = queue;
}

D3D12QuadViews::~D3D12QuadViews() {
    auto& s = *state_;
    if (!s.serial || s.fence->GetCompletedValue() >= s.serial) return;
    if (HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
        if (SUCCEEDED(s.fence->SetEventOnCompletion(s.serial, event))) WaitForSingleObject(event, 1000);
        CloseHandle(event);
    }
    // A failed signal or a stalled live queue is not proof of completion.
    // Leave its resources alive rather than free them under the GPU.
    if (s.fence->GetCompletedValue() < s.serial && SUCCEEDED(s.device->GetDeviceRemovedReason())) {
        (void)state_.release();
    }
}

void D3D12QuadViews::Forget(XrSwapchain chain) {
    state_->snapshots.erase(chain);
}

bool D3D12QuadViews::Capture(XrSwapchain chain, ID3D12Resource* source, std::int64_t format, std::string& error) {
    auto& s = *state_;
    const auto desc = source->GetDesc();
    const auto color = ClassifyFormat(SubmittedImageApi::kD3D12, format);
    const auto typed = static_cast<DXGI_FORMAT>(color.view_format);
    if (color.kind == SubmittedPixelKind::kUnknown || color.typeless || !Matches(desc, typed)) {
        error = "unsupported color resource";
        return false;
    }
    const bool msaa = desc.SampleDesc.Count > 1;
    auto& copies = s.snapshots[chain];
    if (copies.empty()) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{typed};
        if (!Check(s.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)),
                   "CheckFeatureSupport", error)) return false;
        if (!(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE) ||
            (msaa && !(support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE))) {
            error = "color format cannot be sampled or resolved";
            return false;
        }
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC image{};
        image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        image.Width = desc.Width;
        image.Height = desc.Height;
        image.DepthOrArraySize = image.MipLevels = 1;
        image.Format = typed;
        image.SampleDesc.Count = 1;
        copies.resize(desc.DepthOrArraySize);
        for (auto& copy : copies) {
            if (!Check(s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &image, kSample,
                                                         nullptr, IID_PPV_ARGS(&copy)), "Create snapshot", error))
                return false;
        }
    }
    auto* slot = s.Begin(error);
    if (!slot) return false;
    auto* list = slot->list.Get();
    slot->resources.emplace_back(source);
    const auto read = msaa ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;
    const auto write = msaa ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST;
    // Only mip zero of each array slice is part of a projection. Each slice
    // becomes a Texture2D, so both backends use exactly the same shaders.
    for (UINT slice = 0; slice < copies.size(); ++slice) {
        auto* copy = copies[slice].Get();
        slot->resources.push_back(copies[slice]);
        const UINT sub = slice * desc.MipLevels;
        Transition(list, source, sub, kRender, read);
        Transition(list, copy, 0, kSample, write);
        if (msaa) {
            list->ResolveSubresource(copy, 0, source, sub, typed);
        } else {
            D3D12_TEXTURE_COPY_LOCATION from{source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            from.SubresourceIndex = sub;
            D3D12_TEXTURE_COPY_LOCATION to{copy, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            to.SubresourceIndex = 0;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        Transition(list, copy, 0, write, kSample);
        Transition(list, source, sub, read, kRender);
    }
    return s.Submit(*slot, error);
}

bool D3D12QuadViews::Draw(const XrCompositionLayerProjectionView* views, const FocusRectConstants* constants,
                          ID3D12Resource* const* outputs, std::int64_t format, XrExtent2Di extent, std::string& error) {
    auto& s = *state_;
    const auto typed = static_cast<DXGI_FORMAT>(format);
    ID3D12Resource* inputs[4]{};
    for (UINT v = 0; v < 4; ++v) {
        const auto& sub = views[v].subImage;
        const auto it = s.snapshots.find(sub.swapchain);
        if (it == s.snapshots.end() || sub.imageArrayIndex >= it->second.size()) {
            error = "no released color image for this view";
            return false;
        }
        inputs[v] = it->second[sub.imageArrayIndex].Get();
    }
    for (UINT eye = 0; eye < 2; ++eye) {
        const auto desc = outputs[eye]->GetDesc();
        if (!Matches(desc, typed) || desc.SampleDesc.Count != 1 || desc.DepthOrArraySize != 1 ||
            desc.Width < static_cast<UINT>(extent.width) || desc.Height < static_cast<UINT>(extent.height)) {
            error = "incompatible output image";
            return false;
        }
    }
    if (!s.EnsurePipeline(typed, error)) return false;
    auto* slot = s.Begin(error);
    if (!slot) return false;
    constexpr auto srv = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    constexpr auto rtv = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    if (!slot->srvs) {
        D3D12_DESCRIPTOR_HEAP_DESC textures{srv, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        D3D12_DESCRIPTOR_HEAP_DESC targets{rtv, 2};
        if (!Check(s.device->CreateDescriptorHeap(&textures, IID_PPV_ARGS(&slot->srvs)), "SRV heap", error) ||
            !Check(s.device->CreateDescriptorHeap(&targets, IID_PPV_ARGS(&slot->rtvs)), "RTV heap", error)) return false;
    }
    auto* list = slot->list.Get();
    ID3D12DescriptorHeap* heaps[]{slot->srvs.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(s.root.Get());
    list->SetPipelineState(s.pipelines.at(typed).Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT viewport{0, 0, float(extent.width), float(extent.height), 0, 1};
    const D3D12_RECT scissor{0, 0, extent.width, extent.height};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    const UINT step = s.device->GetDescriptorHandleIncrementSize(srv);
    auto cpu = slot->srvs->GetCPUDescriptorHandleForHeapStart();
    auto gpu = slot->srvs->GetGPUDescriptorHandleForHeapStart();
    auto target = slot->rtvs->GetCPUDescriptorHandleForHeapStart();
    for (UINT eye = 0; eye < 2; ++eye) {
        for (UINT v : {eye, eye + 2}) {
            slot->resources.emplace_back(inputs[v]);
            s.device->CreateShaderResourceView(inputs[v], nullptr, cpu);
            cpu.ptr += step;
        }
        slot->resources.emplace_back(outputs[eye]);
        D3D12_RENDER_TARGET_VIEW_DESC view{};
        view.Format = typed;
        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        s.device->CreateRenderTargetView(outputs[eye], &view, target);
        list->OMSetRenderTargets(1, &target, FALSE, nullptr);
        list->SetGraphicsRootDescriptorTable(0, gpu);
        list->SetGraphicsRoot32BitConstants(1, kWords, &constants[eye], 0);
        list->DrawInstanced(3, 1, 0, 0);
        gpu.ptr += 2 * step;
        target.ptr += s.device->GetDescriptorHandleIncrementSize(rtv);
    }
    return s.Submit(*slot, error);
}

} // namespace depthxr
