// Queue substitution against a strict OpenXR swapchain runtime and real
// Direct3D 12 queue fences. No frame-generation backend, game, headset or
// compositor is needed. A CPU-controlled fence stands for unfinished game
// work, so dashboard/application pauses cannot be confused with GPU work
// still running. WARP by default; `hw` uses FG_TEST_ADAPTER or the first GPU.
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <openxr/openxr_platform.h>

#include "depthxr/framegen_runtime_queue.h"
#include "test_adapter.h"
#include "test_gates.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <initializer_list>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using depthxr::FrameGenQueueSubstitution;
using Microsoft::WRL::ComPtr;

namespace {

void Check(bool ok, const std::string& why) {
    if (ok) return;
    std::cerr << "FAILED: " << why << '\n';
    test_gates::OpenAllBeforeExit();
    std::exit(1);
}

class Environment {
  public:
    Environment(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) old_ = old;
        _putenv_s(name, value);
    }
    ~Environment() { _putenv_s(name_.c_str(), old_ ? old_->c_str() : ""); }
  private:
    std::string name_;
    std::optional<std::string> old_;
};

// An event is only a wake-up: an old timed-out marker completing later must
// not answer a newer marker. Every check reads that marker's fence value.
class Marker {
  public:
    explicit Marker(ID3D12Device* device) {
        Check(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))), "marker fence");
        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        Check(event_ != nullptr, "marker event");
    }
    ~Marker() { CloseHandle(event_); }
    bool Reaches(ID3D12CommandQueue* queue, DWORD milliseconds = 5000) {
        const UINT64 value = ++value_;
        Check(SUCCEEDED(queue->Signal(fence_.Get(), value)), "mark the queue");
        Check(SUCCEEDED(fence_->SetEventOnCompletion(value, event_)), "wait for the queue marker");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
        while (fence_->GetCompletedValue() < value) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if (left.count() <= 0) return false;
            WaitForSingleObject(event_, static_cast<DWORD>(left.count()));
        }
        return true;
    }
  private:
    ComPtr<ID3D12Fence> fence_;
    HANDLE event_{nullptr};
    UINT64 value_{0};
};

struct Swapchain {
    std::uint32_t images{3};
    std::uint32_t max_acquired{0}; // 0 = images
    std::deque<std::uint32_t> acquired;
    bool waited{false};
    std::uint32_t next{0};
    std::optional<std::uint32_t> released;
    std::uint32_t releases{0};
    std::string calls;
    XrResult wait_result{XR_SUCCESS};
    XrResult release_result{XR_SUCCESS};
    std::uint32_t acquire_attempts{0};
    std::uint32_t wait_attempts{0};
    std::uint32_t release_attempts{0};
    XrDuration last_wait_timeout{0};
};

class Runtime {
  public:
    std::map<XrSwapchain, Swapchain> chains;
    std::mutex mutex;
    HANDLE release_entered{nullptr};
    HANDLE release_resume{nullptr};

    XrResult Acquire(XrSwapchain handle, std::uint32_t* index) {
        std::scoped_lock lock(mutex);
        Swapchain& chain = chains.at(handle);
        ++chain.acquire_attempts;
        const std::uint32_t cap = chain.max_acquired ? chain.max_acquired : chain.images;
        if (chain.acquired.size() >= cap) return XR_ERROR_CALL_ORDER_INVALID;
        const std::uint32_t image = chain.next++ % chain.images;
        chain.acquired.push_back(image);
        if (index) *index = image;
        chain.calls += 'a';
        return XR_SUCCESS;
    }
    XrResult Wait(XrSwapchain handle, XrDuration timeout) {
        std::scoped_lock lock(mutex);
        Swapchain& chain = chains.at(handle);
        Check(!chain.acquired.empty() && !chain.waited, "runtime waits exactly once for its oldest acquired image");
        ++chain.wait_attempts;
        chain.last_wait_timeout = timeout;
        if (chain.wait_result != XR_SUCCESS) return chain.wait_result;
        chain.waited = true;
        chain.calls += 'w';
        return XR_SUCCESS;
    }
    XrResult Release(XrSwapchain handle) {
        std::scoped_lock lock(mutex);
        Swapchain& chain = chains.at(handle);
        Check(!chain.acquired.empty() && chain.waited, "runtime releases its oldest waited image");
        ++chain.release_attempts;
        if (XR_FAILED(chain.release_result)) return chain.release_result;
        if (release_entered) {
            SetEvent(release_entered);
            Check(WaitForSingleObject(release_resume, 5000) == WAIT_OBJECT_0, "resume the held runtime call");
        }
        chain.released = chain.acquired.front();
        chain.acquired.pop_front();
        chain.waited = false;
        ++chain.releases;
        chain.calls += 'r';
        return XR_SUCCESS;
    }
    void Show(std::initializer_list<XrSwapchain> handles) {
        std::scoped_lock lock(mutex);
        for (XrSwapchain handle : handles) {
            Check(chains.at(handle).released.has_value(), "a submitted game layer has a runtime release");
        }
    }
};

