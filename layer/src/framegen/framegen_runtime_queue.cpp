#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <vulkan/vulkan_core.h>
#include <wrl/client.h>
#include <openxr/openxr_platform.h>

#include "depthxr/framegen_runtime_queue.h"

#include "depthxr/framegen_gpu.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace depthxr {

using Microsoft::WRL::ComPtr;

namespace {

// A held-back wait reaches the runtime once the release before it has. The
// runtime shows none of the swapchain's images by then (of a layer it shows,
// not the image waited for: it has a newer release, Wait), so it returns at
// once; bounded all the same, retried at the next call when it is not.
constexpr XrDuration kHeldBackWaitTimeout = 1'000'000'000;
constexpr DWORD kReleaseWaitMs = 100;

} // namespace

struct FrameGenQueueSubstitution::Impl {
    ComPtr<ID3D12CommandQueue> game;    // the application's queue
    ComPtr<ID3D12CommandQueue> runtime; // the queue the runtime was given
    // Game work before a release, for the runtime's queue; the runtime's work
    // after a wait, for the game's.
    ComPtr<ID3D12Fence> released;
    ComPtr<ID3D12Fence> handed_back;
    std::mutex mutex; // the swapchain map, the fence values (in queue order) and the log
    UINT64 released_value{0};
    UINT64 handed_back_value{0};
    std::function<void(const std::string&)> log;
    int failures{0};
    // Shown layers are lazy (Prepare), and what that did (ShownLayerCounts).
    bool shown_layers_lazy{false};
    // VECTORXR_FRAMEGEN_AFTER_WAIT=off: the game's queue does not wait for the
    // runtime's after its image waits (research).
    bool after_wait{true};
    // SetRuntimeQueuesOnlyFirstUse.
    bool only_first_use{false};
    std::atomic<std::uint64_t> unordered_waits{0}; // waits it left unordered
    std::atomic<std::uint64_t> shown_releases{0};
    std::atomic<std::uint64_t> shown_cpu_waits{0};
    std::atomic<std::uint64_t> shown_gpu_waits{0};

    // An application call held back: a release (after the game's work up
    // to `value` on the `released` fence) or a wait.
    struct Call {
        bool wait{false};
        UINT64 value{0};
    };
    // Per application swapchain. `calls` keeps the runtime's calls on it in
    // order and guards the rest; taken before `mutex`.
    struct Swapchain {
        std::mutex calls;
        std::deque<Call> held_back;
        std::uint32_t releases{0};     // releases in `held_back`
        std::uint32_t held{0};         // acquired by the application, not released by it
        std::uint32_t image_count{0};  // as acquiring last said
        std::uint32_t acquire_limit{0}; // tighter cap learned from runtime -37 (0 = image_count - 1)
        std::uint32_t direct_waits{0}; // waits not held back: an image was shown since
        bool shown_lazily{false};      // the frame showing it last did so lazily (Flush)
        bool runtime_released{false};  // the runtime got a release of it
        // Which image the runtime shows (a layer it shows lazily, Wait):
        // the images it handed out and has no release of yet (in its order),
        // those the application has not waited for, the runtime's releases
        // so far, and the one (counted so) that last released each image.
        std::deque<std::uint32_t> runtime_acquired;
        std::deque<std::uint32_t> unwaited;
        std::uint64_t forwarded{0};
        std::vector<std::uint64_t> released_as;
        // Images whose first wait ordered the game's queue (AfterWait; under `mutex`).
        std::vector<bool> ordered;
    };
    std::unordered_map<XrSwapchain, std::shared_ptr<Swapchain>> swapchains;
    std::vector<HANDLE> events; // reusable auto-reset fence wait events (under `mutex`)

    ~Impl() {
        for (const HANDLE event : events) {
            if (event) CloseHandle(event);
        }
    }