Runtime* g_runtime{nullptr};
XrResult XRAPI_PTR Acquire(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo*, std::uint32_t* index) {
    return g_runtime->Acquire(swapchain, index);
}
XrResult XRAPI_PTR Wait(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* info) {
    return g_runtime->Wait(swapchain, info->timeout);
}
XrResult XRAPI_PTR Release(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo*) {
    return g_runtime->Release(swapchain);
}
constexpr FrameGenQueueSubstitution::Calls kCalls{Acquire, Wait, Release};
const XrSwapchain kSource = reinterpret_cast<XrSwapchain>(std::uintptr_t{0xc0});
const XrSwapchain kUi = reinterpret_cast<XrSwapchain>(std::uintptr_t{0x51});

class Harness {
  public:
    explicit Harness(ID3D12Device* device) : game_marker(device), runtime_marker(device) {
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        Check(SUCCEEDED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&game))), "game command queue");
        Check(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))), "game gate fence");
        gate_guard = std::make_unique<test_gates::Guard>(gate.Get());
        XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
        binding.device = device;
        binding.queue = game.Get();
        XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO};
        info.next = &binding;
        std::string note;
        const auto* prepared = substitution.Prepare(&info, note, true);
        Check(prepared != &info && substitution.Active() && substitution.ShownLayersLazy(), "prepare queue substitution: " + note);
        runtime_queue = static_cast<const XrGraphicsBindingD3D12KHR*>(prepared->next)->queue;
        runtime.chains.emplace(kSource, Swapchain{});
        runtime.chains.emplace(kUi, Swapchain{});
        g_runtime = &runtime;
        substitution.SetLog([&](const std::string& text) { errors.push_back(text); });
    }
    ~Harness() {
        gate->Signal(test_gates::kOpenValue);
        Check(game_marker.Reaches(game.Get()) && runtime_marker.Reaches(runtime_queue), "queues finish at teardown");
        Check(errors.empty(), errors.empty() ? "no runtime errors" : errors.front());
        substitution.Reset();
        g_runtime = nullptr;
    }
    void Frame(XrSwapchain handle, bool lazy) {
        std::uint32_t image = 0;
        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        Check(substitution.Acquire(handle, 3, kCalls, &acquire, &image) == XR_SUCCESS, "application acquire");
        Check(substitution.Wait(handle, lazy, kCalls, &wait) == XR_SUCCESS, "application wait");
        Check(substitution.Release(handle, lazy, kCalls, &release) == XR_SUCCESS, "application release");
    }
    // Mirrors SubmitRuntimeFrame: flush the swapchains actually named in
    // the submitted layers, immediately before the runtime sees the frame.
    void Submit(std::initializer_list<XrSwapchain> shown, bool shown_lazy) {
        for (XrSwapchain handle : shown) substitution.Flush(handle, kCalls, shown_lazy);
        runtime.Show(shown);
    }
    void HoldGame(UINT64 value) { Check(SUCCEEDED(game->Wait(gate.Get(), value)), "hold the game's GPU work"); }
    void FinishGame(UINT64 value) {
        Check(SUCCEEDED(gate->Signal(value)), "finish the game's GPU work");
        Check(game_marker.Reaches(game.Get()), "the game's queued work finishes");
    }
    std::string Chain(XrSwapchain handle) const {
        const std::string snapshot = substitution.Describe();
        const std::string prefix = "[swapchain=" + std::to_string(reinterpret_cast<std::uintptr_t>(handle)) + " ";
        const auto begin = snapshot.find(prefix);
        Check(begin != std::string::npos, "snapshot identifies the swapchain: " + snapshot);
        return snapshot.substr(begin, snapshot.find(']', begin) - begin + 1);
    }
    FrameGenQueueSubstitution substitution;
    Runtime runtime;
    ComPtr<ID3D12CommandQueue> game;
    ID3D12CommandQueue* runtime_queue{nullptr};
    ComPtr<ID3D12Fence> gate;
    std::unique_ptr<test_gates::Guard> gate_guard;
    Marker game_marker;
    Marker runtime_marker;
    std::vector<std::string> errors;
};

void StoppedSourceTest(ID3D12Device* device) {
    Harness h(device);
    h.HoldGame(1);
    h.Frame(kSource, true);
    h.Frame(kSource, true);
    Check(h.Chain(kSource).find("heldWaits=1 heldReleases=2") != std::string::npos,
          "the source wait stays behind its earlier held release");
    Check(h.runtime_marker.Reaches(h.runtime_queue), "generated-only output does not wait for an unshown source");
    h.FinishGame(1);
    // The application is now stopped. Generated frames name only outputs
    // of the backend, so none of the original source is submitted.
    for (int i = 0; i < 8; ++i) {
        h.Submit({}, true);
        Check(h.runtime_marker.Reaches(h.runtime_queue), "generated-only refresh advances while the application is stopped");
    }
    Check(h.runtime.chains.at(kSource).releases == 0 &&
              h.Chain(kSource).find("heldWaits=1 heldReleases=2") != std::string::npos,
          "a completed held source alone does not prove a compositor queue stall");
    h.Submit({kSource}, false);
    const Swapchain& source = h.runtime.chains.at(kSource);
    Check(source.calls == "awarwr" && source.releases == 2 && source.acquired.empty() && !source.waited,
          "showing the original source drains releases and the wait between them in order");
    Check(h.runtime_marker.Reaches(h.runtime_queue), "the first pass-through source refresh reaches the compositor");
    std::cout << "Stopped producer, captured source, and pass-through drain passed\n";
}

XrResult XRAPI_PTR RefuseWait(XrSwapchain, const XrSwapchainImageWaitInfo*) {
    return XR_ERROR_RUNTIME_FAILURE;
}

XrResult XRAPI_PTR RefuseRelease(XrSwapchain, const XrSwapchainImageReleaseInfo*) {
    return XR_ERROR_RUNTIME_FAILURE;
}

void DirectCallRetryTest(ID3D12Device* device) {
    Harness h(device);
    h.substitution.SetRuntimeQueuesOnlyFirstUse(true);
    const FrameGenQueueSubstitution::Calls refuse_wait{Acquire, RefuseWait, Release};
    const FrameGenQueueSubstitution::Calls refuse_release{Acquire, Wait, RefuseRelease};
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    std::uint32_t image = 0;
    for (std::uint32_t i = 0; i < 2; ++i) {
        Check(h.substitution.Acquire(kSource, 3, kCalls, &acquire, &image) == XR_SUCCESS && image == i,
              "two queued acquisitions");
    }
    Check(h.substitution.Wait(kSource, false, refuse_wait, &wait) == XR_ERROR_RUNTIME_FAILURE,
          "the runtime's wait error reaches the caller");
    Check(h.substitution.Wait(kSource, false, kCalls, &wait) == XR_SUCCESS, "retry the first image's wait");
    Check(h.substitution.Release(kSource, false, refuse_release, &release) == XR_ERROR_RUNTIME_FAILURE &&
              h.Chain(kSource).find("held=2 ") != std::string::npos &&
              h.Chain(kSource).find("runtimeReleased=0") != std::string::npos,
          "a refused release is still held by the caller and has never reached the runtime");
    Check(h.substitution.Release(kSource, false, kCalls, &release) == XR_SUCCESS &&
              h.substitution.Wait(kSource, false, kCalls, &wait) == XR_SUCCESS &&
              h.substitution.Release(kSource, false, kCalls, &release) == XR_SUCCESS,
          "release the first image and then wait and release the second");
    h.Frame(kSource, false); // first use of image 2
    h.Frame(kSource, false); // second use of image 0
    Check(h.substitution.Describe().find("unorderedWaits=1") != std::string::npos,
          "the retried wait ordered image 0, so its second use needs no new fence");
}

void DeferredCallRetryTest(ID3D12Device* device) {
    Harness h(device);
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    std::uint32_t image = 0;
    h.HoldGame(1);
    for (int i = 0; i < 2; ++i) h.Frame(kSource, true);
    h.FinishGame(1);
    const FrameGenQueueSubstitution::Calls refuse_release{Acquire, Wait, RefuseRelease};
    Check(h.substitution.Acquire(kSource, 3, refuse_release, &acquire, &image) == XR_ERROR_RUNTIME_FAILURE &&
              h.runtime.chains.at(kSource).acquired.size() == 2,
          "all safe slots remain acquired while the runtime refuses the oldest deferred release");
    const FrameGenQueueSubstitution::Calls refuse_wait{Acquire, RefuseWait, Release};
    h.substitution.Flush(kSource, refuse_wait, false);
    Check(h.runtime.chains.at(kSource).releases == 1 &&
              h.Chain(kSource).find("heldWaits=1 heldReleases=1") != std::string::npos,
          "a refused deferred wait holds every later release behind it");
    h.Submit({kSource}, false);
    Check(h.runtime.chains.at(kSource).calls == "awarwr" && h.runtime.chains.at(kSource).acquired.empty(),
          "the retried operations drain both acquisitions in runtime order");
    Check(!h.errors.empty(), "deferred refusals were logged");
    h.errors.clear(); // these refusals were injected
}