    HANDLE TakeEvent() {
        {
            std::scoped_lock lock(mutex);
            if (!events.empty()) {
                const HANDLE event = events.back();
                events.pop_back();
                ResetEvent(event);
                return event;
            }
        }
        return CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    void ReturnEvent(HANDLE event) {
        if (!event) return;
        std::scoped_lock lock(mutex);
        events.push_back(event);
    }

    // Bounded CPU wait on `released` reaching `value`, using a dedicated event
    // so concurrent unlocked waits cannot race on or steal an auto-reset signal.
    // An event returned after a timeout may still fire for its earlier value;
    // the completion-value loop ignores stale wake-ups.
    void WaitForRelease(UINT64 value) {
        const HANDLE event = TakeEvent();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kReleaseWaitMs);
        if (event && SUCCEEDED(released->SetEventOnCompletion(value, event))) {
            for (auto now = std::chrono::steady_clock::now();
                 released->GetCompletedValue() < value && now < deadline;
                 now = std::chrono::steady_clock::now()) {
                const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
                WaitForSingleObject(event, static_cast<DWORD>(left.count()));
            }
        }
        ReturnEvent(event);
    }

    std::shared_ptr<Swapchain> Find(XrSwapchain swapchain, bool create) {
        std::scoped_lock lock(mutex);
        const auto it = swapchains.find(swapchain);
        if (it != swapchains.end()) {
            return it->second;
        }
        return create ? (swapchains[swapchain] = std::make_shared<Swapchain>()) : nullptr;
    }

    // Marks the game's work so far on its queue.
    UINT64 MarkGameWork() {
        std::scoped_lock lock(mutex);
        const UINT64 value = ++released_value;
        game->Signal(released.Get(), value);
        return value;
    }

    void Note(XrResult result, const char* call) {
        if (XR_SUCCEEDED(result)) {
            return;
        }
        std::function<void(const std::string&)> report;
        {
            std::scoped_lock lock(mutex);
            if (++failures > 5 || !log) return;
            report = log;
        }
        report(std::string("Frame Generation: the runtime refused a held-back ") + call + " of a game image (" +
               std::to_string(result) + ").");
    }

    enum class Until {
        kDone,     // releases whose work has run (and the waits after them)
        kReleases, // every release (the runtime's queue waiting for its work); later waits stay
        kAll,      // everything
        kAcquire,  // make room for one acquire; only poll subsequent waits
    };
    // Forwards held-back calls from the oldest (holding `state.calls`).
    // A refused call stays at the front for retry. A later call cannot
    // overtake it in the runtime's acquisition order.
    XrResult Forward(XrSwapchain swapchain, Swapchain& state, const Calls& next, Until until,
                     bool force_release = false) {
        if (state.held_back.empty()) return XR_SUCCESS;
        UINT64 done = released->GetCompletedValue();
        // OpenXR allows a runtime to keep one swapchain image (typically the
        // latest released one for reprojection), capping simultaneous acquires
        // at image_count - 1. Apply that preemptively for 3+ image swapchains;
        // on 2-image swapchains (e.g. shown-lazily UI quads), keep allowing the
        // 2nd acquire so Wait() can run its unlocked CPU wait (2026-11-01), and
        // fall back to acquire_limit = 1 via the -37 flush-and-retry path if the
        // runtime reserves one image. Without an enumerated count, one real
        // release still guarantees room (audit 2.3b).
        const std::uint32_t safe_limit = state.image_count > 2 ? state.image_count - 1 : state.image_count;
        const std::uint32_t limit =
            state.acquire_limit && (!safe_limit || state.acquire_limit < safe_limit) ? state.acquire_limit : safe_limit;
        bool needs_release = until == Until::kAcquire && state.releases &&
                             (force_release || !limit || state.runtime_acquired.size() >= limit);
        XrResult result = XR_SUCCESS;
        while (!state.held_back.empty()) {
            const Call call = state.held_back.front();
            const bool optional = until == Until::kAcquire && !needs_release;
            if (call.wait) {
                if (until == Until::kReleases && state.releases == 0) break;
                XrSwapchainImageWaitInfo info{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                // Acquire can get a real index while a separate, earlier wait
                // is pending if the runtime already has a spare image.
                info.timeout = optional ? 0 : kHeldBackWaitTimeout;
                result = next.wait(swapchain, &info);
                if (result == XR_TIMEOUT_EXPIRED) {
                    if (optional) return XR_SUCCESS;
                    // This older image timed out, not the application's
                    // current wait. Acquire and release have no timeout result.
                    Note(XR_ERROR_RUNTIME_FAILURE, "wait (timed out; retried)");
                    return XR_ERROR_RUNTIME_FAILURE;
                }
                Note(result, "wait");
                if (XR_FAILED(result)) break;
                state.held_back.pop_front();
                continue;
            }
            if (call.value > done) {
                if (until == Until::kDone || optional) break;
                if (until == Until::kAcquire) {
                    // The ring is full. Give the oldest release a bounded
                    // chance to finish before ordering the runtime queue.
                    WaitForRelease(call.value);
                    done = released->GetCompletedValue();
                }
                if (call.value > done && FAILED(runtime->Wait(released.Get(), call.value))) {
                    Note(XR_ERROR_RUNTIME_FAILURE, "queue wait before release");
                    return XR_ERROR_RUNTIME_FAILURE;
                }
            }
            XrSwapchainImageReleaseInfo info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            result = next.release(swapchain, &info);
            Note(result, "release");
            if (XR_FAILED(result)) break;
            Released(state);
            state.held_back.pop_front();
            --state.releases;
            needs_release = false;
        }
        if (until == Until::kAcquire && !needs_release && result != XR_ERROR_SESSION_LOST &&
            result != XR_ERROR_INSTANCE_LOST && result != XR_ERROR_HANDLE_INVALID) {
            // A recoverable refusal stays at the head, but the runtime
            // can still hand out the next available image.
            return XR_SUCCESS;
        }
        return result;
    }

    // The runtime got a release (holding `state.calls`): of the image it
    // handed out earliest.
    static constexpr std::uint32_t kUnknownImage = ~std::uint32_t{0};
    static void Released(Swapchain& state) {
        state.runtime_released = true;
        ++state.forwarded;
        if (state.runtime_acquired.empty()) return;
        const std::uint32_t image = state.runtime_acquired.front();
        state.runtime_acquired.pop_front();
        if (image == kUnknownImage) return;
        if (image >= state.released_as.size()) state.released_as.resize(image + 1);
        state.released_as[image] = state.forwarded;
    }

    // Whether `image` is the newest the runtime has of the swapchain (holding
    // `state.calls`): a frame showing the layer shows it. Unknown: as if so.
    static bool NewestShown(const Swapchain& state, std::uint32_t image) {
        return image == kUnknownImage || (image < state.released_as.size() && state.released_as[image] != 0 &&
                                          state.released_as[image] == state.forwarded);
    }

    // Held-back releases whose work has not run (holding `state.calls`).
    std::uint64_t Pending(const Swapchain& state) {
        const UINT64 done = released->GetCompletedValue();
        return static_cast<std::uint64_t>(
            std::count_if(state.held_back.begin(), state.held_back.end(),
                          [&](const Call& call) { return !call.wait && call.value > done; }));
    }

    // After the runtime handed an image back: anything it queued for the
    // image runs before the game's rendering into it. A runtime that queues
    // work for an image only before its first wait (only_first_use): only
    // then (and for an image not known).
    void AfterWait(Swapchain* state, std::uint32_t image) {
        if (!after_wait) return;
        std::scoped_lock lock(mutex);
        if (only_first_use && state && image != kUnknownImage) {
            if (image >= state->ordered.size()) state->ordered.resize(image + 1, false);
            if (state->ordered[image]) {
                ++unordered_waits;
                return;
            }
            state->ordered[image] = true;
        }
        const UINT64 value = ++handed_back_value;
        runtime->Signal(handed_back.Get(), value);
        game->Wait(handed_back.Get(), value);
    }

    XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO};
    FrameGenRuntimeQueue marker;
};