void AcquireDeferredRefusalBudgetTest(ID3D12Device* device) {
    Harness h(device);
    auto& source = h.runtime.chains.at(kSource);
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    constexpr std::uint32_t no_image = ~std::uint32_t{0};
    std::uint32_t image = no_image;
    const auto next_image = [&] { return h.substitution.Acquire(kSource, 3, kCalls, &acquire, &image); };
    h.HoldGame(1);
    for (int i = 0; i < 2; ++i) h.Frame(kSource, true);
    h.FinishGame(1);
    Check(source.calls == "awa" && source.acquire_attempts == 2 && source.wait_attempts == 1,
          "available safe slots were acquired directly while the first release was pending");

    source.release_result = XR_ERROR_INSTANCE_LOST;
    Check(next_image() == XR_ERROR_INSTANCE_LOST && image == no_image && source.release_attempts == 1 &&
              source.acquire_attempts == 2 && source.acquired.size() == 2,
          "a required release is attempted once and instance loss reaches the caller without an acquire");

    source.release_result = XR_SUCCESS;
    source.wait_result = XR_ERROR_SESSION_LOST;
    Check(next_image() == XR_ERROR_SESSION_LOST && image == no_image && source.acquire_attempts == 2 &&
              source.acquired.size() == 1 && source.wait_attempts == 2 && source.last_wait_timeout == 0,
          "session loss from an optional poll reaches the caller even with a free slot");

    source.wait_result = XR_TIMEOUT_EXPIRED;
    Check(next_image() == XR_SUCCESS && image == 2 && source.wait_attempts == 3 && source.last_wait_timeout == 0 &&
              source.acquire_attempts == 3 && source.acquired.size() == 2,
          "a deferred wait that cannot complete at once permits a real acquire when a slot is free");
    image = no_image;
    Check(next_image() == XR_ERROR_RUNTIME_FAILURE && image == no_image && source.wait_attempts == 4 &&
              source.last_wait_timeout > 0 && source.last_wait_timeout <= 1'000'000'000 &&
              source.acquire_attempts == 3 && source.release_attempts == 2,
          "a full chain makes one bounded wait attempt and cannot hand a timeout or a fake index to the game");

    source.wait_result = XR_SUCCESS;
    Check(next_image() == XR_SUCCESS && image == 0 && source.calls == "awarawra",
          "retry drains the original waits and releases in FIFO order and returns the runtime's next index (" +
              source.calls + ")");
    Check(next_image() == XR_SUCCESS && image == 1, "the last free image can be acquired");
    image = no_image;
    Check(next_image() == XR_ERROR_CALL_ORDER_INVALID && image == no_image && source.acquire_attempts == 6,
          "the runtime decides over-acquire when the game itself still owns every image");
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    for (int i = 0; i < 3; ++i) {
        Check(h.substitution.Wait(kSource, false, kCalls, &wait) == XR_SUCCESS &&
                  h.substitution.Release(kSource, false, kCalls, &release) == XR_SUCCESS,
              "the game can still wait and release each of its three actual acquisitions");
    }
    Check(source.acquired.empty(), "every acquired image was returned once");
    h.errors.clear(); // the injected failures above are expected
}

void StoppedShownLayerTest(ID3D12Device* device) {
    Harness h(device);
    h.Frame(kUi, false);
    h.Submit({kUi}, true);
    Check(h.runtime_marker.Reaches(h.runtime_queue), "prime a valid shown UI image");
    h.HoldGame(1);
    h.Frame(kSource, true);
    h.Frame(kUi, false);
    for (int i = 0; i < 8; ++i) {
        h.Submit({kUi}, true);
        Check(h.runtime.chains.at(kUi).releases == 1, "unfinished UI work is not prematurely released");
        Check(h.runtime_marker.Reaches(h.runtime_queue), "old UI plus generated output keeps the runtime queue advancing");
    }
    Check(h.Chain(kUi).find("heldReleases=1") != std::string::npos && h.substitution.ShownLayers().gpu_waits == 0,
          "the latest UI release stays held without adding a runtime GPU wait");
    h.FinishGame(1);
    // No new acquire, wait or release: only the presenter's repeated frame.
    h.Submit({kUi}, true);
    Check(h.runtime.chains.at(kUi).releases == 2 && h.runtime.chains.at(kUi).released == 1 &&
              h.Chain(kUi).find("heldReleases=0") != std::string::npos,
          "the next presenter submission drains finished UI work without another application call");
    Check(h.runtime.chains.at(kSource).releases == 0 && h.Chain(kSource).find("heldReleases=1") != std::string::npos,
          "the same refresh intentionally retains its unshown captured source");
    Check(h.runtime_marker.Reaches(h.runtime_queue), "the refreshed UI reaches the compositor without a game frame");
    std::cout << "Stopped producer, shown UI, and pending versus completed work passed\n";
}

void PassThroughUnderLoadTest(ID3D12Device* device) {
    Harness h(device);
    h.Frame(kUi, false);
    h.Submit({kUi}, true);
    Check(h.runtime_marker.Reaches(h.runtime_queue), "prime the UI before pass-through handover");
    h.HoldGame(1);
    h.Frame(kSource, true);
    h.Frame(kUi, false);
    // A/B generation off still uses the session's substituted queue. The
    // original source and UI must both be released before downstream EndFrame,
    // and the runtime queue must wait for their unfinished game work.
    h.Submit({kSource, kUi}, false);
    Check(h.runtime.chains.at(kSource).releases == 1 && h.runtime.chains.at(kUi).releases == 2,
          "pass-through forwards both the captured source and shown UI");
    Check(!h.runtime_marker.Reaches(h.runtime_queue, 20), "pass-through preserves the game's unfinished GPU dependency");
    Check(h.Chain(kUi).find("shownLazily=0") != std::string::npos, "pass-through ends the UI's lazy release policy");
    h.FinishGame(1);
    Check(h.runtime_marker.Reaches(h.runtime_queue), "the runtime queue resumes when the real dependency completes");
    h.Frame(kSource, false);
    h.Frame(kUi, false);
    h.Submit({kSource, kUi}, false);
    Check(h.runtime_marker.Reaches(h.runtime_queue) && h.game_marker.Reaches(h.game.Get()),
          "resumed pass-through hand-backs create no cross-queue dependency cycle");
    std::cout << "A/B pass-through and unfinished GPU dependency handover passed\n";
}

void FirstShownImageTest(ID3D12Device* device) {
    Harness h(device);
    h.HoldGame(1);
    h.Frame(kUi, true);
    h.Submit({kUi}, true);
    Check(h.runtime.chains.at(kUi).releases == 1 && h.substitution.ShownLayers().gpu_waits == 1,
          "a newly shown layer cannot use an image the runtime has never received");
    Check(!h.runtime_marker.Reaches(h.runtime_queue, 20), "the first shown image preserves its GPU dependency");
    h.FinishGame(1);
    Check(h.runtime_marker.Reaches(h.runtime_queue), "the first shown image's queue resumes after completion");
    std::cout << "First shown image synchronization passed\n";
}

// A GPU-bound game's shown layer (OpenKneeboard's, or its interface quad),
// acquired and waited for at each frame's start: its wait must not wait for
// the game's last frame's work while the runtime has a release of another
// image newer than the waited image's (it did, for the newest held-back
// release: the game's GPU idled through its CPU work, 2026-11-01). The wait
// is held back behind the release instead, in order. Waiting for the image
// the runtime shows waits on the CPU for the oldest held-back release only.
void ShownLayerPipelinedWaitTest(ID3D12Device* device) {
    Harness h(device);
    h.Frame(kUi, false);
    h.Submit({kUi}, true);
    h.HoldGame(1);
    h.Frame(kUi, false);
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    std::uint32_t image = 0;
    Check(h.substitution.Acquire(kUi, 3, kCalls, &acquire, &image) == XR_SUCCESS && image == 2,
          "the third frame's acquire hands out an image the runtime never showed");
    auto start = std::chrono::steady_clock::now();
    Check(h.substitution.Wait(kUi, false, kCalls, &wait) == XR_SUCCESS, "the third frame's wait");
    const auto waited = std::chrono::steady_clock::now() - start;
    Check(waited < std::chrono::milliseconds(50) && h.runtime.chains.at(kUi).calls == "awrawa" &&
              h.Chain(kUi).find("heldWaits=1 heldReleases=1") != std::string::npos &&
              h.substitution.ShownLayers().cpu_waits == 0 && h.substitution.ShownLayers().gpu_waits == 0,
          "the wait is held back behind the unfinished release, not waited for (" + h.runtime.chains.at(kUi).calls +
              ", " + h.Chain(kUi) + ")");
    Check(h.runtime_marker.Reaches(h.runtime_queue), "the runtime's queue does not wait for the game's work");
    Check(h.substitution.Release(kUi, false, kCalls, &release) == XR_SUCCESS, "the third frame's release");
    // The fourth frame's acquire hits the image_count - 1 (2) cap on a 3-image
    // swapchain, so Acquire itself performs the bounded wait for the oldest
    // held-back release (finished meanwhile) before returning image 0 (2.3b).
    std::thread work([&] {
        Sleep(30);
        h.gate->Signal(1);
    });
    start = std::chrono::steady_clock::now();
    Check(h.substitution.Acquire(kUi, 3, kCalls, &acquire, &image) == XR_SUCCESS && image == 0,
          "the fourth frame's acquire flushes the oldest release and returns image 0");
    const auto waited_shown = std::chrono::steady_clock::now() - start;
    work.join();
    Check(h.substitution.Wait(kUi, false, kCalls, &wait) == XR_SUCCESS, "the fourth frame's wait");
    const std::string& calls = h.runtime.chains.at(kUi).calls;
    const bool all_ran = calls == "awrawarwraw" || calls == "awrawarwrw";
    const bool third_pending = calls == "awrawarwa" && h.Chain(kUi).find("heldWaits=1 heldReleases=1") != std::string::npos;
    const bool fourth_pending = calls == "awrawarwarw";
    Check(waited_shown >= std::chrono::milliseconds(20) && (all_ran || third_pending || fourth_pending),
          "acquiring at image_count - 1 waits for the oldest release before returning image 0 (" +
              calls + ", " + h.Chain(kUi) + ")");
    Check(h.substitution.Release(kUi, false, kCalls, &release) == XR_SUCCESS, "the fourth frame's release");
    h.FinishGame(1);
    h.Submit({kUi}, true);
    Check(h.runtime.chains.at(kUi).calls.rfind("awrawar", 0) == 0 &&
              h.runtime.chains.at(kUi).releases == 4 &&
              h.runtime.chains.at(kUi).acquired.empty() && h.runtime_marker.Reaches(h.runtime_queue),
          "the last release reaches the runtime once its work has run (" + h.runtime.chains.at(kUi).calls + ")");
    std::cout << "Shown layer waits pipelined behind unfinished releases passed\n";
}