FrameGenQueueSubstitution::FrameGenQueueSubstitution() = default;
FrameGenQueueSubstitution::~FrameGenQueueSubstitution() {
    // Process teardown: the device may be gone, so nothing is waited for.
    if (impl_) {
        impl_->runtime.Detach();
        impl_->game.Detach();
        impl_->released.Detach();
        impl_->handed_back.Detach();
    }
}

const XrSessionCreateInfo* FrameGenQueueSubstitution::Prepare(const XrSessionCreateInfo* info, std::string& note,
                                                               bool shown_layers_lazy) {
    Reset();
    note.clear();
    if (!info || !info->next) {
        return info;
    }
    const auto* first = static_cast<const XrBaseInStructure*>(info->next);
    bool d3d12 = false;
    for (auto* base = first; base; base = base->next) {
        d3d12 = d3d12 || base->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR;
    }
    if (!d3d12) {
        return info;
    }
    if (first->type != XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) {
        note = "Frame Generation keeps the game's Direct3D 12 queue for the runtime: its graphics binding is not the "
               "first structure of the session's create info.";
        return info;
    }
    if (const char* queue = std::getenv("VECTORXR_FRAMEGEN_QUEUE"); queue && std::string(queue) == "game") {
        note = "Frame Generation keeps the game's Direct3D 12 queue for the runtime (VECTORXR_FRAMEGEN_QUEUE=game).";
        return info;
    }
    const auto& binding = *reinterpret_cast<const XrGraphicsBindingD3D12KHR*>(first);
    const char* shown_layers = std::getenv("VECTORXR_FRAMEGEN_SHOWN_LAYERS");
    if (!binding.device || !binding.queue || binding.queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return info;
    }
    auto impl = std::make_unique<Impl>();
    D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_HIGH,
                                  D3D12_COMMAND_QUEUE_FLAG_NONE, binding.queue->GetDesc().NodeMask};
    if (FAILED(binding.device->CreateCommandQueue(&desc, IID_PPV_ARGS(&impl->runtime))) ||
        FAILED(binding.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&impl->released))) ||
        FAILED(binding.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&impl->handed_back)))) {
        note = "Frame Generation keeps the game's Direct3D 12 queue for the runtime: a queue of its own could not "
               "be created.";
        return info;
    }
    impl->runtime->SetName(L"VectorXR Frame Generation");
    impl->game = binding.queue;
    impl->binding = binding;
    impl->binding.queue = impl->runtime.Get();
    impl->info = *info;
    impl->info.next = &impl->binding;
    impl->marker.d3d12_queue = impl->runtime.Get();
    impl->log = log_;
    const std::string shown_choice = shown_layers ? shown_layers : "";
    impl->shown_layers_lazy = shown_choice == "lazy" || (shown_layers_lazy && shown_choice != "off");
    const char* after_wait = std::getenv("VECTORXR_FRAMEGEN_AFTER_WAIT");
    impl->after_wait = !(after_wait && std::string(after_wait) == "off");
    impl_ = std::move(impl);
    note = "Frame Generation gives the runtime a Direct3D 12 queue of its own: frames it writes reach the runtime "
           "as soon as they are written, not after the game's queued work; the game's images are kept in order "
           "across the two queues.";
    return &impl_->info;
}

bool FrameGenQueueSubstitution::Active() const {
    return impl_ != nullptr;
}

void FrameGenQueueSubstitution::SetLog(std::function<void(const std::string&)> log) {
    log_ = std::move(log);
    if (impl_) {
        std::scoped_lock lock(impl_->mutex);
        impl_->log = log_;
    }
}

void FrameGenQueueSubstitution::SetRuntimeQueuesOnlyFirstUse(bool only_first_use) {
    if (impl_) {
        std::scoped_lock lock(impl_->mutex);
        impl_->only_first_use = only_first_use;
    }
}

const void* FrameGenQueueSubstitution::FrameGenChain(const void* game_chain) {
    if (!impl_) {
        return game_chain;
    }
    impl_->marker.next = game_chain;
    return &impl_->marker;
}