// While a shown layer's Wait has unlocked `calls` to wait on the CPU for the
// oldest held-back release, a concurrent Acquire on the same full swapchain
// enters its own bounded CPU wait. Each waiter takes its own event handle so
// neither races on lazy handle creation nor steals the other's wake-up.
void ShownLayerConcurrentWaitAcquireTest(ID3D12Device* device) {
    Harness h(device);
    // Tell Acquire image_count = 4 (safe_limit = 3) while the 3-slot stub hands
    // back the shown image 0 on the 4th acquire, so Wait enters its unlocked
    // shown-image CPU wait while a 5th Acquire hits safe_limit concurrently.
    h.Frame(kUi, false);
    h.Submit({kUi}, true);
    h.HoldGame(1);
    h.Frame(kUi, false);
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    std::uint32_t image = 0;
    Check(h.substitution.Acquire(kUi, 4, kCalls, &acquire, &image) == XR_SUCCESS && image == 2,
          "concurrent test: third acquire");
    Check(h.substitution.Wait(kUi, false, kCalls, &wait) == XR_SUCCESS, "concurrent test: third wait");
    Check(h.substitution.Release(kUi, false, kCalls, &release) == XR_SUCCESS, "concurrent test: third release");
    Check(h.substitution.Acquire(kUi, 4, kCalls, &acquire, &image) == XR_SUCCESS && image == 0,
          "concurrent test: fourth acquire");
    std::atomic<bool> waiter_done{false};
    std::chrono::nanoseconds waiter_elapsed{};
    std::thread waiter([&] {
        const auto t0 = std::chrono::steady_clock::now();
        Check(h.substitution.Wait(kUi, false, kCalls, &wait) == XR_SUCCESS, "concurrent test: unlocked shown wait");
        waiter_elapsed = std::chrono::steady_clock::now() - t0;
        waiter_done.store(true);
    });
    for (int i = 0; i < 2000 && h.substitution.ShownLayers().cpu_waits == 0; ++i) {
        Sleep(1);
    }
    Check(h.substitution.ShownLayers().cpu_waits == 1, "concurrent test: shown wait entered CPU wait");
    std::chrono::nanoseconds acquirer_elapsed{};
    std::thread acquirer([&] {
        std::uint32_t next_image = 0;
        const auto t0 = std::chrono::steady_clock::now();
        Check(h.substitution.Acquire(kUi, 3, kCalls, &acquire, &next_image) == XR_SUCCESS,
              "concurrent test: overlapping acquire on full swapchain");
        acquirer_elapsed = std::chrono::steady_clock::now() - t0;
    });
    Sleep(15);
    h.FinishGame(1);
    waiter.join();
    acquirer.join();
    Check(waiter_elapsed < std::chrono::milliseconds(85) && acquirer_elapsed < std::chrono::milliseconds(85),
          "concurrent waits both wake on fence signal without stealing each other's event (" +
              std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(waiter_elapsed).count()) + " ms, " +
              std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(acquirer_elapsed).count()) + " ms)");
    Check(h.substitution.Release(kUi, false, kCalls, &release) == XR_SUCCESS &&
              h.substitution.Wait(kUi, false, kCalls, &wait) == XR_SUCCESS &&
              h.substitution.Release(kUi, false, kCalls, &release) == XR_SUCCESS,
          "concurrent test: remaining acquisitions drain cleanly");
    h.Submit({kUi}, true);
    Check(h.runtime_marker.Reaches(h.runtime_queue), "concurrent test: runtime queue advances cleanly");
    std::cout << "Concurrent shown-layer wait and acquire event isolation passed\n";
}

// The game's queue waits for the runtime's after an image wait only where
// the runtime may have queued work for the image. On PimaxXR and Virtual
// Desktop's runtime that is only before each image's first wait (barriers at
// the first enumerate): after that, each wait made the game's next frame wait
// for every frame Frame Generation had queued on the runtime's queue, and a
// frame written just in time waits there for the game's last frame to be
// measured (a gate stands for it here). Other runtimes keep the wait.
void FirstUseOrderingTest(ID3D12Device* device, bool only_first_use) {
    Harness h(device);
    h.substitution.SetRuntimeQueuesOnlyFirstUse(only_first_use);
    // Each image waited for once.
    for (int i = 0; i < 3; ++i) h.Frame(kSource, true);
    Check(h.game_marker.Reaches(h.game.Get()) && h.runtime_marker.Reaches(h.runtime_queue), "the first frames run");
    ComPtr<ID3D12Fence> synthesis;
    Check(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&synthesis))), "synthesis gate");
    const test_gates::Guard guard(synthesis.Get());
    Check(SUCCEEDED(h.runtime_queue->Wait(synthesis.Get(), 1)), "a frame written just in time, still waiting");
    h.Frame(kSource, true);
    const bool game_ran = h.game_marker.Reaches(h.game.Get(), 200);
    if (only_first_use) {
        Check(game_ran, "an image waited for before does not make the game's queue wait for the runtime's");
        // A swapchain's first image: its first wait still orders the game's
        // queue after the runtime's.
        h.Frame(kUi, false);
        Check(!h.game_marker.Reaches(h.game.Get(), 50), "an image's first wait still waits for the runtime's queue");
    } else {
        Check(!game_ran, "another runtime's waits keep the game's queue after the runtime's");
    }
    Check(SUCCEEDED(synthesis->Signal(1)), "the frame's measurement is done");
    Check(h.runtime_marker.Reaches(h.runtime_queue) && h.game_marker.Reaches(h.game.Get()), "both queues run on");
    const Swapchain& source = h.runtime.chains.at(kSource);
    // The second acquire may come before the first release ("awaa..."): while
    // the first release still waits for the game's work, a free image is
    // acquired directly (AcquireDeferredRefusalBudgetTest). Which comes first
    // depends on when the game's queue runs; the runtime stub checks that
    // every wait is for the oldest acquired image and every release follows
    // its wait, so the order itself is checked either way.
    Check(source.calls.rfind("aw", 0) == 0 && source.calls.find("ww") == std::string::npos &&
              source.calls.find("rr") == std::string::npos,
          "the runtime's calls stay in order (" + source.calls + ")");
    std::cout << "Image waits ordered " << (only_first_use ? "at first use only" : "every time") << " passed\n";
}

void AcquireExhaustionTest(ID3D12Device* device) {
    Harness h(device);
    h.HoldGame(1);
    for (int i = 0; i < 2; ++i) h.Frame(kSource, true);
    const auto start = std::chrono::steady_clock::now();
    h.Frame(kSource, true);
    Check(std::chrono::steady_clock::now() - start < std::chrono::seconds(1), "acquire exhausts the CPU wait within its bound");
    Check(h.runtime.chains.at(kSource).calls == "awarwa", "exhaustion forwards just enough calls in runtime order");
    h.FinishGame(1);
    h.Submit({kSource}, false);
    Check(h.runtime_marker.Reaches(h.runtime_queue) && h.runtime.chains.at(kSource).acquired.empty(),
          "all exhausted-image hand-backs eventually drain without a queue cycle");
    std::cout << "Image exhaustion and deferred wait ordering passed\n";
}

// A full ring's acquire gives the oldest held-back release a bounded wait on
// the CPU before it orders the runtime's queue. A wait that timed out leaves
// the swapchain's event armed for its value: that work finishing later sets
// the event, which must not end the next acquire's wait for a newer release.
void AcquireStaleEventTest(ID3D12Device* device) {
    Harness h(device);
    h.HoldGame(1);
    h.Frame(kSource, true);
    h.HoldGame(2); // the later frames' work stays unfinished past the first's
    h.Frame(kSource, true); // hits image_count - 1 (2) acquired; waits for release 1 on next acquire
    h.Frame(kSource, true); // its wait for the first release times out
    Check(h.runtime.chains.at(kSource).calls == "awarwa", "the ring at image_count - 1 forwards the first release");
    Check(SUCCEEDED(h.gate->Signal(1)), "finish the first frame's GPU work");
    bool finished = false;
    for (int i = 0; i < 5000 && !finished; ++i) {
        finished = h.substitution.Describe().find("released=3/1 ") != std::string::npos;
        if (!finished) Sleep(1);
    }
    Check(finished, "the first release's work finishes alone: " + h.substitution.Describe());
    Sleep(20); // the fence sets the event armed for that work
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    std::uint32_t image = 0;
    const auto start = std::chrono::steady_clock::now();
    Check(h.substitution.Acquire(kSource, 3, kCalls, &acquire, &image) == XR_SUCCESS, "acquire from the full ring again");
    const auto waited = std::chrono::steady_clock::now() - start;
    const std::string& calls = h.runtime.chains.at(kSource).calls;
    Check(waited >= std::chrono::milliseconds(90) && waited < std::chrono::seconds(1) && calls == "awarwarwa",
          "the second release gets its own bounded wait, not the first one's stale wake-up (" +
              std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(waited).count()) + " ms, " + calls +
              ")");
    h.FinishGame(2);
    Check(h.runtime_marker.Reaches(h.runtime_queue), "the runtime's queue runs on once the work has finished");
    std::cout << "Acquire's bounded wait after a stale wake-up passed\n";
}

void BusyDiagnosticsTest(ID3D12Device* device) {
    Harness h(device);
    h.runtime.release_entered = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    h.runtime.release_resume = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Check(h.runtime.release_entered && h.runtime.release_resume, "runtime stall events");
    std::thread application([&] { h.Frame(kSource, false); });
    Check(WaitForSingleObject(h.runtime.release_entered, 5000) == WAIT_OBJECT_0, "runtime call is held under the swapchain mutex");
    const auto start = std::chrono::steady_clock::now();
    const std::string snapshot = h.substitution.Describe();
    Check(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(250) &&
              snapshot.find("calls=busy") != std::string::npos,
          "diagnostics do not wait for a held downstream call: " + snapshot);
    SetEvent(h.runtime.release_resume);
    application.join();
    CloseHandle(h.runtime.release_entered);
    CloseHandle(h.runtime.release_resume);
    h.runtime.release_entered = h.runtime.release_resume = nullptr;
    Check(h.substitution.Describe().find("released=1/") != std::string::npos &&
              h.Chain(kSource).find("heldReleases=0") != std::string::npos,
          "diagnostics identify the queue and swapchain once the held call returns");
    std::cout << "Nonblocking queue stall diagnostics passed\n";
}

} // namespace