const void* FrameGenQueueSubstitution::RuntimeChain() const {
    return impl_ ? static_cast<const void*>(&impl_->binding) : nullptr;
}

XrResult FrameGenQueueSubstitution::Acquire(XrSwapchain swapchain, std::uint32_t image_count, const Calls& next,
                                            const XrSwapchainImageAcquireInfo* info, std::uint32_t* index) {
    if (!impl_) {
        return next.acquire(swapchain, info, index);
    }
    const auto state = impl_->Find(swapchain, true);
    std::scoped_lock calls(state->calls);
    if (image_count) {
        state->image_count = image_count;
    }
    const XrResult forwarded = impl_->Forward(swapchain, *state, next, Impl::Until::kAcquire);
    if (XR_FAILED(forwarded)) return forwarded;
    XrResult result = next.acquire(swapchain, info, index);
    if (result == XR_ERROR_CALL_ORDER_INVALID && state->releases > 0) {
        // Runtimes that reserve more than one image (e.g. image_count - 2)
        // refuse the acquire with -37. Record the observed cap, flush one
        // held-back release in FIFO order, and retry once (audit 2.3b).
        const auto observed = static_cast<std::uint32_t>(state->runtime_acquired.size());
        if (!state->acquire_limit || observed < state->acquire_limit) {
            state->acquire_limit = observed;
        }
        const XrResult retried_flush = impl_->Forward(swapchain, *state, next, Impl::Until::kAcquire, true);
        if (XR_FAILED(retried_flush)) return retried_flush;
        result = next.acquire(swapchain, info, index);
    }
    if (XR_SUCCEEDED(result)) {
        ++state->held;
        state->runtime_acquired.push_back(index ? *index : Impl::kUnknownImage);
        state->unwaited.push_back(index ? *index : Impl::kUnknownImage);
    }
    return result;
}

XrResult FrameGenQueueSubstitution::Wait(XrSwapchain swapchain, bool lazy, const Calls& next,
                                         const XrSwapchainImageWaitInfo* info) {
    if (!impl_) {
        return next.wait(swapchain, info);
    }
    const auto state = impl_->Find(swapchain, false);
    // The image waited for: the application's oldest acquired.
    std::uint32_t image = Impl::kUnknownImage;
    bool had_image = false;
    if (state) {
        std::unique_lock calls(state->calls);
        if (!state->unwaited.empty()) {
            had_image = true;
            image = state->unwaited.front();
            state->unwaited.pop_front();
        }
        impl_->Forward(swapchain, *state, next, Impl::Until::kDone);
        if (!state->held_back.empty() && lazy && !state->direct_waits) {
            // A release before it is still held back: so is this wait.
            state->held_back.push_back({true, 0});
            calls.unlock();
            impl_->AfterWait(state.get(), image);
            return XR_SUCCESS;
        }
        if (state->shown_lazily && state->releases) {
            // A layer the runtime shows: the releases before this wait go
            // first, once their work has run, only as far as the runtime
            // needs: while it has a release of another image newer than the
            // waited image's last, no frame showing the layer shows that
            // image, and the wait is held back behind them (as a lazy
            // swapchain's; the game's queue still waits for the runtime's
            // work queued so far, AfterWait). Waiting for the newest instead
            // made the game's next frame wait for its whole last frame's GPU
            // work: a GPU-bound game's GPU idled through its CPU work (an
            // OpenKneeboard or game interface quad at 2026-11-01: 32 fps
            // engaged against 48 passing through). Otherwise (the image is
            // the newest the runtime has, or unknown) the oldest release (the
            // newest when the image is unknown) is waited for on the CPU
            // without `calls` (a frame showing the layer meanwhile takes what
            // has run), on the runtime's queue only when that takes too long.
            const auto oldest = std::find_if(state->held_back.begin(), state->held_back.end(),
                                             [](const Impl::Call& call) { return !call.wait; });
            const auto newest = std::find_if(state->held_back.rbegin(), state->held_back.rend(),
                                             [](const Impl::Call& call) { return !call.wait; });
            const UINT64 value = image == Impl::kUnknownImage ? newest->value : oldest->value;
            if (Impl::NewestShown(*state, image) && value > impl_->released->GetCompletedValue()) {
                ++impl_->shown_cpu_waits;
                calls.unlock();
                impl_->WaitForRelease(value);
                calls.lock();
                impl_->Forward(swapchain, *state, next, Impl::Until::kDone);
            }
            if (state->releases && !Impl::NewestShown(*state, image)) {
                state->held_back.push_back({true, 0});
                calls.unlock();
                impl_->AfterWait(state.get(), image);
                return XR_SUCCESS;
            }
            impl_->shown_gpu_waits += impl_->Pending(*state);
        }
        const XrResult forwarded = impl_->Forward(swapchain, *state, next, Impl::Until::kAll);
        if (XR_FAILED(forwarded)) {
            if (had_image) state->unwaited.push_front(image);
            return forwarded;
        }
        if (state->direct_waits) {
            --state->direct_waits;
        }
        // Nothing is held back now, and only this thread holds calls back on
        // the swapchain: the wait (which may block) goes without `calls`.
    }
    const XrResult result = next.wait(swapchain, info);
    if (XR_SUCCEEDED(result) && result != XR_TIMEOUT_EXPIRED) {
        impl_->AfterWait(state.get(), image);
    } else if (had_image) {
        // The runtime has not handed this image back. The next wait names
        // this acquisition again even when more were acquired behind it.
        std::scoped_lock calls(state->calls);
        state->unwaited.push_front(image);
    }
    return result;
}