int main(int argc, char** argv) {
    const Environment queue_choice("VECTORXR_FRAMEGEN_QUEUE", "");
    const Environment shown_choice("VECTORXR_FRAMEGEN_SHOWN_LAYERS", "");
    const bool hardware = argc > 1 && std::string(argv[1]) == "hw";
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
        debug->EnableDebugLayer();
    } else {
        std::cout << "Direct3D 12 debug layer unavailable; behavioral checks still run\n";
    }
    ComPtr<IDXGIFactory4> factory;
    Check(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))), "DXGI factory");
    ComPtr<IDXGIAdapter1> adapter;
    if (hardware) {
        std::string why;
        adapter = test_adapter::FindDxgiAdapter(static_cast<IDXGIFactory1*>(factory.Get()),
                                              test_adapter::Wanted().value_or(""), why);
        if (!adapter) {
            std::cout << "SKIPPED: " << why << '\n';
            return 77;
        }
    } else {
        Check(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))), "WARP adapter");
    }
    DXGI_ADAPTER_DESC1 description{};
    adapter->GetDesc1(&description);
    std::cout << "Queue harness: " << test_adapter::Utf8(description.Description) << '\n';
    ComPtr<ID3D12Device> device;
    Check(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))), "Direct3D 12 device");
    FrameGenQueueSubstitution inactive;
    Check(inactive.Describe() == "not substituted", "inactive queue diagnostics");
    const char* no_stall = std::getenv("FG_TEST_NO_STALL");
    if (!no_stall || std::string(no_stall) != "1") {
        StoppedSourceTest(device.Get());
        StoppedShownLayerTest(device.Get());
        PassThroughUnderLoadTest(device.Get());
        FirstShownImageTest(device.Get());
        ShownLayerPipelinedWaitTest(device.Get());
        ShownLayerConcurrentWaitAcquireTest(device.Get());
        AcquireExhaustionTest(device.Get());
        AcquireStaleEventTest(device.Get());
        DeferredCallRetryTest(device.Get());
        AcquireDeferredRefusalBudgetTest(device.Get());
        FirstUseOrderingTest(device.Get(), false);
        FirstUseOrderingTest(device.Get(), true);
    } else {
        std::cout << "FG_TEST_NO_STALL=1: skipped GPU fence-hold controls\n";
    }
    // Audit 2.3b: a runtime capping simultaneous acquires at image_count - 1
    // (2 on a 3-image swapchain) must never see a 3rd acquire while a prior
    // lazy release is still held behind an unfinished GPU fence.
    {
        Harness h(device.Get());
        h.runtime.chains.at(kSource).max_acquired = 2;
        h.HoldGame(1);
        h.Frame(kSource, true);
        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        std::uint32_t a = 0, b = 0;
        Check(h.substitution.Acquire(kSource, 3, kCalls, &acquire, &a) == XR_SUCCESS, "2.3b: Acquire(A)");
        Check(h.substitution.Acquire(kSource, 3, kCalls, &acquire, &b) == XR_SUCCESS,
              "2.3b: Acquire(B) flushes oldest lazy release instead of failing with -37");
        Check(h.runtime.chains.at(kSource).acquire_attempts == 3 &&
                  h.runtime.chains.at(kSource).acquired.size() == 2 &&
                  h.runtime.chains.at(kSource).releases == 1,
              "2.3b: no rejected acquire attempt against image_count - 1 cap");
        h.FinishGame(1);
        h.Submit({kSource}, false);
    }
    DirectCallRetryTest(device.Get());
    BusyDiagnosticsTest(device.Get());
    Check(SUCCEEDED(device->GetDeviceRemovedReason()), "queue tests leave the device healthy");
    ComPtr<ID3D12InfoQueue> messages;
    if (SUCCEEDED(device.As(&messages))) {
        const UINT64 count = messages->GetNumStoredMessagesAllowedByRetrievalFilter();
        for (UINT64 index = 0; index < count; ++index) {
            SIZE_T bytes = 0;
            messages->GetMessage(index, nullptr, &bytes);
            std::vector<std::uint8_t> storage(bytes);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            Check(SUCCEEDED(messages->GetMessage(index, message, &bytes)), "read Direct3D 12 validation message");
            Check(message->Severity != D3D12_MESSAGE_SEVERITY_CORRUPTION && message->Severity != D3D12_MESSAGE_SEVERITY_ERROR,
                  "Direct3D 12 validation: " + std::string(message->pDescription));
        }
    }
    return 0;
}