XrResult FrameGenQueueSubstitution::Release(XrSwapchain swapchain, bool lazy, const Calls& next,
                                            const XrSwapchainImageReleaseInfo* info) {
    if (!impl_) {
        return next.release(swapchain, info);
    }
    const auto state = impl_->Find(swapchain, true);
    std::scoped_lock calls(state->calls);
    const UINT64 value = impl_->MarkGameWork();
    if (lazy || state->shown_lazily) {
        if (!lazy) ++impl_->shown_releases;
        if (state->held) --state->held;
        state->held_back.push_back({false, value});
        ++state->releases;
        impl_->Forward(swapchain, *state, next, Impl::Until::kDone);
        return XR_SUCCESS;
    }
    const XrResult forwarded = impl_->Forward(swapchain, *state, next, Impl::Until::kAll);
    if (XR_FAILED(forwarded)) return forwarded;
    if (FAILED(impl_->runtime->Wait(impl_->released.Get(), value))) return XR_ERROR_RUNTIME_FAILURE;
    const XrResult result = next.release(swapchain, info);
    if (XR_SUCCEEDED(result)) {
        if (state->held) --state->held;
        Impl::Released(*state);
    }
    return result;
}

void FrameGenQueueSubstitution::Flush(XrSwapchain swapchain, const Calls& next, bool shown_lazily) {
    if (!impl_) {
        return;
    }
    if (const auto state = impl_->Find(swapchain, false)) {
        std::scoped_lock calls(state->calls);
        state->shown_lazily = shown_lazily && impl_->shown_layers_lazy;
        if (state->shown_lazily && state->runtime_released) {
            // The runtime shows the newest of its images whose work has run.
            impl_->Forward(swapchain, *state, next, Impl::Until::kDone);
        } else {
            if (state->shown_lazily) impl_->shown_gpu_waits += impl_->Pending(*state);
            impl_->Forward(swapchain, *state, next, Impl::Until::kReleases);
        }
        state->direct_waits = state->image_count ? state->image_count : 3;
    }
}

void FrameGenQueueSubstitution::Forget(XrSwapchain swapchain) {
    if (!impl_) {
        return;
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->swapchains.erase(swapchain);
}

bool FrameGenQueueSubstitution::ShownLayersLazy() const {
    return impl_ && impl_->shown_layers_lazy;
}

FrameGenQueueSubstitution::ShownLayerCounts FrameGenQueueSubstitution::ShownLayers() const {
    ShownLayerCounts counts;
    if (impl_) {
        counts.releases = impl_->shown_releases.load();
        counts.cpu_waits = impl_->shown_cpu_waits.load();
        counts.gpu_waits = impl_->shown_gpu_waits.load();
    }
    return counts;
}

std::string FrameGenQueueSubstitution::ShownLayersSummary() const {
    if (!ShownLayersLazy()) {
        return {};
    }
    const ShownLayerCounts counts = ShownLayers();
    return "Frame Generation's shown layers at session end (lazy): lazyReleases=" +
           std::to_string(counts.releases) + " cpuWaits=" + std::to_string(counts.cpu_waits) +
           " runtimeQueueWaits=" + std::to_string(counts.gpu_waits) + ".";
}

std::string FrameGenQueueSubstitution::Describe() const {
    if (!impl_) {
        return "not substituted";
    }
    // Runtime calls can hold a swapchain's calls mutex while the runtime
    // stalls. Diagnostics must not join that stall, nor reverse the normal
    // calls -> mutex lock order by waiting on calls under mutex.
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock) {
        return "queue state busy";
    }
    std::ostringstream text;
    text << "released=" << impl_->released_value << '/' << impl_->released->GetCompletedValue()
         << " handedBack=" << impl_->handed_back_value << '/' << impl_->handed_back->GetCompletedValue();
    if (impl_->only_first_use) text << " unorderedWaits=" << impl_->unordered_waits.load();
    std::vector<std::pair<XrSwapchain, std::shared_ptr<Impl::Swapchain>>> swapchains(impl_->swapchains.begin(),
                                                                                impl_->swapchains.end());
    lock.unlock();
    std::sort(swapchains.begin(), swapchains.end(), [](const auto& a, const auto& b) {
        return reinterpret_cast<std::uintptr_t>(a.first) < reinterpret_cast<std::uintptr_t>(b.first);
    });
    for (const auto& [swapchain, state] : swapchains) {
        text << " [swapchain=" << reinterpret_cast<std::uintptr_t>(swapchain);
        std::unique_lock calls(state->calls, std::try_to_lock);
        if (!calls) {
            text << " calls=busy]";
            continue;
        }
        const auto oldest = std::find_if(state->held_back.begin(), state->held_back.end(),
                                         [](const Impl::Call& call) { return !call.wait; });
        const auto waits = std::count_if(state->held_back.begin(), state->held_back.end(),
                                         [](const Impl::Call& call) { return call.wait; });
        text << " heldWaits=" << waits << " heldReleases=" << state->releases
             << " oldest=" << (oldest != state->held_back.end() ? oldest->value : 0)
             << " held=" << state->held << " images=" << state->image_count
             << " directWaits=" << state->direct_waits << " shownLazily=" << state->shown_lazily
             << " runtimeReleased=" << state->runtime_released << ']';
    }
    return text.str();
}

void FrameGenQueueSubstitution::Reset() {
    if (!impl_) {
        return;
    }
    // Everything queued on the runtime's queue finishes before it goes.
    ComPtr<ID3D12Fence> done;
    ComPtr<ID3D12Device> device;
    if (SUCCEEDED(impl_->runtime->GetDevice(IID_PPV_ARGS(&device))) &&
        SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done))) &&
        SUCCEEDED(impl_->runtime->Signal(done.Get(), 1))) {
        const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (event && SUCCEEDED(done->SetEventOnCompletion(1, event))) {
            WaitForSingleObject(event, 2000);
        }
        if (event) CloseHandle(event);
    }
    if (!done || done->GetCompletedValue() < 1) {
        // Work still queued may use them: kept for the process.
        impl_->runtime.Detach();
        impl_->released.Detach();
        impl_->handed_back.Detach();
    }
    impl_.reset();
}

} // namespace depthxr
