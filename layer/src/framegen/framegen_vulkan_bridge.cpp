#include <windows.h>
#include <d3d11.h> // for openxr_platform.h's Direct3D 11 types only
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vulkan/vulkan_core.h>
#include <vulkan/vulkan_win32.h>
#include <openxr/openxr_platform.h>

#include "depthxr/framegen_vulkan_bridge.h"
#include "depthxr/framegen_trace.h"

#include "depthxr/config_path.h"
#include "depthxr/framegen_plan.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <unordered_map>
#include <utility>

// The Vulkan bridge's GPU parts: the Direct3D 12 device, queue and shared
// fences, the twins imported into the game's Vulkan device, the submissions on
// the game's queue and the copies on the bridge's. Its pure parts are in
// framegen_vulkan_formats.cpp.

namespace depthxr {
namespace {
using Microsoft::WRL::ComPtr;

// How long retiring waits for either queue, at teardown and when a swapchain
// is destroyed.
constexpr DWORD kRetireWaitMs = 2000;
// Recordings of an image's copy kept at most: a recording is executed again
// only once its last execution is done (D3D12 forbids executing a command
// list still pending), and each image needs another only while its earlier
// copies are still queued.
constexpr std::size_t kCopyRecordings = 4;
// How long a release waits for a recording when all of them are queued
// still: the bridge's queue is that far behind only when stalled.
constexpr DWORD kRecordingWaitMs = 100;
// Fences for the submissions on the game's queue: made at Begin, and more on
// demand (a fence is reused only once it signalled, never waited for), up to
// the cap; past it a submission goes without one (a later fenced submission
// covers it).
constexpr std::uint32_t kInitialFences = 16;
constexpr std::uint32_t kMaxFences = 64;
// Timing samples kept for the summary's percentiles: the most recent ones
// (about 3.7 s of submits). Each summary's maximum covers its whole window.
constexpr std::size_t kTimingSamples = 1024;
// The depth probe (VECTORXR_FRAMEGEN_DEPTH_BRIDGE_PROBE=1, research): a grid
// of this many texels a side of each slice, read about once a second.
constexpr std::uint32_t kProbeGrid = 32;
constexpr std::uint32_t kProbePoints = kProbeGrid * kProbeGrid;
constexpr std::chrono::milliseconds kProbeInterval{1000};
constexpr std::chrono::milliseconds kProbeDescribeInterval{5000};
// The depth timing check (LateDepth): about once a second
// (VECTORXR_VULKAN_BRIDGE_DEPTH_CHECK_MS), a grid like the probe's, at a
// hand-over and at the swapchain's next acquire. Depth found only at the
// acquire this many checks in a row is taken from there; once taken, this
// many checks in a row with depth nowhere give it up.
constexpr std::chrono::milliseconds kLateCheckInterval{1000};
constexpr int kLateAfterChecks = 2;
constexpr int kLateQuietChecks = 3;

std::string Hex(std::uint64_t value) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "0x%llX", static_cast<unsigned long long>(value));
    return buffer;
}

std::string Failure(const char* operation, HRESULT hr) {
    return std::string(operation) + " failed (hr=" + Hex(static_cast<std::uint32_t>(hr)) + ")";
}

std::string VkFailure(const char* operation, VkResult result) {
    return std::string(operation) + " failed (VkResult " + std::to_string(static_cast<int>(result)) + ")";
}

std::string LuidText(const LUID& luid) {
    return Hex(static_cast<std::uint32_t>(luid.HighPart)) + ":" + Hex(luid.LowPart);
}

bool SameLuid(const LUID& a, const LUID& b) {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

std::string Utf8(const wchar_t* text) {
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1) return {};
    std::string result(static_cast<std::size_t>(bytes - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), bytes, nullptr, nullptr);
    return result;
}

std::string VersionText(std::uint32_t version) {
    return std::to_string(VK_API_VERSION_MAJOR(version)) + "." + std::to_string(VK_API_VERSION_MINOR(version)) + "." +
           std::to_string(VK_API_VERSION_PATCH(version));
}

bool IsDepthFormat(VkFormat format) {
    switch (format) {
    case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return true;
    default:
        return false;
    }
}

bool HasStencil(VkFormat format) {
    return format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

// The UNORM member of an sRGB format (VK_FORMAT_UNDEFINED for others).
VkFormat UnormOf(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R8G8B8A8_SRGB:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_SRGB:
        return VK_FORMAT_B8G8R8A8_UNORM;
    default:
        return VK_FORMAT_UNDEFINED;
    }
}

// A DXGI format's typeless family; depth formats belong to the family of
// their typeless storage. The runtime's images and the twins must share one.
DXGI_FORMAT Family(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return DXGI_FORMAT_R32G32B32A32_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_R16_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32G8X24_TYPELESS;
    default:
        // Formats without a family (R11G11B10_FLOAT) are their own.
        return format;
    }
}

bool WaitFence(ID3D12Fence* fence, UINT64 value, DWORD timeout_ms) {
    if (!fence || fence->GetCompletedValue() >= value) {
        return true;
    }
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) {
        return false;
    }
    if (SUCCEEDED(fence->SetEventOnCompletion(value, event))) {
        WaitForSingleObject(event, timeout_ms);
    }
    CloseHandle(event);
    return fence->GetCompletedValue() >= value;
}

std::uint64_t MiB(std::uint64_t bytes) {
    return (bytes + (1u << 19)) >> 20;
}

// Reports at 1, 10, 100...
bool ReportNow(std::uint64_t count, std::uint64_t& next) {
    if (count != next) {
        return false;
    }
    next *= 10;
    return true;
}

// The value at `fraction` (0..1) of `samples`, sorted.
double Percentile(std::vector<double> samples, double fraction) {
    if (samples.empty()) {
        return 0.0;
    }
    std::sort(samples.begin(), samples.end());
    const std::size_t at = std::min(samples.size() - 1, static_cast<std::size_t>(fraction * samples.size()));
    return samples[at];
}

void AddSample(std::vector<double>& samples, std::size_t& next, double& window_max, double value) {
    window_max = std::max(window_max, value);
    if (samples.size() < kTimingSamples) {
        samples.push_back(value);
    } else {
        samples[next] = value;
        next = (next + 1) % kTimingSamples;
    }
}

// Every Vulkan function the bridge calls. Core 1.1 functions are resolved by
// their KHR names first (a Vulkan 1.0 game has them through the extensions
// the bridge asks for), then by their core names.
#define VB_INSTANCE_FUNCTIONS(X)                                                                                   \
    X(vkGetDeviceProcAddr)                                                                                         \
    X(vkGetPhysicalDeviceMemoryProperties)                                                                         \
    X(vkGetPhysicalDeviceImageFormatProperties)
#define VB_INSTANCE_FUNCTIONS_11(X)                                                                                \
    X(vkGetPhysicalDeviceProperties2)                                                                              \
    X(vkGetPhysicalDeviceExternalSemaphoreProperties)                                                              \
    X(vkGetPhysicalDeviceImageFormatProperties2)
#define VB_DEVICE_EXTENSION_FUNCTIONS(X)                                                                           \
    X(vkGetMemoryWin32HandlePropertiesKHR)                                                                         \
    X(vkImportSemaphoreWin32HandleKHR)
#define VB_DEVICE_FUNCTIONS(X)                                                                                     \
    X(vkGetDeviceQueue)                                                                                            \
    X(vkCreateImage)                                                                                               \
    X(vkDestroyImage)                                                                                              \
    X(vkGetImageMemoryRequirements)                                                                                \
    X(vkAllocateMemory)                                                                                            \
    X(vkFreeMemory)                                                                                                \
    X(vkBindImageMemory)                                                                                           \
    X(vkCreateSemaphore)                                                                                           \
    X(vkDestroySemaphore)                                                                                          \
    X(vkCreateCommandPool)                                                                                         \
    X(vkDestroyCommandPool)                                                                                        \
    X(vkAllocateCommandBuffers)                                                                                    \
    X(vkBeginCommandBuffer)                                                                                        \
    X(vkEndCommandBuffer)                                                                                          \
    X(vkCmdPipelineBarrier)                                                                                        \
    X(vkCmdResolveImage)                                                                                           \
    X(vkQueueSubmit)                                                                                               \
    X(vkCreateFence)                                                                                               \
    X(vkDestroyFence)                                                                                              \
    X(vkGetFenceStatus)                                                                                            \
    X(vkResetFences)                                                                                               \
    X(vkCreateBuffer)                                                                                              \
    X(vkDestroyBuffer)                                                                                             \
    X(vkGetBufferMemoryRequirements)                                                                               \
    X(vkBindBufferMemory)                                                                                          \
    X(vkMapMemory)                                                                                                 \
    X(vkCmdCopyImageToBuffer)
#define VB_DEVICE_FUNCTIONS_11(X) X(vkGetImageMemoryRequirements2)

struct Vulkan {
#define VB_DECLARE(name) PFN_##name name{nullptr};
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr{nullptr};
    VB_INSTANCE_FUNCTIONS(VB_DECLARE)
    VB_INSTANCE_FUNCTIONS_11(VB_DECLARE)
    VB_DEVICE_EXTENSION_FUNCTIONS(VB_DECLARE)
    VB_DEVICE_FUNCTIONS(VB_DECLARE)
    VB_DEVICE_FUNCTIONS_11(VB_DECLARE)
#undef VB_DECLARE
};

// XR_KHR_vulkan_enable's usage table.
VkImageUsageFlags VulkanUsage(XrSwapchainUsageFlags usage) {
    VkImageUsageFlags result = 0;
    if (usage & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) result |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (usage & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) result |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (usage & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT) result |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (usage & XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT) result |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (usage & XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT) result |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (usage & XR_SWAPCHAIN_USAGE_SAMPLED_BIT) result |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (usage & XR_SWAPCHAIN_USAGE_INPUT_ATTACHMENT_BIT_KHR) result |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    return result;
}

// What the twin's own copies and the bridge's barriers need of every image,
// whatever the application asked: the attachment layouts OpenXR hands images
// out in are valid only with the attachment bit.
constexpr VkImageUsageFlags kColorUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
constexpr VkImageUsageFlags kDepthUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                          VK_IMAGE_USAGE_SAMPLED_BIT;

} // namespace

struct VulkanBridge::Impl {
    enum class Mode {
        kTwin,      // colour, rendered into the twin
        kTwinDepth, // depth, rendered into the twin
        kResolve,   // multisampled colour: rendered privately, resolved into the twin at release
        kPrivate,   // depth the runtime never gets: rendered privately
    };
    // Who has an image the game renders into, as the bridge last submitted it.
    enum class State {
        kUndefined, // never handed to the game (or its content no longer matters)
        kGame,      // the game's queue family has it, in the attachment layout
        kExternal,  // released to Direct3D 12
    };
    // A recording of the copy of a twin into the runtime's image.
    struct Copy {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        // The same copy from the swapchain's late depth (LateDepth::resource)
        // instead of the twin, recorded when first needed.
        ComPtr<ID3D12GraphicsCommandList> late;
        // Only with queue tracing. A stamp on the same queue immediately
        // before its cross-API wait, resolved once the copy is complete.
        ComPtr<ID3D12GraphicsCommandList> before_wait;
        UINT64 done{0};          // the done value after its last execution
        std::uint32_t query{0};  // first stamp in this recording
        bool timed{false};       // executed, its timestamps not read yet
    };
    struct Image {
        ComPtr<ID3D12Resource> twin;
        // The runtime's image, referenced: a copy still queued when the
        // runtime lets the image go writes memory that still exists.
        ComPtr<ID3D12Resource> runtime;
        VkImage twin_image{VK_NULL_HANDLE};
        VkDeviceMemory twin_memory{VK_NULL_HANDLE};
        VkImage private_image{VK_NULL_HANDLE}; // rendered into instead of the twin
        VkDeviceMemory private_memory{VK_NULL_HANDLE};
        VkCommandBuffer first_acquire{VK_NULL_HANDLE};
        VkCommandBuffer acquire{VK_NULL_HANDLE}; // none for kResolve: its acquire only waits
        VkCommandBuffer release{VK_NULL_HANDLE};
        std::vector<Copy> copies;
        UINT64 done{0}; // the done value after its last copy
        State state{State::kUndefined};
        // Given back to the game's queue at its release, behind the copy
        // (Swapchain::hand_back): its next acquire submits nothing.
        bool handed_back{false};
        // The depth probe's read of the twin into DepthProbe::buffer
        // (recorded at the image's first probe).
        VkCommandBuffer probe{VK_NULL_HANDLE};
    };
    // The depth probe (VECTORXR_FRAMEGEN_DEPTH_BRIDGE_PROBE=1, research, log
    // only) of a depth swapchain: at a hand-over about once a second, a grid
    // of the twin read on the game's queue just before the release (what the
    // game left there), and of the runtime's image on the bridge's queue just
    // after the copy (what the runtime gets). One at a time.
    struct DepthProbe {
        VkBuffer buffer{VK_NULL_HANDLE}; // the twin's grid, slice by slice
        VkDeviceMemory memory{VK_NULL_HANDLE};
        const float* twin{nullptr}; // mapped
        ComPtr<ID3D12Resource> readback; // the runtime image's slices, whole (depth copies whole subresources)
        const std::uint8_t* runtime{nullptr}; // mapped
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        bool unavailable{false}; // its format is not probed, or making it failed (reported once)
        bool pending{false};
        // Whether the pending probe's release was copied into the runtime's
        // image; else every recording of the copy was still queued (the
        // bridge's queue stalled) and the runtime's image was read as it was.
        bool copied{true};
        std::uint32_t image{0};
        std::uint64_t serial{0}; // the game's queue's submission reading the twin
        UINT64 idle{0};          // the bridge's queue's progress after reading the runtime's image
        std::chrono::steady_clock::time_point next{};
        std::uint64_t probes{0};
        // The swapchain's counters are logged every kProbeDescribeInterval
        // too: a depth swapchain never handed over is never probed.
        std::chrono::steady_clock::time_point next_describe{};
    };
    // When the game's depth is in a depth swapchain's image. OpenXR: by its
    // release. The hand-over is at the frame's end, so depth written before
    // xrEndFrame arrives too. Star Citizen (PTU and EPTU, October 2026) writes
    // its depth after the release, CIG said, and every hand-over at the
    // frame's end found its image all zero (1,126 probe records on Oct 24, 100
    // on Oct 28): it is not there by then.
    //
    // The check, about once a second: a grid of the twin read on the game's
    // queue at its hand-over (as the copy reads it), and of the same image at
    // the swapchain's next acquire (what the game left there after the
    // frame's end, before its next frame). Depth that varies only at the
    // acquire, kLateAfterChecks checks in a row (DepthTiming::kAuto), is taken
    // from there: at each acquire the image handed over last is copied into
    // `resource` (it goes to Direct3D 12 and straight back on the game's
    // queue), and each hand-over copies `resource` into the runtime's image
    // instead of its twin. That is the frame before's depth with this frame's
    // colour: Frame Generation checks it against the other eye as any depth.
    // Depth that varies at the hand-over again (the game fixed) gives it up
    // at once, and so do kLateQuietChecks checks in a row with depth nowhere.
    struct LateDepth {
        VkBuffer buffer{VK_NULL_HANDLE}; // the check's grids: [hand-over, acquire][slice][point]
        VkDeviceMemory memory{VK_NULL_HANDLE};
        const std::uint32_t* grid{nullptr}; // mapped
        std::vector<VkCommandBuffer> reads; // by image: 2 * index (hand-over), 2 * index + 1 (acquire)
        bool unavailable{false};            // the check could not be made (reported once)
        enum class Step {
            kIdle,
            kHandedOver, // the hand-over's grid is queued; the acquire's comes next
            kQueued,     // both are queued (`serial`)
        };
        Step step{Step::kIdle};
        std::uint32_t image{0};
        std::uint64_t serial{0};
        std::chrono::steady_clock::time_point next{};
        std::uint64_t checks{0};
        int streak{0}; // checks in a row with depth only at the acquire
        int quiet{0};  // taken: checks in a row with depth nowhere
        bool engaged{false};
        bool reported_end_frame{false}; // kEndFrame: told once that it would take it
        std::optional<bool> last_at_end, last_after; // the last check's findings (logged as they change)
        // Taken from the acquire (engaged):
        ComPtr<ID3D12Resource> resource; // the twin's shape, the bridge's alone
        std::vector<ComPtr<ID3D12CommandAllocator>> allocators;
        std::vector<ComPtr<ID3D12GraphicsCommandList>> lists; // by image: its twin into `resource`
        std::vector<UINT64> list_done;                        // by image: its list's last execution's done value
        UINT64 last_done{0}; // highest done value referencing `resource` (late.lists or copy.late)
        bool resource_failed{false};
        std::optional<std::uint32_t> handed; // the image the last hand-over named
        bool fresh{false};                   // `resource` holds a copy no hand-over took yet
        std::uint64_t copies{0};             // into `resource`
        std::uint64_t skipped{0};            // acquires not copied: the image's list was still queued
        std::uint64_t used{0};               // hand-overs that copied `resource`
        std::uint64_t engagements{0};
        std::uint64_t bytes{0};
        // The checks' findings: depth varying at the hand-over; only at the
        // acquire; at neither.
        std::uint64_t at_end_checks{0};
        std::uint64_t late_only_checks{0};
        std::uint64_t neither_checks{0};
    };
    // What a swapchain's images are, from the application's create info.
    struct Plan {
        Mode mode{Mode::kTwin};
        VkFormat format{VK_FORMAT_UNDEFINED};
        DXGI_FORMAT dxgi{DXGI_FORMAT_UNKNOWN};    // the runtime's
        DXGI_FORMAT storage{DXGI_FORMAT_UNKNOWN}; // the Direct3D 12 twin's
        std::uint32_t width{0};
        std::uint32_t height{0};
        std::uint32_t array_size{1};
        std::uint32_t mip_count{1};
        std::uint32_t sample_count{1};
        XrSwapchainUsageFlags xr_usage{0};
        VkImageCreateFlags flags{0}; // of the image the game renders into
        VkImageUsageFlags usage{0};
        std::vector<VkFormat> view_formats; // chained when not empty
        bool unordered_access{false};
        VkImageAspectFlags aspect{VK_IMAGE_ASPECT_COLOR_BIT};
        VkImageLayout layout{VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}; // the attachment layout
        // kPrivate: why the depth stays the game's own (it is multisampled,
        // the switch rules the bridge's depth out, or the game's device
        // cannot import it: `import_refused`).
        std::string private_reason;
        bool import_refused{false};
    };
    struct Swapchain {
        Plan plan;
        std::string private_reason; // why depth stays private
        VkCommandPool pool{VK_NULL_HANDLE};
        ComPtr<ID3D12QueryHeap> timestamps;
        ComPtr<ID3D12Resource> stamps; // readback of the timestamps, mapped
        const UINT64* stamp_data{nullptr};
        std::vector<Image> images;
        std::deque<std::uint32_t> acquired; // acquired and not released yet, oldest first
        UINT64 last_done{0};
        std::uint64_t last_serial{0}; // the newest submission naming its images
        std::uint64_t twin_bytes{0};
        std::uint64_t copies{0};
        std::uint64_t done_waits{0};         // acquires whose image's copy had not finished (the game's queue waits)
        std::uint64_t skipped_copies{0};     // releases not copied: the bridge's queue was stalled
        // Each release gives the image back to the game's queue at once,
        // behind its copy, instead of at the next acquire: a game that
        // renders into the image before acquiring it (Star Citizen; the
        // runtime hands back the same image every frame) otherwise writes it
        // while the copy reads it. Depth twins (they have no simultaneous
        // access, so the copy and the game's writes must not overlap), and
        // colour twins holding the game's motion vectors (MarkMotion: Frame
        // Generation reads the copy, and a mix of two frames' vectors is
        // wrong everywhere it moves).
        bool hand_back{false};
        bool motion{false};        // MarkMotion
        bool game_acquires{false}; // the game acquired an image of it
        // Mode::kPrivate swapchains submit nothing on ordinary releases, so
        // last_serial does not cover rendering after the first acquire. Set on
        // Acquire and cleared only when a teardown marker submit covers it.
        bool private_unfenced{false};
        std::uint64_t hand_backs{0};
        std::uint64_t unmatched_releases{0}; // releases with nothing acquired
        std::uint64_t failed_submits{0};
        std::uint64_t end_frame_copies{0}; // EndFrameMotion's
        DepthProbe probe;
        LateDepth late; // depth swapchains' (kTwinDepth)
    };
    struct Fence {
        VkFence fence{VK_NULL_HANDLE};
        std::uint64_t serial{0}; // the submission it signals after
    };
    // What a format can be imported as (Begin's table).
    struct Importable {
        bool plain{false};
        bool mutable_format{false};
        // A depth format the device cannot import, but can make images of
        // its own in: its swapchains are private (the runtime gets no depth
        // from them), which a game that insists on depth can still use.
        bool private_depth{false};
        VkImageFormatProperties properties{};
    };

    Vulkan vk;
    HMODULE loader{nullptr}; // vulkan-1.dll, when the bridge loaded it
    VkInstance instance{VK_NULL_HANDLE};
    VkPhysicalDevice physical{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    VkQueue game_queue{VK_NULL_HANDLE};
    std::uint32_t family{0};
    std::uint32_t queue_index{0};
    std::uint32_t api_version{0}; // the physical device's
    // The game's device is known to have Vulkan 1.2 (format lists, sRGB
    // images with storage views). Never so far: the game's API version is not
    // known (its VkApplicationInfo is not passed to the bridge), and a
    // driver's vkGetDeviceProcAddr may return 1.2 functions to a 1.0 device.
    bool api12{false};
    bool timeline{false};         // the shared fences are timeline semaphores
    VkPhysicalDeviceMemoryProperties memory{};
    std::unordered_map<std::int64_t, Importable> importable;

    ComPtr<ID3D12Device> device12;
    ComPtr<IDXGIAdapter3> adapter; // for video memory figures
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> written; // signalled by the game's queue only (or the CPU, at teardown and loss)
    ComPtr<ID3D12Fence> done;    // signalled by the bridge's queue only
    ComPtr<ID3D12Fence> idle;    // the bridge's queue's progress, for retiring
    VkSemaphore written_semaphore{VK_NULL_HANDLE};
    VkSemaphore done_semaphore{VK_NULL_HANDLE};
    UINT64 timestamp_frequency{1};

    // Everything below, the game's queue (inside the application's calls) and
    // the order of signals on both APIs: each fence's values are signalled in
    // the order they are handed out.
    mutable std::mutex mutex;
    UINT64 written_value{0};
    UINT64 done_value{0};
    UINT64 idle_value{0};
    std::deque<Fence> in_flight; // oldest first
    std::vector<VkFence> free_fences;
    std::uint32_t fence_count{0};
    std::uint64_t submit_serial{0};    // the last serial handed out
    std::uint64_t last_serial{0};      // the newest submission that was made
    std::uint64_t completed_serial{0}; // every submission up to it has finished
    // A refused teardown submission leaves later application rendering
    // uncovered by last_serial. A subsequent successful submission must
    // cover this serial before any Vulkan image can be retired; its fence
    // also covers all application work queued before that refusal.
    std::uint64_t required_teardown_serial{0};
    bool lost{false};                  // the game's Vulkan device was lost
    std::string lost_reason;
    // The bridge's last submission on the game's queue for the game's motion
    // vectors (a hand-back of a MarkMotion swapchain's image, EndFrameMotion):
    // the game's device lost within 2 s of it keeps the game's later sessions
    // from reading them (FrameGenEngineRemovedPath), as Frame Generation's
    // device removed within 2 s of reading them does.
    std::optional<std::chrono::steady_clock::time_point> motion_submitted_at;
    DWORD thread{0}; // the first thread a swapchain or frame call came from
    bool reported_second_thread{false};
    bool debug_layer{false};          // VECTORXR_VULKAN_BRIDGE_DEBUG=1
    bool depth_probe{false};          // VECTORXR_FRAMEGEN_DEPTH_BRIDGE_PROBE=1 (SetDepthProbe)
    // VECTORXR_VULKAN_BRIDGE_DEPTH (read at Begin): when the game's depth is
    // taken (LateDepth), or kept private.
    enum class DepthTiming {
        kAuto,     // at the hand-over, or at the next acquire when only that has it (default, "auto")
        kEndFrame, // at the hand-over only ("end-frame"; the check still runs and reports)
        kLate,     // at the next acquire from the start ("late")
        kPrivate,  // depth stays private and out of submitted frames ("private")
    };
    DepthTiming depth_timing{DepthTiming::kAuto};
    std::string depth_private_reason{"VECTORXR_VULKAN_BRIDGE_DEPTH=private"}; // why kPrivate
    std::chrono::milliseconds late_check_interval{kLateCheckInterval}; // VECTORXR_VULKAN_BRIDGE_DEPTH_CHECK_MS
    bool check_wanted{false}; // WantDepthTimingCheck
    bool check_always{false}; // VECTORXR_VULKAN_BRIDGE_DEPTH_CHECK=always
    bool check_reported{false};
    bool import_private_reported{false}; // depth kept private because it cannot be imported (reported once)
    std::uint64_t late_copies{0};
    std::uint64_t late_skips{0}; // LateDepth::skipped, of every swapchain
    // The CPU time of each hand-over (Released), all of it: its submissions,
    // the copy queued and the hand-back.
    std::vector<double> handover_us;
    std::size_t next_handover_sample{0};
    double handover_us_window_max{0.0};
    std::uint32_t debug_reported{0};  // debug-layer messages reported
    std::uint64_t next_skip_report{1}; // skipped copies are reported at 1, 10, 100...
    std::uint64_t next_failure_report{1};
    std::uint64_t next_unfenced_report{1};
    struct PendingRetire {
        Swapchain chain;
        std::uint64_t serial{0};
        bool serial_stamped{false};
    };
    std::unordered_map<XrSwapchain, Swapchain> swapchains;
    std::vector<Swapchain> retired; // removed while either queue may still have used them
    std::vector<PendingRetire> pending_retire; // removed private swapchains awaiting a later game_queue fence or End
    std::uint32_t swapchains_added{0};
    std::uint64_t releases{0};
    std::uint64_t copies{0};
    std::uint64_t skipped_copies{0};
    std::uint64_t recordings{0};
    std::uint64_t done_waits{0};
    std::uint64_t hand_backs{0};
    std::uint64_t unmatched_releases{0};
    std::uint64_t end_frame_copies{0};
    std::uint64_t submits{0};
    std::uint64_t failed_submits{0};
    std::uint64_t fence_growth{0};
    std::uint64_t unfenced_submits{0};
    std::vector<double> submit_us;
    std::size_t next_submit_sample{0};
    std::vector<double> copy_gpu_us;
    std::size_t next_copy_sample{0};
    // Since the last summary.
    double submit_us_window_max{0.0};
    double copy_gpu_us_window_max{0.0};
    std::function<void(const std::string&)> log;
    std::function<void(const std::string&)> info_log;
    FrameGenTrace* queue_trace{nullptr};
    // Ordinarily just the CopyResource pair. Diagnostics add a stamp before
    // the queue wait plus one at each end of the list including transitions.
    UINT CopyStride() const { return queue_trace ? 5u : 2u; }

    XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO};

    void Log(const std::string& message) const {
        if (log) {
            log("Vulkan bridge: " + message);
        }
    }

    // Only worth knowing, not a problem (VulkanBridge::SetInfoLog).
    void Info(const std::string& message) const {
        if (info_log) {
            info_log("Vulkan bridge: " + message);
        } else {
            Log(message);
        }
    }

    // A swapchain or frame call's thread (holding `mutex`). The bridge uses
    // the game's queue only inside the application's own calls, which the
    // game synchronises with its other uses of the queue, from whichever
    // thread; a second thread is only reported.
    void NoteThread() {
        const DWORD current = GetCurrentThreadId();
        if (!thread) {
            thread = current;
            return;
        }
        if (current == thread || reported_second_thread) {
            return;
        }
        reported_second_thread = true;
        Info("the game's swapchain and frame calls come from more than one thread (" + std::to_string(current) +
            ", first " + std::to_string(thread) + "); the bridge submits to the game's queue only inside them.");
    }

    // The Direct3D 12 debug layer's errors since the last call (holding `mutex`).
    void ReportDebugMessages() {
        ComPtr<ID3D12InfoQueue> queue12;
        if (!debug_layer || !log || FAILED(device12.As(&queue12))) {
            return;
        }
        constexpr std::uint32_t kMaximum = 100;
        for (UINT64 i = 0; i < queue12->GetNumStoredMessages() && debug_reported < kMaximum; ++i) {
            SIZE_T size = 0;
            queue12->GetMessage(i, nullptr, &size);
            std::vector<char> storage(size);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (SUCCEEDED(queue12->GetMessage(i, message, &size)) &&
                message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
                ++debug_reported;
                Log("the Direct3D 12 debug layer reports [" + std::to_string(message->ID) + "] " +
                    std::string(message->pDescription, strnlen(message->pDescription, size)));
            }
        }
        queue12->ClearStoredMessages();
    }

    // The bridge's queue's progress so far (holding `mutex`).
    UINT64 MarkIdle() {
        const UINT64 value = ++idle_value;
        queue->Signal(idle.Get(), value);
        return value;
    }

    // The game's device was lost (holding `mutex`): it will never signal
    // "written" again, so the bridge's queue is let through its waits.
    void MarkLost(const std::string& reason) {
        if (lost) {
            return;
        }
        lost = true;
        lost_reason = reason;
        if (written) {
            written->Signal(written_value);
        }
        Log("the game's Vulkan device was lost (" + reason + "); the session is lost.");
        if (motion_submitted_at && std::chrono::steady_clock::now() - *motion_submitted_at <= std::chrono::seconds(2)) {
            const std::filesystem::path path = WriteFrameGenEngineRemoved("The game's Vulkan device was lost (" + reason + ")");
            Log("it was lost within 2 s of the bridge's work for the game's motion vectors: later sessions of this game "
                "read none until " + PathToUtf8(path) + " is deleted.");
        }
    }

    // Moves the fences that signalled, oldest first, back to the free list
    // (holding `mutex`). Signals on one queue are in submission order, so the
    // first one still pending ends the walk.
    void PollFences() {
        while (!in_flight.empty()) {
            const Fence fence = in_flight.front();
            const VkResult status = vk.vkGetFenceStatus(device, fence.fence);
            if (status == VK_NOT_READY) {
                return;
            }
            if (status == VK_ERROR_DEVICE_LOST) {
                // A lost device's fences count as complete.
                MarkLost("vkGetFenceStatus returned VK_ERROR_DEVICE_LOST");
            } else if (status != VK_SUCCESS) {
                return;
            } else if (vk.vkResetFences(device, 1, &fence.fence) == VK_ERROR_DEVICE_LOST) {
                MarkLost("vkResetFences returned VK_ERROR_DEVICE_LOST");
            }
            completed_serial = std::max(completed_serial, fence.serial);
            free_fences.push_back(fence.fence);
            in_flight.pop_front();
        }
    }

    // A fence for the next submission (holding `mutex`): one that signalled,
    // else a new one up to the cap, else none.
    VkFence TakeFence() {
        PollFences();
        if (!free_fences.empty()) {
            const VkFence fence = free_fences.back();
            free_fences.pop_back();
            return fence;
        }
        if (fence_count < kMaxFences) {
            VkFenceCreateInfo create{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            VkFence fence = VK_NULL_HANDLE;
            if (vk.vkCreateFence(device, &create, nullptr, &fence) == VK_SUCCESS) {
                ++fence_count;
                if (fence_count > kInitialFences && ++fence_growth == 1) {
                    Log("the game's queue is behind by more than " + std::to_string(kInitialFences) +
                        " of the bridge's submissions; more fences are made for them (up to " +
                        std::to_string(kMaxFences) + ").");
                }
                return fence;
            }
        }
        ++unfenced_submits;
        if (ReportNow(unfenced_submits, next_unfenced_report)) {
            Log("submissions made without a fence of their own (the game's queue is far behind) so far: " +
                std::to_string(unfenced_submits) + ".");
        }
        return VK_NULL_HANDLE;
    }

    // Submits `commands` (if any) to the game's queue (holding `mutex`),
    // waiting (on the GPU) for "done" to reach `wait_value` and signalling
    // "written" with `signal_value` when non-zero. `serial` is the
    // submission's, when it was made.
    VkResult Submit(VkCommandBuffer commands, UINT64 wait_value, UINT64 signal_value, std::uint64_t& serial) {
        return Submit(commands ? std::span<const VkCommandBuffer>(&commands, 1) : std::span<const VkCommandBuffer>(),
                      wait_value, signal_value, serial);
    }
    VkResult Submit(std::span<const VkCommandBuffer> commands, UINT64 wait_value, UINT64 signal_value,
                    std::uint64_t& serial) {
        const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.waitSemaphoreCount = wait_value ? 1u : 0u;
        submit.pWaitSemaphores = &done_semaphore;
        submit.pWaitDstStageMask = &wait_stage;
        submit.commandBufferCount = static_cast<std::uint32_t>(commands.size());
        submit.pCommandBuffers = commands.data();
        submit.signalSemaphoreCount = signal_value ? 1u : 0u;
        submit.pSignalSemaphores = &written_semaphore;
        VkTimelineSemaphoreSubmitInfo timeline_values{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        VkD3D12FenceSubmitInfoKHR fence_values{VK_STRUCTURE_TYPE_D3D12_FENCE_SUBMIT_INFO_KHR};
        if (timeline) {
            timeline_values.waitSemaphoreValueCount = submit.waitSemaphoreCount;
            timeline_values.pWaitSemaphoreValues = &wait_value;
            timeline_values.signalSemaphoreValueCount = submit.signalSemaphoreCount;
            timeline_values.pSignalSemaphoreValues = &signal_value;
            submit.pNext = &timeline_values;
        } else {
            fence_values.waitSemaphoreValuesCount = submit.waitSemaphoreCount;
            fence_values.pWaitSemaphoreValues = &wait_value;
            fence_values.signalSemaphoreValuesCount = submit.signalSemaphoreCount;
            fence_values.pSignalSemaphoreValues = &signal_value;
            submit.pNext = &fence_values;
        }
        const VkFence fence = TakeFence();
        const auto start = std::chrono::steady_clock::now();
        const VkResult result = vk.vkQueueSubmit(game_queue, 1, &submit, fence);
        AddSample(submit_us, next_submit_sample, submit_us_window_max,
                  std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
        if (result != VK_SUCCESS) {
            if (fence) {
                free_fences.push_back(fence);
            }
            ++failed_submits;
            if (result == VK_ERROR_DEVICE_LOST) {
                MarkLost("vkQueueSubmit returned VK_ERROR_DEVICE_LOST");
            } else if (ReportNow(failed_submits, next_failure_report)) {
                Log("the game's queue refused the bridge's submission (VkResult " +
                    std::to_string(static_cast<int>(result)) + "); refused so far: " + std::to_string(failed_submits) +
                    ".");
            }
            return result;
        }
        serial = ++submit_serial;
        last_serial = serial;
        ++submits;
        if (fence) {
            in_flight.push_back({fence, serial});
            for (PendingRetire& pending : pending_retire) {
                if (!pending.serial_stamped) {
                    pending.serial = std::max(serial, pending.chain.last_serial);
                    pending.serial_stamped = true;
                }
            }
        }
        return VK_SUCCESS;
    }

    // Releases `LateDepth::resource` and its D3D12 copy lists once disengaged
    // and the bridge queue has finished every execution that referenced them.
    void ReapLateResource(Swapchain& chain) {
        LateDepth& late = chain.late;
        if (late.engaged || !late.resource || !done) {
            return;
        }
        if (done->GetCompletedValue() < late.last_done) {
            return;
        }
        late.resource.Reset();
        late.allocators.clear();
        late.lists.clear();
        late.list_done.clear();
        late.bytes = 0;
        late.last_done = 0;
        for (Image& image : chain.images) {
            for (Copy& copy : image.copies) {
                copy.late.Reset();
            }
        }
    }

    // Destroys deferred private swapchains whose subsequent game_queue fence
    // has completed (holding `mutex`). Never touches game_queue.
    void ReapPendingRetire() {
        for (auto& [handle, chain] : swapchains) {
            ReapLateResource(chain);
        }
        if (pending_retire.empty() || !device) {
            return;
        }
        PollFences();
        auto it = pending_retire.begin();
        while (it != pending_retire.end()) {
            if (lost || (it->serial_stamped && completed_serial >= it->serial &&
                         completed_serial >= required_teardown_serial)) {
                DestroyVulkan(it->chain);
                it = pending_retire.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Waits (bounded) until the game's queue finished every submission up to
    // `target`: by polling the fences (never waiting on one another thread
    // may reset). False when none covers it or the time ran out.
    bool WaitSubmissions(std::uint64_t target, DWORD timeout_ms) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            {
                std::scoped_lock lock(mutex);
                if (!device) {
                    return true;
                }
                PollFences();
                // A failed teardown marker was never submitted. Old fences
                // cannot prove that the rendering after its acquire finished,
                // even when a caller still holds that acquire's last_serial.
                target = std::max(target, required_teardown_serial);
                if (lost || completed_serial >= target) {
                    return true;
                }
                const bool covered = std::any_of(in_flight.begin(), in_flight.end(),
                                                 [&](const Fence& fence) { return fence.serial >= target; });
                if (!covered) {
                    return false;
                }
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            Sleep(1);
        }
    }

    // The timestamps of copies whose last execution finished (holding `mutex`).
    void ReadCopyTimes(Swapchain& chain, Image& image, UINT64 completed) {
        for (Copy& copy : image.copies) {
            if (!copy.timed || copy.done > completed || !chain.stamp_data) {
                continue;
            }
            copy.timed = false;
            const UINT64* stamps = chain.stamp_data + copy.query;
            const UINT copy_begin = copy.before_wait ? 2 : 0;
            const UINT64 begin = stamps[copy_begin];
            const UINT64 end = stamps[copy_begin + 1];
            if (copy.before_wait && queue_trace && queue_trace->Enabled() && timestamp_frequency) {
                UINT64 gpu{}, cpu{};
                LARGE_INTEGER hz{};
                if (QueryPerformanceFrequency(&hz) &&
                    FrameGenTrace::Calibrate(queue_trace, FrameGenTrace::QueueClock::Bridge, gpu, cpu,
                        [&](auto* g, auto* c) { return SUCCEEDED(queue->GetClockCalibration(g, c)); })) {
                    auto ns = [&](UINT64 stamp) {
                        const double seconds = static_cast<double>(cpu) / static_cast<double>(hz.QuadPart) +
                                               (static_cast<double>(stamp) - static_cast<double>(gpu)) /
                                                   static_cast<double>(timestamp_frequency);
                        return static_cast<std::int64_t>(seconds * 1e9);
                    };
                    queue_trace->Record("gpu.bridge", copy.done, ns(stamps[0]), ns(stamps[1]), ns(begin), ns(end),
                                        ns(stamps[4]));
                }
            }
            if (end >= begin && timestamp_frequency) {
                AddSample(copy_gpu_us, next_copy_sample, copy_gpu_us_window_max,
                          static_cast<double>(end - begin) * 1e6 / static_cast<double>(timestamp_frequency));
            }
        }
    }

    void ReadAllCopyTimes() {
        const UINT64 completed = done ? done->GetCompletedValue() : 0;
        for (auto& [swapchain, chain] : swapchains) {
            for (Image& image : chain.images) {
                ReadCopyTimes(chain, image, completed);
            }
        }
    }

    // Lets a swapchain's Vulkan objects go (nothing may use them any more).
    void DestroyVulkan(Swapchain& chain) {
        for (Image& image : chain.images) {
            if (image.twin_image) vk.vkDestroyImage(device, image.twin_image, nullptr);
            if (image.twin_memory) vk.vkFreeMemory(device, image.twin_memory, nullptr);
            if (image.private_image) vk.vkDestroyImage(device, image.private_image, nullptr);
            if (image.private_memory) vk.vkFreeMemory(device, image.private_memory, nullptr);
            image.twin_image = VK_NULL_HANDLE;
            image.twin_memory = VK_NULL_HANDLE;
            image.private_image = VK_NULL_HANDLE;
            image.private_memory = VK_NULL_HANDLE;
            image.first_acquire = image.acquire = image.release = image.probe = VK_NULL_HANDLE;
        }
        if (chain.late.buffer) vk.vkDestroyBuffer(device, chain.late.buffer, nullptr);
        if (chain.late.memory) vk.vkFreeMemory(device, chain.late.memory, nullptr); // unmaps it
        chain.late.buffer = VK_NULL_HANDLE;
        chain.late.memory = VK_NULL_HANDLE;
        chain.late.grid = nullptr;
        chain.late.reads.clear(); // freed with the pool
        if (chain.probe.buffer) vk.vkDestroyBuffer(device, chain.probe.buffer, nullptr);
        if (chain.probe.memory) vk.vkFreeMemory(device, chain.probe.memory, nullptr); // unmaps it
        chain.probe.buffer = VK_NULL_HANDLE;
        chain.probe.memory = VK_NULL_HANDLE;
        chain.probe.twin = nullptr;
        if (chain.pool) {
            vk.vkDestroyCommandPool(device, chain.pool, nullptr); // frees its command buffers
            chain.pool = VK_NULL_HANDLE;
        }
    }

    // The session's own Vulkan objects (nothing may use them any more).
    void DestroySessionVulkan() {
        for (const Fence& fence : in_flight) {
            vk.vkDestroyFence(device, fence.fence, nullptr);
        }
        for (const VkFence fence : free_fences) {
            vk.vkDestroyFence(device, fence, nullptr);
        }
        in_flight.clear();
        free_fences.clear();
        fence_count = 0;
        if (written_semaphore) vk.vkDestroySemaphore(device, written_semaphore, nullptr);
        if (done_semaphore) vk.vkDestroySemaphore(device, done_semaphore, nullptr);
        written_semaphore = VK_NULL_HANDLE;
        done_semaphore = VK_NULL_HANDLE;
    }

    // For the process: work still queued may use them.
    static void DetachGpu(Swapchain& chain) {
        for (Image& image : chain.images) {
            image.twin.Detach();
            image.runtime.Detach();
            for (Copy& copy : image.copies) {
                copy.list.Detach();
                copy.before_wait.Detach();
                copy.late.Detach();
                copy.allocator.Detach();
            }
        }
        chain.late.resource.Detach();
        for (auto& list : chain.late.lists) list.Detach();
        for (auto& allocator : chain.late.allocators) allocator.Detach();
        chain.timestamps.Detach();
        chain.stamps.Detach();
        chain.probe.readback.Detach();
        chain.probe.list.Detach();
        chain.probe.allocator.Detach();
    }

    std::string VideoMemory() const {
        DXGI_QUERY_VIDEO_MEMORY_INFO video{};
        if (!adapter || FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &video))) {
            return "unavailable";
        }
        return std::to_string(MiB(video.CurrentUsage)) + "/" + std::to_string(MiB(video.Budget)) + " MiB";
    }

    static const char* ModeName(Mode mode) {
        switch (mode) {
        case Mode::kTwin:
            return "twin";
        case Mode::kTwinDepth:
            return "twin-depth";
        case Mode::kResolve:
            return "resolve";
        default:
            return "private-depth";
        }
    }

    std::string Describe(const Swapchain& chain) const {
        const Plan& plan = chain.plan;
        std::ostringstream stream;
        stream << "mode=" << ModeName(plan.mode) << ", images=" << chain.images.size()
               << ", format=" << static_cast<int>(plan.format) << ", dxgi=" << static_cast<int>(plan.dxgi)
               << ", storage=" << static_cast<int>(plan.storage) << ", size=" << plan.width << "x" << plan.height
               << ", array=" << plan.array_size << ", mips=" << plan.mip_count << ", samples=" << plan.sample_count
               << ", usage=" << Hex(plan.usage) << ", flags=" << Hex(plan.flags)
               << ", viewFormats=" << plan.view_formats.size() << ", twinMiB=" << MiB(chain.twin_bytes)
               << ", copies=" << chain.copies << ", doneWaits=" << chain.done_waits
               << ", handBacks=" << chain.hand_backs
               << ", skippedCopies=" << chain.skipped_copies << ", unmatchedReleases=" << chain.unmatched_releases
               << ", failedSubmits=" << chain.failed_submits << ", semaphores=" << (timeline ? "timeline" : "binary");
        if (chain.motion) {
            stream << ", motion vectors (endFrameCopies=" << chain.end_frame_copies << ")";
        }
        if (plan.mode == Mode::kTwinDepth) {
            const LateDepth& late = chain.late;
            stream << ", depth=" << DepthTimingName(depth_timing)
                   << ", depthTaken=" << (late.engaged ? "late" : "end-frame")
                   << ", depthChecks=" << late.at_end_checks << "/" << late.late_only_checks << "/"
                   << late.neither_checks << " (at the hand-over/only at the next acquire/neither)"
                   << ", lateCopies=" << late.copies << ", lateUsed=" << late.used
                   << ", lateTaken=" << late.engagements << ", lateSkipped=" << late.skipped;
            if (late.bytes) stream << ", lateMiB=" << MiB(late.bytes);
        }
        if (!chain.private_reason.empty()) {
            stream << ", private because " << chain.private_reason;
        }
        return stream.str();
    }

    // Whether the game's device can import a Direct3D 12 image so made.
    bool QueryImport(VkFormat format, VkImageCreateFlags flags, VkImageUsageFlags usage,
                     const std::vector<VkFormat>& view_formats, VkImageFormatProperties& properties) const {
        VkPhysicalDeviceExternalImageFormatInfo external{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
        external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
        VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
        if (!view_formats.empty()) {
            list.viewFormatCount = static_cast<std::uint32_t>(view_formats.size());
            list.pViewFormats = view_formats.data();
            external.pNext = &list;
        }
        VkPhysicalDeviceImageFormatInfo2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
        query.pNext = &external;
        query.format = format;
        query.type = VK_IMAGE_TYPE_2D;
        query.tiling = VK_IMAGE_TILING_OPTIMAL;
        query.usage = usage;
        query.flags = flags;
        VkExternalImageFormatProperties external_properties{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
        VkImageFormatProperties2 result{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
        result.pNext = &external_properties;
        if (vk.vkGetPhysicalDeviceImageFormatProperties2(physical, &query, &result) != VK_SUCCESS ||
            !(external_properties.externalMemoryProperties.externalMemoryFeatures &
              VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) {
            return false;
        }
        properties = result.imageFormatProperties;
        return true;
    }

    // What the images of a swapchain made from `info` are, and whether the
    // game's device can make them. False with the application's result and
    // `reason`.
    bool MakePlan(const XrSwapchainCreateInfo& info, Plan& plan, XrResult& refusal, std::string& reason) const {
        reason.clear();
        refusal = XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
        plan = {};
        plan.format = static_cast<VkFormat>(info.format);
        plan.dxgi = static_cast<DXGI_FORMAT>(RuntimeFormat(info.format));
        if (plan.dxgi == DXGI_FORMAT_UNKNOWN) {
            reason = "VkFormat " + std::to_string(info.format) + " has no Direct3D 12 equivalent";
            return false;
        }
        // A depth format that cannot be imported goes on when the device can
        // make private images of it (decided below, with the plan's mode).
        const auto table = importable.find(info.format);
        const std::string unimportable = "the game's Vulkan device cannot import VkFormat " +
                                         std::to_string(info.format) + " from Direct3D 12";
        if (table == importable.end() || !(table->second.plain || table->second.private_depth)) {
            reason = unimportable;
            return false;
        }
        refusal = XR_ERROR_FEATURE_UNSUPPORTED;
        const bool depth = IsDepthFormat(plan.format);
        if (!depth && (info.usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
            reason = "depth-stencil usage on colour VkFormat " + std::to_string(info.format);
            return false;
        }
        if (info.faceCount > 1) {
            reason = "cube swapchains are not bridged";
            return false;
        }
        plan.width = info.width;
        plan.height = info.height;
        plan.array_size = std::max(1u, info.arraySize);
        plan.mip_count = std::max(1u, info.mipCount);
        plan.sample_count = std::max(1u, info.sampleCount);
        plan.xr_usage = info.usageFlags;
        // Vulkan sample counts are single bits, and multisampled images have
        // one mip.
        if ((plan.sample_count & (plan.sample_count - 1)) != 0) {
            reason = std::to_string(plan.sample_count) + " samples is not a Vulkan sample count";
            return false;
        }
        if (plan.sample_count > 1 && plan.mip_count > 1) {
            reason = "multisampled images cannot have mips";
            return false;
        }
        // Measured on NVIDIA: an imported image that is an array and has mips
        // lays out its later layers' mips unlike Direct3D 12, and a mipmapped
        // depth-stencil image its stencil (they would reach the runtime
        // wrong). Neither is a usual swapchain.
        if (plan.array_size > 1 && plan.mip_count > 1) {
            reason = "arrays of mipmapped images are not bridged";
            return false;
        }
        if (HasStencil(plan.format) && plan.mip_count > 1) {
            reason = "mipmapped depth-stencil images are not bridged";
            return false;
        }

        VkImageUsageFlags usage = VulkanUsage(info.usageFlags);
        VkImageCreateFlags flags = (info.usageFlags & XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT)
                                       ? VkImageCreateFlags{VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT}
                                       : VkImageCreateFlags{0};
        std::vector<VkFormat> listed;
        for (auto* next = static_cast<const XrBaseInStructure*>(info.next); next; next = next->next) {
            if (next->type == XR_TYPE_VULKAN_SWAPCHAIN_FORMAT_LIST_CREATE_INFO_KHR) {
                const auto& list = *reinterpret_cast<const XrVulkanSwapchainFormatListCreateInfoKHR*>(next);
                for (std::uint32_t i = 0; i < list.viewFormatCount && list.viewFormats; ++i) {
                    listed.push_back(list.viewFormats[i]);
                }
            } else if (next->type == XR_TYPE_VULKAN_SWAPCHAIN_CREATE_INFO_META) {
                const auto& meta = *reinterpret_cast<const XrVulkanSwapchainCreateInfoMETA*>(next);
                constexpr VkImageCreateFlags kAllowed =
                    VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
                if (meta.additionalCreateFlags & ~kAllowed) {
                    reason = "additional VkImageCreateFlags " + Hex(meta.additionalCreateFlags) +
                             " are not bridged";
                    return false;
                }
                flags |= meta.additionalCreateFlags;
                usage |= meta.additionalUsageFlags;
            }
        }
        plan.unordered_access = (usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
        if (plan.unordered_access && depth) {
            reason = "storage usage on a depth swapchain";
            return false;
        }
        const VkFormat unorm = UnormOf(plan.format);
        if (plan.unordered_access && unorm != VK_FORMAT_UNDEFINED) {
            // sRGB images have no storage views: the game's are UNORM ones.
            if (!api12) {
                reason = "storage usage on an sRGB swapchain needs Vulkan 1.2 on the game's device";
                return false;
            }
            flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
            listed.push_back(plan.format);
            listed.push_back(unorm);
        }
        // Format lists are chained only where the game's device has them.
        if (api12 && (flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
            for (const VkFormat format : listed) {
                if (std::find(plan.view_formats.begin(), plan.view_formats.end(), format) == plan.view_formats.end()) {
                    plan.view_formats.push_back(format);
                }
            }
        }
        plan.flags = flags;
        plan.usage = usage | (depth ? kDepthUsage : kColorUsage);
        if (depth) {
            plan.mode = plan.sample_count > 1 ? Mode::kPrivate : Mode::kTwinDepth;
            if (plan.mode == Mode::kPrivate) {
                plan.private_reason = "it is multisampled";
            }
            plan.aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (HasStencil(plan.format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
            plan.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            plan.storage = plan.dxgi;
        } else {
            plan.mode = plan.sample_count > 1 ? Mode::kResolve : Mode::kTwin;
            // Mutable and unordered-access twins are typeless, as runtimes'
            // images usually are; the others are typed.
            const bool typeless =
                plan.mode == Mode::kTwin && ((flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) || plan.unordered_access);
            plan.storage = typeless ? Family(plan.dxgi) : plan.dxgi;
        }

        const auto fits = [&](const VkImageFormatProperties& properties, std::uint32_t mips) {
            return plan.width <= properties.maxExtent.width && plan.height <= properties.maxExtent.height &&
                   plan.array_size <= properties.maxArrayLayers && mips <= properties.maxMipLevels;
        };
        VkImageFormatProperties properties{};
        std::string no_twin; // why the images cannot be twins (empty: they can)
        if (plan.mode == Mode::kTwin || plan.mode == Mode::kTwinDepth) {
            if (!table->second.plain) {
                no_twin = unimportable;
            } else if (!QueryImport(plan.format, plan.flags, plan.usage, plan.view_formats, properties)) {
                no_twin = "the game's Vulkan device cannot import its images (VkFormat " +
                          std::to_string(info.format) + ", usage " + Hex(plan.usage) + ", flags " + Hex(plan.flags) +
                          ")";
            } else if (!fits(properties, plan.mip_count)) {
                no_twin = "its size, layers or mips exceed what the game's Vulkan device imports";
            }
            if (plan.mode == Mode::kTwin) {
                reason = no_twin;
                return no_twin.empty();
            }
            // Depth is the one kind of image that may stay the game's own
            // (the runtime then gets no depth from the swapchain, and the
            // caller keeps it out of submitted frames): where the switch
            // rules the bridge's depth out, and where the game's device
            // cannot import it, rather than refusing a swapchain a game may
            // insist on. Only depth that is private for want of an import
            // must pass the check of private images below.
            if (depth_timing == DepthTiming::kPrivate) {
                plan.mode = Mode::kPrivate;
                plan.private_reason = depth_private_reason;
            } else if (!no_twin.empty()) {
                plan.mode = Mode::kPrivate;
                plan.private_reason = "the game's Vulkan device cannot import its depth images from Direct3D 12";
                plan.import_refused = true;
            }
            if (no_twin.empty()) {
                return true;
            }
        }
        if (plan.mode == Mode::kResolve) {
            if (!QueryImport(plan.format, 0, kColorUsage, {}, properties) || !fits(properties, 1)) {
                reason = "the game's Vulkan device cannot import its resolved images";
                return false;
            }
        }
        if (vk.vkGetPhysicalDeviceImageFormatProperties(physical, plan.format, VK_IMAGE_TYPE_2D,
                                                         VK_IMAGE_TILING_OPTIMAL, plan.usage, plan.flags,
                                                         &properties) != VK_SUCCESS ||
            (properties.sampleCounts & plan.sample_count) != plan.sample_count || !fits(properties, plan.mip_count)) {
            reason = !no_twin.empty() ? no_twin
                                      : "the game's Vulkan device cannot make its " +
                                            std::to_string(plan.sample_count) + "-sample images";
            return false;
        }
        return true;
    }

    bool MemoryType(std::uint32_t bits, std::uint32_t& type) const {
        for (const VkMemoryPropertyFlags wanted : {VkMemoryPropertyFlags{VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT},
                                                   VkMemoryPropertyFlags{0}}) {
            for (std::uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
                if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) {
                    type = i;
                    return true;
                }
            }
        }
        return false;
    }

    // A private image of the swapchain's (multisampled, or depth the runtime
    // never gets), in memory of the game's device.
    bool MakePrivate(const Plan& plan, Image& image, std::string& reason) {
        VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
        VkImageCreateInfo create{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        if (!plan.view_formats.empty()) {
            list.viewFormatCount = static_cast<std::uint32_t>(plan.view_formats.size());
            list.pViewFormats = plan.view_formats.data();
            create.pNext = &list;
        }
        create.flags = plan.flags;
        create.imageType = VK_IMAGE_TYPE_2D;
        create.format = plan.format;
        create.extent = {plan.width, plan.height, 1};
        create.mipLevels = plan.mip_count;
        create.arrayLayers = plan.array_size;
        create.samples = static_cast<VkSampleCountFlagBits>(plan.sample_count);
        create.tiling = VK_IMAGE_TILING_OPTIMAL;
        create.usage = plan.usage;
        create.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        create.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkResult result = vk.vkCreateImage(device, &create, nullptr, &image.private_image);
        if (result != VK_SUCCESS) {
            reason = VkFailure("Creating a private image", result);
            return false;
        }
        VkMemoryRequirements requirements{};
        vk.vkGetImageMemoryRequirements(device, image.private_image, &requirements);
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = requirements.size;
        if (!MemoryType(requirements.memoryTypeBits, allocate.memoryTypeIndex)) {
            reason = "no memory type for a private image";
            return false;
        }
        result = vk.vkAllocateMemory(device, &allocate, nullptr, &image.private_memory);
        if (result == VK_SUCCESS) {
            result = vk.vkBindImageMemory(device, image.private_image, image.private_memory, 0);
        }
        if (result != VK_SUCCESS) {
            reason = VkFailure("Allocating a private image's memory", result);
            return false;
        }
        return true;
    }

    // Checks the runtime's image against its twin.
    bool CheckRuntime(const Plan& plan, const Image& image, std::string& reason) const {
        if (!image.runtime) {
            reason = "the runtime's image is null";
            return false;
        }
        const std::uint32_t mips = plan.mode == Mode::kResolve ? 1 : plan.mip_count;
        const D3D12_RESOURCE_DESC runtime = image.runtime->GetDesc();
        if (runtime.Width != plan.width || runtime.Height != plan.height ||
            runtime.DepthOrArraySize != plan.array_size || runtime.MipLevels != mips ||
            runtime.SampleDesc.Count != 1 || Family(runtime.Format) != Family(plan.storage)) {
            std::ostringstream stream;
            stream << "the runtime's image (" << runtime.Width << "x" << runtime.Height << ", array "
                   << runtime.DepthOrArraySize << ", mips " << runtime.MipLevels << ", samples "
                   << runtime.SampleDesc.Count << ", format " << static_cast<int>(runtime.Format)
                   << ") does not match its twin (" << plan.width << "x" << plan.height << ", array "
                   << plan.array_size << ", mips " << mips << ", format " << static_cast<int>(plan.storage) << ")";
            reason = stream.str();
            return false;
        }
        // The copy leaves the runtime's colour image a render target, as it was handed out.
        if (plan.mode != Mode::kTwinDepth && (runtime.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0) {
            reason = "the runtime's image is not a render target";
            return false;
        }
        return true;
    }

    // The Direct3D 12 twin, shared and imported into the game's device.
    bool MakeTwin(Swapchain& chain, Image& image, std::string& reason) {
        const Plan& plan = chain.plan;
        const bool resolve = plan.mode == Mode::kResolve;
        const bool depth = plan.mode == Mode::kTwinDepth;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = plan.width;
        desc.Height = plan.height;
        desc.DepthOrArraySize = static_cast<UINT16>(plan.array_size);
        desc.MipLevels = static_cast<UINT16>(resolve ? 1 : plan.mip_count);
        desc.Format = plan.storage;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (depth) {
            // Direct3D 12 allows no simultaneous access to depth: the copy
            // transitions the twin itself.
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        } else {
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
            if (plan.unordered_access && !resolve) {
                desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            }
        }
        HRESULT hr = device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc,
                                                       D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&image.twin));
        if (FAILED(hr)) {
            reason = Failure("Creating a shared Direct3D 12 texture", hr);
            return false;
        }
        image.twin->SetName(L"VectorXR Vulkan bridge image");
        chain.twin_bytes += device12->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
        HANDLE handle = nullptr;
        hr = device12->CreateSharedHandle(image.twin.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
        if (FAILED(hr)) {
            reason = Failure("Sharing a Direct3D 12 texture", hr);
            return false;
        }
        const bool imported = ImportTwin(plan, image, handle, desc.MipLevels, reason);
        CloseHandle(handle);
        return imported;
    }

    // Before the session is the bridge's: one small colour twin made as a
    // swapchain's are (a shared Direct3D 12 texture, imported into the game's
    // device and bound) and let go at once. What the device says it imports
    // is only asked until then; once the runtime's session is Direct3D 12, a
    // twin that cannot be made leaves the game without swapchains. Nothing is
    // submitted to either queue and nothing of it is kept.
    bool ProbeTwin(std::string& reason) {
        Swapchain chain;
        Plan& plan = chain.plan;
        plan.mode = Mode::kTwin;
        plan.format = VK_FORMAT_R8G8B8A8_SRGB;
        plan.dxgi = static_cast<DXGI_FORMAT>(RuntimeFormat(plan.format));
        plan.storage = plan.dxgi; // typed, as a swapchain's that is not mutable
        plan.width = 16;
        plan.height = 16;
        plan.usage = kColorUsage;
        chain.images.emplace_back();
        const bool made = MakeTwin(chain, chain.images.back(), reason);
        DestroyVulkan(chain);
        return made;
    }

    bool ImportTwin(const Plan& plan, Image& image, HANDLE handle, std::uint32_t mips, std::string& reason) {
        const bool resolve = plan.mode == Mode::kResolve;
        VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
        VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
        if (!resolve && !plan.view_formats.empty()) {
            list.viewFormatCount = static_cast<std::uint32_t>(plan.view_formats.size());
            list.pViewFormats = plan.view_formats.data();
            external.pNext = &list;
        }
        VkImageCreateInfo create{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        create.pNext = &external;
        create.flags = resolve ? 0 : plan.flags;
        create.imageType = VK_IMAGE_TYPE_2D;
        create.format = plan.format;
        create.extent = {plan.width, plan.height, 1};
        create.mipLevels = mips;
        create.arrayLayers = plan.array_size;
        create.samples = VK_SAMPLE_COUNT_1_BIT;
        create.tiling = VK_IMAGE_TILING_OPTIMAL;
        create.usage = resolve ? kColorUsage : plan.usage;
        create.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        create.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkResult result = vk.vkCreateImage(device, &create, nullptr, &image.twin_image);
        if (result != VK_SUCCESS) {
            reason = VkFailure("Creating the Vulkan image of a shared texture", result);
            return false;
        }
        VkMemoryDedicatedRequirements dedicated_requirements{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
        VkMemoryRequirements2 requirements{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        requirements.pNext = &dedicated_requirements;
        VkImageMemoryRequirementsInfo2 requirements_info{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
        requirements_info.image = image.twin_image;
        vk.vkGetImageMemoryRequirements2(device, &requirements_info, &requirements);
        VkMemoryWin32HandlePropertiesKHR handle_properties{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
        result = vk.vkGetMemoryWin32HandlePropertiesKHR(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT,
                                                        handle, &handle_properties);
        if (result != VK_SUCCESS) {
            reason = VkFailure("vkGetMemoryWin32HandlePropertiesKHR", result);
            return false;
        }
        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicated.image = image.twin_image;
        VkImportMemoryWin32HandleInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
        import.pNext = &dedicated;
        import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
        import.handle = handle;
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.pNext = &import;
        allocate.allocationSize = requirements.memoryRequirements.size;
        if (!MemoryType(requirements.memoryRequirements.memoryTypeBits & handle_properties.memoryTypeBits,
                        allocate.memoryTypeIndex)) {
            reason = "no memory type imports the shared texture";
            return false;
        }
        result = vk.vkAllocateMemory(device, &allocate, nullptr, &image.twin_memory);
        if (result == VK_SUCCESS) {
            result = vk.vkBindImageMemory(device, image.twin_image, image.twin_memory, 0);
        }
        if (result != VK_SUCCESS) {
            reason = VkFailure("Importing a shared texture's memory", result);
            return false;
        }
        return true;
    }

    // Records the twin's copy into the runtime's image. The runtime's colour
    // images are render targets whenever the game holds them, its depth images
    // depth targets; colour twins, with simultaneous access, need no
    // transition of their own, depth twins go to copy source and back.
    bool RecordCopy(Swapchain& chain, Image& image, Copy& copy, std::uint32_t query, std::string& reason) {
        const HRESULT hr =
            device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&copy.allocator));
        if (FAILED(hr)) {
            reason = Failure("Creating the bridge's copy commands", hr);
            return false;
        }
        copy.query = query;
        if (queue_trace && chain.timestamps) {
            // Optional instrumentation cannot turn a working copy into a
            // failure. Each recording is reused only after its done fence.
            ComPtr<ID3D12GraphicsCommandList> marker;
            if (SUCCEEDED(device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, copy.allocator.Get(),
                                                      nullptr, IID_PPV_ARGS(&marker)))) {
                marker->EndQuery(chain.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query);
                if (SUCCEEDED(marker->Close())) copy.before_wait = std::move(marker);
            }
        }
        return RecordCopyList(chain, image, copy, image.twin.Get(), copy.list, reason);
    }

    // The copy of `source` (the twin, or the late depth copy) into the
    // runtime's image, recorded into `list` from `copy`'s allocator, with
    // `copy`'s timestamps.
    bool RecordCopyList(Swapchain& chain, Image& image, Copy& copy, ID3D12Resource* source,
                        ComPtr<ID3D12GraphicsCommandList>& list, std::string& reason) {
        HRESULT hr = device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, copy.allocator.Get(), nullptr,
                                                 IID_PPV_ARGS(&list));
        if (FAILED(hr)) {
            reason = Failure("Creating the bridge's copy commands", hr);
            return false;
        }
        const std::uint32_t query = copy.query + (copy.before_wait ? 2u : 0u);
        if (copy.before_wait) list->EndQuery(chain.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, copy.query + 1);
        const bool depth = chain.plan.mode == Mode::kTwinDepth;
        D3D12_RESOURCE_BARRIER barriers[2]{};
        barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[0].Transition.pResource = image.runtime.Get();
        barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barriers[0].Transition.StateBefore =
            depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
        barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[1].Transition.pResource = source;
        barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        const UINT count = depth ? 2 : 1;
        list->ResourceBarrier(count, barriers);
        if (chain.timestamps) {
            list->EndQuery(chain.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query);
        }
        list->CopyResource(image.runtime.Get(), source);
        if (chain.timestamps) {
            list->EndQuery(chain.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query + 1);
        }
        for (D3D12_RESOURCE_BARRIER& barrier : barriers) {
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        }
        list->ResourceBarrier(count, barriers);
        if (chain.timestamps) {
            if (copy.before_wait) list->EndQuery(chain.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, copy.query + 4);
            list->ResolveQueryData(chain.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, copy.query,
                                   copy.before_wait ? 5u : 2u, chain.stamps.Get(), copy.query * sizeof(UINT64));
        }
        hr = list->Close();
        if (FAILED(hr)) {
            reason = Failure("Recording the bridge's copy", hr);
            return false;
        }
        ++recordings;
        return true;
    }

    // A recording of the image's copy whose last execution is done (holding
    // `mutex`): one more is made while fewer than kCopyRecordings exist, and
    // otherwise the oldest is waited for, a while (with `wait`). nullptr:
    // none in time.
    Copy* ReadyCopy(Swapchain& chain, Image& image, std::uint32_t index, bool wait = true) {
        UINT64 completed = done->GetCompletedValue();
        ReadCopyTimes(chain, image, completed);
        for (Copy& copy : image.copies) {
            if (copy.done <= completed) {
                return &copy;
            }
        }
        if (image.copies.size() < kCopyRecordings) {
            std::string reason;
            const auto query = static_cast<std::uint32_t>((index * kCopyRecordings + image.copies.size()) * CopyStride());
            image.copies.emplace_back();
            if (RecordCopy(chain, image, image.copies.back(), query, reason)) {
                return &image.copies.back();
            }
            image.copies.pop_back();
        }
        auto oldest = std::min_element(image.copies.begin(), image.copies.end(),
                                       [](const Copy& a, const Copy& b) { return a.done < b.done; });
        if (wait && oldest != image.copies.end() && WaitFence(done.Get(), oldest->done, kRecordingWaitMs)) {
            completed = done->GetCompletedValue();
            ReadCopyTimes(chain, image, completed);
            return &*oldest;
        }
        return nullptr;
    }

    // Queues `copy` of the image into its runtime image on the bridge's queue
    // (holding `mutex`), behind the game's rendering into it ("written"
    // reaching `after`) and ahead of anything else queued there for the
    // image (Frame Generation's capture). Returns the done value it signals.
    UINT64 QueueCopy(Swapchain& chain, Image& image, Copy& copy, UINT64 after, bool late = false) {
        if (copy.before_wait) {
            ID3D12CommandList* marker[] = {copy.before_wait.Get()};
            queue->ExecuteCommandLists(1, marker);
        }
        if (after != 0) {
            queue->Wait(written.Get(), after);
        }
        ID3D12CommandList* lists[] = {late ? copy.late.Get() : copy.list.Get()};
        queue->ExecuteCommandLists(1, lists);
        const UINT64 value = ++done_value;
        queue->Signal(done.Get(), value);
        copy.done = value;
        copy.timed = chain.stamp_data != nullptr;
        if (!late) {
            image.done = value;
        } else {
            chain.late.last_done = std::max(chain.late.last_done, value);
        }
        chain.last_done = value;
        ++chain.copies;
        ++copies;
        return value;
    }

    // One image barrier over every mip and layer of `image`.
    static VkImageMemoryBarrier Barrier(VkImage image, VkImageAspectFlags aspect, const Plan& plan,
                                        std::uint32_t mips, VkImageLayout from, VkImageLayout to,
                                        VkAccessFlags source_access, VkAccessFlags destination_access,
                                        std::uint32_t source_family, std::uint32_t destination_family) {
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcAccessMask = source_access;
        barrier.dstAccessMask = destination_access;
        barrier.oldLayout = from;
        barrier.newLayout = to;
        barrier.srcQueueFamilyIndex = source_family;
        barrier.dstQueueFamilyIndex = destination_family;
        barrier.image = image;
        barrier.subresourceRange = {aspect, 0, mips, 0, plan.array_size};
        return barrier;
    }

    bool Record(VkCommandBuffer commands, const std::function<void(VkCommandBuffer)>& record) const {
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        // Submitted again while earlier submissions of it are pending.
        begin.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
        if (vk.vkBeginCommandBuffer(commands, &begin) != VK_SUCCESS) {
            return false;
        }
        record(commands);
        return vk.vkEndCommandBuffer(commands) == VK_SUCCESS;
    }

    // The image's hand-overs between the game's queue and Direct3D 12,
    // recorded once (recording does not touch the queue).
    //   first_acquire: from UNDEFINED to the attachment layout (first use, or
    //     after a release that was never submitted);
    //   acquire: from Direct3D 12 (the external queue family, GENERAL) to the
    //     game's queue family and the attachment layout, after the done wait;
    //   release: from the attachment layout and the game's queue family to
    //     Direct3D 12, in the submission that signals "written".
    // kResolve: the game renders into its private image, which stays the
    // game's; the release resolves it into the twin (taken over implicitly,
    // its content undefined) and hands the twin to Direct3D 12. kPrivate: only
    // first_acquire.
    bool RecordHandOvers(Swapchain& chain, Image& image, std::string& reason) {
        const Plan& plan = chain.plan;
        VkCommandBuffer buffers[3]{};
        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocate.commandPool = chain.pool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 3;
        VkResult result = vk.vkAllocateCommandBuffers(device, &allocate, buffers);
        if (result != VK_SUCCESS) {
            reason = VkFailure("Allocating the bridge's command buffers", result);
            return false;
        }
        constexpr VkAccessFlags kReadWrite = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        constexpr std::uint32_t kIgnored = VK_QUEUE_FAMILY_IGNORED;
        constexpr std::uint32_t kExternal = VK_QUEUE_FAMILY_EXTERNAL;
        const VkImage game_image = image.private_image ? image.private_image : image.twin_image;
        bool recorded = true;
        if (plan.mode == Mode::kResolve) {
            const VkImageAspectFlags color = VK_IMAGE_ASPECT_COLOR_BIT;
            image.first_acquire = buffers[0];
            recorded = Record(buffers[0], [&](VkCommandBuffer commands) {
                const VkImageMemoryBarrier barrier =
                    Barrier(image.private_image, color, plan, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0,
                            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, kIgnored,
                            kIgnored);
                vk.vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                        &barrier);
            });
            image.release = buffers[2];
            recorded = recorded && Record(buffers[2], [&](VkCommandBuffer commands) {
                // After the game's rendering, and (the source stage chained
                // with the acquire's done wait) after the copy that last read
                // the twin.
                const VkImageMemoryBarrier before[2] = {
                    Barrier(image.private_image, color, plan, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                            VK_ACCESS_TRANSFER_READ_BIT, kIgnored, kIgnored),
                    Barrier(image.twin_image, color, plan, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, kIgnored,
                            kIgnored),
                };
                vk.vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                        0, nullptr, 0, nullptr, 2, before);
                VkImageResolve region{};
                region.srcSubresource = {color, 0, 0, plan.array_size};
                region.dstSubresource = {color, 0, 0, plan.array_size};
                region.extent = {plan.width, plan.height, 1};
                vk.vkCmdResolveImage(commands, image.private_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     image.twin_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                // The private image back in the layout OpenXR promises; the
                // twin to Direct3D 12.
                const VkImageMemoryBarrier after[2] = {
                    Barrier(image.private_image, color, plan, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0,
                            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, kIgnored,
                            kIgnored),
                    Barrier(image.twin_image, color, plan, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, 0, family, kExternal),
                };
                vk.vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                        0, 0, nullptr, 0, nullptr, 2, after);
            });
        } else {
            image.first_acquire = buffers[0];
            recorded = Record(buffers[0], [&](VkCommandBuffer commands) {
                const VkImageMemoryBarrier barrier =
                    Barrier(game_image, plan.aspect, plan, plan.mip_count, VK_IMAGE_LAYOUT_UNDEFINED, plan.layout, 0,
                            kReadWrite, kIgnored, kIgnored);
                vk.vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
            });
            if (plan.mode != Mode::kPrivate) {
                image.acquire = buffers[1];
                recorded = recorded && Record(buffers[1], [&](VkCommandBuffer commands) {
                    const VkImageMemoryBarrier barrier =
                        Barrier(game_image, plan.aspect, plan, plan.mip_count, VK_IMAGE_LAYOUT_GENERAL, plan.layout, 0,
                                kReadWrite, kExternal, family);
                    vk.vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
                });
                image.release = buffers[2];
                recorded = recorded && Record(buffers[2], [&](VkCommandBuffer commands) {
                    const VkImageMemoryBarrier barrier =
                        Barrier(game_image, plan.aspect, plan, plan.mip_count, plan.layout, VK_IMAGE_LAYOUT_GENERAL,
                                VK_ACCESS_MEMORY_WRITE_BIT, 0, family, kExternal);
                    vk.vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                            &barrier);
                });
            }
        }
        if (!recorded) {
            reason = "Recording the bridge's hand-overs failed";
            return false;
        }
        return true;
    }

    // --- The depth probe (VECTORXR_FRAMEGEN_DEPTH_BRIDGE_PROBE=1) ---------

    // The probe's buffers and recording of a depth swapchain, at its first
    // probe (holding `mutex`). False: it is not probed (reported once).
    bool MakeProbe(Swapchain& chain) {
        DepthProbe& probe = chain.probe;
        if (probe.unavailable) return false;
        if (probe.buffer) return true;
        const Plan& plan = chain.plan;
        const auto fail = [&](const std::string& why) {
            probe.unavailable = true;
            Info("the depth probe leaves a depth swapchain out: " + why + " (" + Describe(chain) + ").");
            return false;
        };
        if (plan.format != VK_FORMAT_D32_SFLOAT && plan.format != VK_FORMAT_D32_SFLOAT_S8_UINT) {
            return fail("only 32-bit float depth is probed");
        }
        if (plan.mip_count != 1 || chain.images.empty() || !chain.images.front().runtime) {
            return fail("mipmapped depth is not probed");
        }
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = VkDeviceSize{kProbePoints} * plan.array_size * sizeof(float);
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vk.vkCreateBuffer(device, &info, nullptr, &probe.buffer) != VK_SUCCESS) {
            probe.buffer = VK_NULL_HANDLE;
            return fail("its buffer could not be made");
        }
        VkMemoryRequirements requirements{};
        vk.vkGetBufferMemoryRequirements(device, probe.buffer, &requirements);
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = UINT32_MAX;
        constexpr VkMemoryPropertyFlags kHost = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (std::uint32_t i = 0; i < memory.memoryTypeCount && allocate.memoryTypeIndex == UINT32_MAX; ++i) {
            if ((requirements.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & kHost) == kHost) {
                allocate.memoryTypeIndex = i;
            }
        }
        void* mapped = nullptr;
        if (allocate.memoryTypeIndex == UINT32_MAX ||
            vk.vkAllocateMemory(device, &allocate, nullptr, &probe.memory) != VK_SUCCESS) {
            probe.memory = VK_NULL_HANDLE;
            return fail("no host memory for its buffer");
        }
        if (vk.vkBindBufferMemory(device, probe.buffer, probe.memory, 0) != VK_SUCCESS ||
            vk.vkMapMemory(device, probe.memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
            return fail("its buffer could not be mapped");
        }
        probe.twin = static_cast<const float*>(mapped);
        // Direct3D 12 copies depth by whole subresources: each slice's
        // (mip 0, the depth plane) at a placement of its own.
        const D3D12_RESOURCE_DESC desc = chain.images.front().runtime->GetDesc();
        probe.footprints.resize(plan.array_size);
        UINT64 bytes = 0;
        device12->GetCopyableFootprints(&desc, 0, plan.array_size, 0, probe.footprints.data(), nullptr, nullptr, &bytes);
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = std::max<UINT64>(bytes, 256);
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* readback = nullptr;
        if (FAILED(device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                                                     nullptr, IID_PPV_ARGS(&probe.readback))) ||
            FAILED(probe.readback->Map(0, nullptr, &readback)) ||
            FAILED(device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&probe.allocator))) ||
            FAILED(device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, probe.allocator.Get(), nullptr,
                                               IID_PPV_ARGS(&probe.list))) ||
            FAILED(probe.list->Close())) {
            return fail("its Direct3D 12 readback could not be made");
        }
        probe.runtime = static_cast<const std::uint8_t*>(readback);
        Info("the depth probe reads a depth swapchain's twin and runtime image (" + Describe(chain) +
             "): its Direct3D 12 readback holds " + std::to_string(MiB(bytes)) + " MiB.");
        return true;
    }

    // A recording reading a grid of kProbeGrid x kProbeGrid texels of each
    // slice of `image`'s twin (the depth plane, mip 0) on the game's queue
    // into `buffer`, four bytes a texel from texel `first` on (slice by
    // slice, row by row), from the attachment layout and back (holding
    // `mutex`). Null when it could not be made.
    VkCommandBuffer RecordGridRead(Swapchain& chain, Image& image, VkBuffer buffer, std::uint32_t first) {
        const Plan& plan = chain.plan;
        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocate.commandPool = chain.pool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 1;
        VkCommandBuffer commands = VK_NULL_HANDLE;
        if (vk.vkAllocateCommandBuffers(device, &allocate, &commands) != VK_SUCCESS) {
            return VK_NULL_HANDLE;
        }
        std::vector<VkBufferImageCopy> regions;
        for (std::uint32_t slice = 0; slice < plan.array_size; ++slice) {
            for (std::uint32_t j = 0; j < kProbeGrid; ++j) {
                for (std::uint32_t i = 0; i < kProbeGrid; ++i) {
                    VkBufferImageCopy region{};
                    region.bufferOffset =
                        (VkDeviceSize{first} + VkDeviceSize{slice} * kProbePoints + j * kProbeGrid + i) * sizeof(float);
                    region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, slice, 1};
                    region.imageOffset = {static_cast<std::int32_t>(GridX(plan, i)),
                                          static_cast<std::int32_t>(GridY(plan, j)), 0};
                    region.imageExtent = {1, 1, 1};
                    regions.push_back(region);
                }
            }
        }
        const bool recorded = Record(commands, [&](VkCommandBuffer cb) {
            const VkImageMemoryBarrier before =
                Barrier(image.twin_image, plan.aspect, plan, 1, plan.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_QUEUE_FAMILY_IGNORED,
                        VK_QUEUE_FAMILY_IGNORED);
            vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                    nullptr, 0, nullptr, 1, &before);
            vk.vkCmdCopyImageToBuffer(cb, image.twin_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer,
                                      static_cast<std::uint32_t>(regions.size()), regions.data());
            const VkImageMemoryBarrier after =
                Barrier(image.twin_image, plan.aspect, plan, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, plan.layout,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
            VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0,
                                    nullptr, 1, &after);
        });
        return recorded ? commands : VK_NULL_HANDLE;
    }
    static std::uint32_t GridX(const Plan& plan, std::uint32_t i) {
        return std::min(plan.width - 1, (2 * i + 1) * plan.width / (2 * kProbeGrid));
    }
    static std::uint32_t GridY(const Plan& plan, std::uint32_t j) {
        return std::min(plan.height - 1, (2 * j + 1) * plan.height / (2 * kProbeGrid));
    }

    // The recording reading the grid of `image`'s twin into the probe's
    // buffer on the game's queue, from the attachment layout and back
    // (holding `mutex`), when a probe of the swapchain is due; else null.
    VkCommandBuffer ProbeCommands(Swapchain& chain, Image& image) {
        DepthProbe& probe = chain.probe;
        const auto now = std::chrono::steady_clock::now();
        if (probe.pending || now < probe.next || !MakeProbe(chain)) {
            return VK_NULL_HANDLE;
        }
        if (!image.probe) {
            image.probe = RecordGridRead(chain, image, probe.buffer, 0);
            if (!image.probe) {
                probe.unavailable = true;
                return VK_NULL_HANDLE;
            }
        }
        probe.next = now + kProbeInterval;
        return image.probe;
    }

    // The runtime image's slices read on the bridge's queue after `image`'s
    // copy, or with `copied` false, as it stays without one (holding
    // `mutex`); the probe is pending from here on.
    void QueueRuntimeProbe(Swapchain& chain, Image& image, std::uint32_t index, std::uint64_t serial, bool copied) {
        DepthProbe& probe = chain.probe;
        if (FAILED(probe.allocator->Reset()) || FAILED(probe.list->Reset(probe.allocator.Get(), nullptr))) {
            return;
        }
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = image.runtime.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        probe.list->ResourceBarrier(1, &barrier);
        for (std::uint32_t slice = 0; slice < probe.footprints.size(); ++slice) {
            D3D12_TEXTURE_COPY_LOCATION source{image.runtime.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            source.SubresourceIndex = slice;
            D3D12_TEXTURE_COPY_LOCATION destination{probe.readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            destination.PlacedFootprint = probe.footprints[slice];
            probe.list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        }
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        probe.list->ResourceBarrier(1, &barrier);
        if (FAILED(probe.list->Close())) {
            return;
        }
        ID3D12CommandList* lists[] = {probe.list.Get()};
        queue->ExecuteCommandLists(1, lists);
        probe.idle = MarkIdle();
        probe.serial = serial;
        probe.image = index;
        probe.copied = copied;
        probe.pending = true;
    }

    // A pending probe whose reads both finished, logged (holding `mutex`).
    void FinishProbe(XrSwapchain swapchain, Swapchain& chain) {
        DepthProbe& probe = chain.probe;
        if (!probe.pending) return;
        PollFences();
        if (lost) {
            probe.pending = false;
            return;
        }
        if (completed_serial < probe.serial || idle->GetCompletedValue() < probe.idle) return;
        probe.pending = false;
        ++probe.probes;
        const Plan& plan = chain.plan;
        const auto number = [](float value) {
            char text[32];
            std::snprintf(text, sizeof(text), "%.6g", value);
            return std::string(text);
        };
        for (std::uint32_t slice = 0; slice < plan.array_size; ++slice) {
            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint = probe.footprints[slice];
            std::uint32_t twin_nonzero = 0;
            std::uint32_t runtime_nonzero = 0;
            std::uint32_t same = 0;
            float twin_min = 0.0f, twin_max = 0.0f, runtime_min = 0.0f, runtime_max = 0.0f;
            for (std::uint32_t j = 0; j < kProbeGrid; ++j) {
                for (std::uint32_t i = 0; i < kProbeGrid; ++i) {
                    const std::uint32_t x = std::min(plan.width - 1, (2 * i + 1) * plan.width / (2 * kProbeGrid));
                    const std::uint32_t y = std::min(plan.height - 1, (2 * j + 1) * plan.height / (2 * kProbeGrid));
                    const float twin = probe.twin[slice * kProbePoints + j * kProbeGrid + i];
                    float runtime = 0.0f;
                    std::memcpy(&runtime,
                                probe.runtime + footprint.Offset + static_cast<UINT64>(footprint.Footprint.RowPitch) * y +
                                    sizeof(float) * x,
                                sizeof(float));
                    const bool first = i == 0 && j == 0;
                    twin_min = first ? twin : std::min(twin_min, twin);
                    twin_max = first ? twin : std::max(twin_max, twin);
                    runtime_min = first ? runtime : std::min(runtime_min, runtime);
                    runtime_max = first ? runtime : std::max(runtime_max, runtime);
                    twin_nonzero += twin != 0.0f ? 1 : 0;
                    runtime_nonzero += runtime != 0.0f ? 1 : 0;
                    same += std::memcmp(&twin, &runtime, sizeof(float)) == 0 ? 1 : 0;
                }
            }
            std::ostringstream stream;
            stream << "depth probe " << probe.probes << ": swapchain " << Hex(reinterpret_cast<std::uintptr_t>(swapchain))
                   << ", image " << probe.image << " of " << chain.images.size() << ", slice " << slice << ", "
                   << plan.width << "x" << plan.height << " grid of " << kProbePoints
                   << ": the twin at the hand-over (Vulkan, before the copy) nonzero=" << twin_nonzero
                   << " min=" << number(twin_min) << " max=" << number(twin_max)
                   << (probe.copied ? "; the runtime's image after the copy (Direct3D 12) nonzero="
                                    : "; no copy (the bridge's queue is stalled): the runtime's image as it stayed "
                                      "(Direct3D 12) nonzero=")
                   << runtime_nonzero
                   << " min=" << number(runtime_min) << " max=" << number(runtime_max) << "; same in both=" << same
                   << ".";
            Info(stream.str());
        }
    }

    // --- When the game's depth is taken (LateDepth) ------------------------

    static const char* DepthTimingName(DepthTiming timing) {
        switch (timing) {
        case DepthTiming::kEndFrame:
            return "end-frame";
        case DepthTiming::kLate:
            return "late";
        case DepthTiming::kPrivate:
            return "private";
        default:
            return "auto";
        }
    }

    // The bits of a depth texel a grid read holds (four bytes a texel; D16's
    // depth takes two of them, D24's three).
    static std::uint32_t DepthBits(VkFormat format) {
        switch (format) {
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_D16_UNORM_S8_UINT:
            return 0xFFFFu;
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D24_UNORM_S8_UINT:
            return 0xFFFFFFu;
        default:
            return 0xFFFFFFFFu;
        }
    }

    // The check's buffer, at its first check (holding `mutex`). False: the
    // swapchain is not checked (reported once), and its depth is taken at the
    // hand-over.
    bool MakeLateCheck(Swapchain& chain) {
        LateDepth& late = chain.late;
        if (late.unavailable) return false;
        if (late.buffer) return true;
        const Plan& plan = chain.plan;
        const auto fail = [&](const std::string& why) {
            late.unavailable = true;
            Info("the depth timing check leaves a depth swapchain out, its depth is taken at the hand-over: " + why +
                 " (" + Describe(chain) + ").");
            return false;
        };
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = VkDeviceSize{2} * kProbePoints * plan.array_size * sizeof(std::uint32_t);
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vk.vkCreateBuffer(device, &info, nullptr, &late.buffer) != VK_SUCCESS) {
            late.buffer = VK_NULL_HANDLE;
            return fail("its buffer could not be made");
        }
        VkMemoryRequirements requirements{};
        vk.vkGetBufferMemoryRequirements(device, late.buffer, &requirements);
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = UINT32_MAX;
        constexpr VkMemoryPropertyFlags kHost = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (std::uint32_t i = 0; i < memory.memoryTypeCount && allocate.memoryTypeIndex == UINT32_MAX; ++i) {
            if ((requirements.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & kHost) == kHost) {
                allocate.memoryTypeIndex = i;
            }
        }
        void* mapped = nullptr;
        if (allocate.memoryTypeIndex == UINT32_MAX ||
            vk.vkAllocateMemory(device, &allocate, nullptr, &late.memory) != VK_SUCCESS) {
            late.memory = VK_NULL_HANDLE;
            return fail("no host memory for its buffer");
        }
        if (vk.vkBindBufferMemory(device, late.buffer, late.memory, 0) != VK_SUCCESS ||
            vk.vkMapMemory(device, late.memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
            return fail("its buffer could not be mapped");
        }
        late.grid = static_cast<const std::uint32_t*>(mapped);
        late.reads.assign(chain.images.size() * 2, VK_NULL_HANDLE);
        return true;
    }

    // The check's grid read of `image` (`which` 0 at its hand-over, 1 at the
    // next acquire), recorded at its first use (holding `mutex`); null when
    // it could not be.
    VkCommandBuffer LateRead(Swapchain& chain, Image& image, std::uint32_t index, std::uint32_t which) {
        LateDepth& late = chain.late;
        if (late.unavailable || !late.buffer || 2 * index + which >= late.reads.size()) return VK_NULL_HANDLE;
        VkCommandBuffer& commands = late.reads[2 * index + which];
        if (!commands) {
            commands = RecordGridRead(chain, image, late.buffer, which * chain.plan.array_size * kProbePoints);
            if (!commands) {
                late.unavailable = true;
                Info("the depth timing check leaves a depth swapchain out, its depth is taken at the hand-over: its "
                     "grid read could not be recorded (" +
                     Describe(chain) + ").");
            }
        }
        return commands;
    }

    // A check whose grid reads both finished, judged (holding `mutex`).
    void FinishLateCheck(XrSwapchain swapchain, Swapchain& chain) {
        LateDepth& late = chain.late;
        if (late.step != LateDepth::Step::kQueued) return;
        PollFences();
        if (lost) {
            late.step = LateDepth::Step::kIdle;
            return;
        }
        if (completed_serial < late.serial) return;
        late.step = LateDepth::Step::kIdle;
        ++late.checks;
        const Plan& plan = chain.plan;
        const std::uint32_t bits = DepthBits(plan.format);
        struct Found {
            bool varies{false};
            std::uint32_t nonzero{0};
            std::uint32_t first{0};
        };
        Found found[2];
        for (std::uint32_t which = 0; which < 2; ++which) {
            for (std::uint32_t slice = 0; slice < plan.array_size; ++slice) {
                const std::uint32_t* grid =
                    late.grid + (std::size_t{which} * plan.array_size + slice) * kProbePoints;
                const std::uint32_t first = grid[0] & bits;
                if (slice == 0) found[which].first = first;
                for (std::uint32_t point = 0; point < kProbePoints; ++point) {
                    const std::uint32_t value = grid[point] & bits;
                    found[which].varies = found[which].varies || value != first;
                    found[which].nonzero += value != 0 ? 1 : 0;
                }
            }
        }
        const bool at_end = found[0].varies;
        const bool after = found[1].varies;
        const std::string name = "swapchain " + Hex(reinterpret_cast<std::uintptr_t>(swapchain));
        // Counted always; logged as it changes to or from depth found only
        // at the acquire (a game that keeps its depth uniform or empty, or
        // writes it in time, is not worth a line a check).
        const bool late_only = after && !at_end;
        ++(at_end ? late.at_end_checks : late_only ? late.late_only_checks : late.neither_checks);
        const bool was_late_only = late.last_at_end && late.last_after && !*late.last_at_end && *late.last_after;
        const bool changed = late.last_at_end != at_end || late.last_after != after;
        late.last_at_end = at_end;
        late.last_after = after;
        if (changed && (late_only || was_late_only)) {
            const std::uint32_t points = kProbePoints * plan.array_size;
            const auto finding = [&](const Found& f) {
                std::ostringstream text;
                if (f.varies) {
                    text << "varies (" << f.nonzero << " of " << points << " texels nonzero)";
                } else {
                    text << "is uniform (" << Hex(f.first) << " in all " << points << " texels)";
                }
                return text.str();
            };
            Info("depth timing check " + std::to_string(late.checks) + " of " + name + ", image " +
                 std::to_string(late.image) + ": at its hand-over (the frame's end) the game's depth " +
                 finding(found[0]) + "; at the swapchain's next acquire it " + finding(found[1]) + " (" +
                 Describe(chain) + ").");
        }
        switch (depth_timing) {
        case DepthTiming::kAuto:
            if (!late.engaged) {
                if (!at_end && after) {
                    if (++late.streak >= kLateAfterChecks && !late.resource_failed) {
                        late.engaged = true;
                        late.streak = 0;
                        late.quiet = 0;
                        ++late.engagements;
                        Info("the game writes its depth after its frame's end (" + name + ": " +
                             std::to_string(kLateAfterChecks) +
                             " checks in a row found it only at the swapchain's next acquire): from now on each "
                             "acquire copies the image handed over last, and each hand-over gives the runtime that "
                             "copy, the frame before's depth (" +
                             Describe(chain) + ").");
                    }
                } else {
                    late.streak = 0;
                }
            } else if (at_end || (!after && ++late.quiet >= kLateQuietChecks)) {
                late.engaged = false;
                late.fresh = false;
                late.streak = 0;
                late.quiet = 0;
                ReapLateResource(chain);
                Info("the game's depth is taken at its hand-over again (" + name + ": " +
                     (at_end ? std::string("it is in its image at the frame's end")
                             : std::to_string(kLateQuietChecks) + " checks in a row found no depth either way") +
                     ").");
            } else if (after) {
                late.quiet = 0;
            }
            break;
        case DepthTiming::kEndFrame:
            if (!at_end && after && !late.reported_end_frame) {
                late.reported_end_frame = true;
                Info("the game's depth (" + name +
                     ") varies only at the swapchain's next acquire, after its frame's end; "
                     "VECTORXR_VULKAN_BRIDGE_DEPTH=end-frame keeps taking it at the hand-over, where it is not.");
            }
            break;
        default:
            break;
        }
    }

    // The late copy and its recordings, when first taken (holding `mutex`).
    // False: it could not be made (reported once), and depth stays the
    // hand-over's.
    bool EnsureLateResource(Swapchain& chain) {
        LateDepth& late = chain.late;
        if (late.resource) return true;
        if (late.resource_failed || chain.images.empty() || !chain.images.front().twin) return false;
        const D3D12_RESOURCE_DESC desc = chain.images.front().twin->GetDesc();
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        HRESULT hr = device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                       nullptr, IID_PPV_ARGS(&late.resource));
        late.allocators.assign(chain.images.size(), nullptr);
        late.lists.assign(chain.images.size(), nullptr);
        late.list_done.assign(chain.images.size(), 0);
        for (std::size_t i = 0; SUCCEEDED(hr) && i < chain.images.size(); ++i) {
            hr = device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&late.allocators[i]));
            if (SUCCEEDED(hr)) {
                hr = device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, late.allocators[i].Get(), nullptr,
                                                 IID_PPV_ARGS(&late.lists[i]));
            }
            if (FAILED(hr)) break;
            D3D12_RESOURCE_BARRIER barriers[2]{};
            for (D3D12_RESOURCE_BARRIER& barrier : barriers) {
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            }
            barriers[0].Transition.pResource = chain.images[i].twin.Get();
            barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barriers[1].Transition.pResource = late.resource.Get();
            barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            late.lists[i]->ResourceBarrier(2, barriers);
            late.lists[i]->CopyResource(late.resource.Get(), chain.images[i].twin.Get());
            for (D3D12_RESOURCE_BARRIER& barrier : barriers) {
                std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            }
            late.lists[i]->ResourceBarrier(2, barriers);
            hr = late.lists[i]->Close();
        }
        if (FAILED(hr)) {
            late.resource.Reset();
            late.allocators.clear();
            late.lists.clear();
            late.list_done.clear();
            late.resource_failed = true;
            late.engaged = false;
            Info(Failure("Making the late depth copy", hr) + ": the game's depth is taken at the hand-over (" +
                 Describe(chain) + ").");
            return false;
        }
        late.bytes = device12->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
        Info("the late depth copy of a depth swapchain holds " + std::to_string(MiB(late.bytes)) + " MiB (" +
             Describe(chain) + ").");
        return true;
    }

    // At an acquire on a depth swapchain, before the image acquired is
    // handled (holding `mutex`): what the game left in the image handed over
    // last, after its frame's end, is read for a pending check and, while
    // depth is taken from here, copied into the late copy: the image goes to
    // Direct3D 12 and straight back to the game's queue, behind the copy.
    void LateAtAcquire(XrSwapchain swapchain, Swapchain& chain) {
        LateDepth& late = chain.late;
        FinishLateCheck(swapchain, chain);
        const std::optional<std::uint32_t> handed = std::exchange(late.handed, std::nullopt);
        const bool checking = late.step == LateDepth::Step::kHandedOver;
        if (checking) late.step = LateDepth::Step::kIdle; // unless queued below
        if (!handed || *handed >= chain.images.size()) return;
        // Only between frames: with another of its images acquired and not
        // handed over yet (a game acquiring ahead, or its next frame begun
        // before this one ended), the game may be rendering into it now.
        if (chain.acquired.size() != 1) return;
        Image& image = chain.images[*handed];
        if (image.state != State::kGame || !image.acquire) return;
        const VkCommandBuffer check =
            checking && late.image == *handed ? LateRead(chain, image, *handed, 1) : VK_NULL_HANDLE;
        bool copy = late.engaged && EnsureLateResource(chain);
        if (copy && late.list_done[*handed] > done->GetCompletedValue()) {
            // The image's list is still queued from its last acquire (the
            // bridge's queue is behind), and Direct3D 12 forbids executing a
            // command list again before its last execution is done: no copy
            // this time. The image stays the game's, and its next hand-over
            // copies the twin, as while depth is not taken from here.
            copy = false;
            ++late.skipped;
            ++late_skips;
        }
        if (!check && !copy) return;
        std::uint64_t serial = 0;
        if (!copy) {
            if (Submit(check, 0, 0, serial) != VK_SUCCESS) {
                ++chain.failed_submits;
                return;
            }
            chain.last_serial = serial;
            late.step = LateDepth::Step::kQueued;
            late.serial = serial;
            return;
        }
        const UINT64 written_next = written_value + 1;
        const VkCommandBuffer commands[2] = {check, image.release};
        if (Submit(check ? std::span<const VkCommandBuffer>(commands, 2)
                         : std::span<const VkCommandBuffer>(commands + 1, 1),
                   0, written_next, serial) != VK_SUCCESS) {
            ++chain.failed_submits;
            return;
        }
        written_value = written_next;
        image.state = State::kExternal;
        // Its release's giving back (Image::handed_back) is undone: should
        // the giving back below be refused, its next acquire must submit.
        image.handed_back = false;
        chain.last_serial = serial;
        if (check) {
            late.step = LateDepth::Step::kQueued;
            late.serial = serial;
        }
        queue->Wait(written.Get(), written_next);
        ID3D12CommandList* lists[] = {late.lists[*handed].Get()};
        queue->ExecuteCommandLists(1, lists);
        const UINT64 value = ++done_value;
        queue->Signal(done.Get(), value);
        late.list_done[*handed] = value;
        late.last_done = std::max(late.last_done, value);
        image.done = value;
        chain.last_done = value;
        late.fresh = true;
        ++late.copies;
        std::uint64_t back = 0;
        if (Submit(image.acquire, value, 0, back) == VK_SUCCESS) {
            image.state = State::kGame;
            image.handed_back = true;
            chain.last_serial = back;
        } else {
            // It stays with the bridge: its next acquire gives it back.
            ++chain.failed_submits;
        }
    }

    Swapchain* Find(XrSwapchain swapchain) {
        const auto it = swapchains.find(swapchain);
        return it == swapchains.end() ? nullptr : &it->second;
    }
    const Swapchain* Find(XrSwapchain swapchain) const {
        const auto it = swapchains.find(swapchain);
        return it == swapchains.end() ? nullptr : &it->second;
    }
};

VulkanBridge::VulkanBridge() = default;

VulkanBridge::~VulkanBridge() {
    // Process teardown: the devices may be gone, so nothing is waited for,
    // destroyed or released; the Vulkan handles are dropped.
    if (impl_) {
        for (auto& [swapchain, chain] : impl_->swapchains) {
            Impl::DetachGpu(chain);
        }
        for (Impl::Swapchain& chain : impl_->retired) {
            Impl::DetachGpu(chain);
        }
        for (Impl::PendingRetire& pending : impl_->pending_retire) {
            Impl::DetachGpu(pending.chain);
        }
        impl_->queue.Detach();
        impl_->written.Detach();
        impl_->done.Detach();
        impl_->idle.Detach();
        impl_->adapter.Detach();
        impl_->device12.Detach();
    }
}

void VulkanBridge::SetLog(std::function<void(const std::string&)> log) {
    log_ = std::move(log);
    if (impl_) {
        std::scoped_lock lock(impl_->mutex);
        impl_->log = log_;
    }
}

void VulkanBridge::SetInfoLog(std::function<void(const std::string&)> log) {
    info_log_ = std::move(log);
    if (impl_) {
        std::scoped_lock lock(impl_->mutex);
        impl_->info_log = info_log_;
    }
}

const XrSessionCreateInfo* VulkanBridge::Begin(XrInstance instance, const XrSessionCreateInfo* info,
                                               PFN_xrGetInstanceProcAddr get_instance_proc_addr,
                                               const VulkanBridgeGame& game, std::string& reason,
                                               std::string& description) {
    End();
    reason.clear();
    description.clear();
    queried_d3d12_requirements_ = false;
    const auto* first = info ? static_cast<const XrBaseInStructure*>(info->next) : nullptr;
    if (!first || first->type != XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR) {
        reason = "its Vulkan binding is not the first structure of the session's create info";
        return nullptr;
    }
    if (const char* bridge = std::getenv("VECTORXR_VULKAN_BRIDGE"); bridge && std::string(bridge) == "off") {
        reason = "VECTORXR_VULKAN_BRIDGE=off";
        return nullptr;
    }
    const auto& vulkan_binding = *reinterpret_cast<const XrGraphicsBindingVulkanKHR*>(first);
    if (!vulkan_binding.instance || !vulkan_binding.physicalDevice || !vulkan_binding.device) {
        reason = "the Vulkan binding names no instance, physical device or device";
        return nullptr;
    }

    auto impl = std::make_unique<Impl>();
    impl->instance = vulkan_binding.instance;
    impl->physical = vulkan_binding.physicalDevice;
    impl->device = vulkan_binding.device;
    impl->family = vulkan_binding.queueFamilyIndex;
    impl->queue_index = vulkan_binding.queueIndex;
    impl->log = log_;
    impl->info_log = info_log_;
    impl->queue_trace = queue_trace_;
    Vulkan& vk = impl->vk;

    // The game's own vkGetInstanceProcAddr, else the loader's it already
    // loaded: every Vulkan call goes through the game's layers.
    vk.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(game.get_instance_proc_addr);
    if (!vk.vkGetInstanceProcAddr) {
        HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
        if (!loader) {
            loader = impl->loader = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (loader) {
            vk.vkGetInstanceProcAddr =
                reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
        }
    }
    const auto release_loader = [&] {
        if (impl->loader) {
            FreeLibrary(impl->loader);
            impl->loader = nullptr;
        }
    };
    if (!vk.vkGetInstanceProcAddr) {
        release_loader();
        reason = "no vkGetInstanceProcAddr (the Vulkan loader is not loaded)";
        return nullptr;
    }
    const VkInstance game_instance = impl->instance;
    const VkDevice game_device = impl->device;
    const auto instance_function = [&](const char* name) { return vk.vkGetInstanceProcAddr(game_instance, name); };
    const char* missing = nullptr;
#define VB_LOAD_INSTANCE(name)                                                                                     \
    vk.name = reinterpret_cast<PFN_##name>(instance_function(#name));                                              \
    if (!vk.name && !missing) missing = #name;
#define VB_LOAD_INSTANCE_11(name)                                                                                  \
    vk.name = reinterpret_cast<PFN_##name>(instance_function(#name "KHR"));                                        \
    if (!vk.name) vk.name = reinterpret_cast<PFN_##name>(instance_function(#name));                                \
    if (!vk.name && !missing) missing = #name "KHR";
    VB_INSTANCE_FUNCTIONS(VB_LOAD_INSTANCE)
    VB_INSTANCE_FUNCTIONS_11(VB_LOAD_INSTANCE_11)
#undef VB_LOAD_INSTANCE
#undef VB_LOAD_INSTANCE_11
    if (missing) {
        release_loader();
        reason = std::string("the game's Vulkan instance lacks ") + missing;
        return nullptr;
    }
    const auto device_function = [&](const char* name) { return vk.vkGetDeviceProcAddr(game_device, name); };
#define VB_LOAD_DEVICE(name)                                                                                       \
    vk.name = reinterpret_cast<PFN_##name>(device_function(#name));                                                \
    if (!vk.name && !missing) missing = #name;
#define VB_LOAD_DEVICE_11(name)                                                                                    \
    vk.name = reinterpret_cast<PFN_##name>(device_function(#name "KHR"));                                          \
    if (!vk.name) vk.name = reinterpret_cast<PFN_##name>(device_function(#name));                                  \
    if (!vk.name && !missing) missing = #name "KHR";
    VB_DEVICE_EXTENSION_FUNCTIONS(VB_LOAD_DEVICE)
    if (missing) {
        release_loader();
        reason = std::string("the game's Vulkan device lacks the bridge's extensions (") + missing + ")";
        return nullptr;
    }
    VB_DEVICE_FUNCTIONS(VB_LOAD_DEVICE)
    VB_DEVICE_FUNCTIONS_11(VB_LOAD_DEVICE_11)
#undef VB_LOAD_DEVICE
#undef VB_LOAD_DEVICE_11
    if (missing) {
        release_loader();
        reason = std::string("the game's Vulkan device lacks ") + missing;
        return nullptr;
    }

    // The game's adapter.
    VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    properties.pNext = &id;
    vk.vkGetPhysicalDeviceProperties2(impl->physical, &properties);
    if (!id.deviceLUIDValid) {
        release_loader();
        reason = "the game's Vulkan device has no adapter LUID";
        return nullptr;
    }
    LUID game_luid{};
    static_assert(sizeof(game_luid) == VK_LUID_SIZE);
    std::memcpy(&game_luid, id.deviceLUID, VK_LUID_SIZE);
    impl->api_version = properties.properties.apiVersion;

    // The runtime requires its graphics requirements to be asked for before a
    // Direct3D 12 session, and names the adapter it composes on.
    PFN_xrGetD3D12GraphicsRequirementsKHR get_requirements = nullptr;
    if (!get_instance_proc_addr ||
        XR_FAILED(get_instance_proc_addr(instance, "xrGetD3D12GraphicsRequirementsKHR",
                                         reinterpret_cast<PFN_xrVoidFunction*>(&get_requirements))) ||
        !get_requirements) {
        release_loader();
        reason = "the runtime offers no xrGetD3D12GraphicsRequirementsKHR";
        return nullptr;
    }
    XrGraphicsRequirementsD3D12KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
    queried_d3d12_requirements_ = true;
    const XrResult requirements_result = get_requirements(instance, info->systemId, &requirements);
    if (XR_FAILED(requirements_result)) {
        release_loader();
        reason = "xrGetD3D12GraphicsRequirementsKHR failed (" + std::to_string(requirements_result) + ")";
        return nullptr;
    }
    if (!SameLuid(requirements.adapterLuid, game_luid)) {
        release_loader();
        reason = "the runtime asks for Direct3D 12 on adapter " + LuidText(requirements.adapterLuid) +
                 ", and the game's Vulkan device is on adapter " + LuidText(game_luid);
        return nullptr;
    }

    // What the game's device imports: the fences as semaphores of the kind its
    // device allows (timeline semaphores when it has them, else binary ones
    // with Direct3D 12 fence values), and images by format.
    const auto semaphore_importable = [&](bool timeline) {
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkPhysicalDeviceExternalSemaphoreInfo semaphore{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO};
        semaphore.pNext = timeline ? &type : nullptr;
        semaphore.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
        VkExternalSemaphoreProperties result{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
        vk.vkGetPhysicalDeviceExternalSemaphoreProperties(impl->physical, &semaphore, &result);
        return (result.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT) != 0;
    };
    impl->timeline = game.timeline_semaphores && semaphore_importable(true);
    if (!impl->timeline && !semaphore_importable(false)) {
        release_loader();
        reason = "the game's Vulkan device cannot import Direct3D 12 fences";
        return nullptr;
    }
    vk.vkGetPhysicalDeviceMemoryProperties(impl->physical, &impl->memory);
    for (std::int64_t format = 1; format <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK; ++format) {
        if (RuntimeFormat(format) == 0) {
            continue;
        }
        const VkImageUsageFlags usage = IsDepthFormat(static_cast<VkFormat>(format)) ? kDepthUsage : kColorUsage;
        Impl::Importable entry;
        entry.plain = impl->QueryImport(static_cast<VkFormat>(format), 0, usage, {}, entry.properties);
        VkImageFormatProperties mutable_properties{};
        entry.mutable_format = impl->QueryImport(static_cast<VkFormat>(format), VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                                                 usage, {}, mutable_properties);
        if (!entry.plain && IsDepthFormat(static_cast<VkFormat>(format))) {
            // Depth the device cannot import can still be the game's own.
            VkImageFormatProperties own{};
            entry.private_depth =
                vk.vkGetPhysicalDeviceImageFormatProperties(impl->physical, static_cast<VkFormat>(format),
                                                            VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0,
                                                            &own) == VK_SUCCESS;
        }
        impl->importable[format] = entry;
    }
    if (!impl->importable[VK_FORMAT_R8G8B8A8_SRGB].plain) {
        release_loader();
        reason = "the game's Vulkan device cannot import Direct3D 12 images";
        return nullptr;
    }

    if (const char* debug = std::getenv("VECTORXR_VULKAN_BRIDGE_DEBUG"); debug && std::string(debug) == "1") {
        ComPtr<ID3D12Debug> debug_interface;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug_interface)))) {
            debug_interface->EnableDebugLayer();
            impl->debug_layer = true;
        }
    }
    if (const char* timing = std::getenv("VECTORXR_VULKAN_BRIDGE_DEPTH")) {
        const std::string value = timing;
        impl->depth_timing = value == "private"     ? Impl::DepthTiming::kPrivate
                             : value == "late"      ? Impl::DepthTiming::kLate
                             : value == "end-frame" ? Impl::DepthTiming::kEndFrame
                                                    : Impl::DepthTiming::kAuto;
    }
    if (keep_depth_private_ && impl->depth_timing != Impl::DepthTiming::kPrivate) {
        impl->depth_timing = Impl::DepthTiming::kPrivate;
        impl->depth_private_reason = "Frame Generation's Use game depth is off";
    }
    if (const char* check = std::getenv("VECTORXR_VULKAN_BRIDGE_DEPTH_CHECK"); check && std::string(check) == "always") {
        impl->check_always = true;
    }
    if (const char* interval = std::getenv("VECTORXR_VULKAN_BRIDGE_DEPTH_CHECK_MS"); interval && *interval) {
        char* end = nullptr;
        const long ms = std::strtol(interval, &end, 10);
        if (end && *end == '\0' && ms >= 0) impl->late_check_interval = std::chrono::milliseconds(ms);
    }
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) {
        hr = factory->EnumAdapterByLuid(game_luid, IID_PPV_ARGS(&adapter));
    }
    if (FAILED(hr)) {
        release_loader();
        reason = Failure("Finding the game's adapter for Direct3D 12", hr);
        return nullptr;
    }
    DXGI_ADAPTER_DESC1 adapter_desc{};
    adapter->GetDesc1(&adapter_desc);
    adapter.As(&impl->adapter);
    const D3D_FEATURE_LEVEL feature_level = std::max(requirements.minFeatureLevel, D3D_FEATURE_LEVEL_11_0);
    hr = D3D12CreateDevice(adapter.Get(), feature_level, IID_PPV_ARGS(&impl->device12));
    if (FAILED(hr)) {
        release_loader();
        reason = Failure("Creating a Direct3D 12 device on the game's adapter", hr);
        return nullptr;
    }

    // High priority, as Frame Generation's other queues: it carries only the
    // short copies and captures their work waits for, never the game's.
    D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_HIGH,
                                        D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    hr = impl->device12->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&impl->queue));
    if (FAILED(hr)) {
        release_loader();
        reason = Failure("Creating the bridge's queue", hr);
        return nullptr;
    }
    impl->queue->SetName(L"VectorXR Vulkan bridge");
    if (FAILED(impl->queue->GetTimestampFrequency(&impl->timestamp_frequency))) {
        impl->timestamp_frequency = 0;
    }

    // Begin's own failures from here on let go of what they made: nothing was
    // submitted yet.
    const auto fail = [&](const std::string& why) -> const XrSessionCreateInfo* {
        impl->DestroySessionVulkan();
        release_loader();
        reason = why;
        return nullptr;
    };
    const auto share_fence = [&](ComPtr<ID3D12Fence>& fence, VkSemaphore& semaphore, std::string& why) {
        HRESULT result = impl->device12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence));
        HANDLE handle = nullptr;
        if (SUCCEEDED(result)) {
            result = impl->device12->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
        }
        if (FAILED(result)) {
            why = Failure("Sharing the bridge's fences", result);
            return false;
        }
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        create.pNext = impl->timeline ? &type : nullptr;
        VkResult vk_result = vk.vkCreateSemaphore(game_device, &create, nullptr, &semaphore);
        if (vk_result == VK_SUCCESS) {
            VkImportSemaphoreWin32HandleInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
            import.semaphore = semaphore;
            import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
            import.handle = handle;
            vk_result = vk.vkImportSemaphoreWin32HandleKHR(game_device, &import);
        }
        CloseHandle(handle);
        if (vk_result != VK_SUCCESS) {
            why = VkFailure("Importing the bridge's fences into the game's Vulkan device", vk_result);
            return false;
        }
        return true;
    };
    std::string why;
    if (!share_fence(impl->written, impl->written_semaphore, why) ||
        !share_fence(impl->done, impl->done_semaphore, why)) {
        return fail(why);
    }
    hr = impl->device12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&impl->idle));
    if (FAILED(hr)) {
        return fail(Failure("Creating the bridge's idle fence", hr));
    }

    // The game's queue, used only inside the application's acquire and release calls.
    vk.vkGetDeviceQueue(game_device, impl->family, impl->queue_index, &impl->game_queue);
    if (!impl->game_queue) {
        return fail("the game's queue (family " + std::to_string(impl->family) + ", index " +
                    std::to_string(impl->queue_index) + ") does not exist");
    }
    for (std::uint32_t i = 0; i < kInitialFences; ++i) {
        VkFenceCreateInfo create{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fence = VK_NULL_HANDLE;
        const VkResult result = vk.vkCreateFence(game_device, &create, nullptr, &fence);
        if (result != VK_SUCCESS) {
            return fail(VkFailure("Creating the bridge's fences", result));
        }
        impl->free_fences.push_back(fence);
        ++impl->fence_count;
    }

    // The fences above were imported for real; so is one image, before the
    // session becomes Direct3D 12 (ProbeTwin).
    if (!impl->ProbeTwin(why)) {
        return fail("a shared Direct3D 12 image could not be imported into the game's Vulkan device (" + why + ")");
    }

    impl->binding.next = vulkan_binding.next;
    impl->binding.device = impl->device12.Get();
    impl->binding.queue = impl->queue.Get();
    impl->info = *info;
    impl->info.next = &impl->binding;

    std::ostringstream stream;
    stream << "adapter=\"" << Utf8(adapter_desc.Description) << "\" luid=" << LuidText(game_luid)
           << ", d3d12FeatureLevel=" << Hex(feature_level) << " (runtime minimum " << Hex(requirements.minFeatureLevel)
           << "), vulkanDevice=\"" << properties.properties.deviceName << "\" api="
           << VersionText(impl->api_version) << " driver=" << Hex(properties.properties.driverVersion)
           << ", queueFamily=" << impl->family << ", queueIndex=" << impl->queue_index
           << ", semaphores=" << (impl->timeline ? "timeline" : "binary")
           << ", formatLists=" << (impl->api12 ? "yes" : "no") << ", videoMemory=" << impl->VideoMemory()
           << ", depth=" << Impl::DepthTimingName(impl->depth_timing)
           << (impl->debug_layer ? ", debugLayer=on" : "");
    description = stream.str();
    impl_ = std::move(impl);
    return &impl_->info;
}

bool VulkanBridge::QueriedD3D12Requirements() const {
    return queried_d3d12_requirements_;
}

bool VulkanBridge::Active() const {
    return impl_ != nullptr;
}

const void* VulkanBridge::Binding() const {
    return impl_ ? &impl_->binding : nullptr;
}

void VulkanBridge::SessionCreated() {
    if (impl_) {
        impl_->binding.next = nullptr;
        impl_->info.next = &impl_->binding;
    }
}

bool VulkanBridge::Escape() {
    if (!impl_) {
        return true;
    }
    UINT64 target = 0;
    bool lost = false;
    {
        std::scoped_lock lock(impl_->mutex);
        target = impl_->written_value;
        lost = impl_->lost;
    }
    if (!lost && WaitFence(impl_->written.Get(), target, kRetireWaitMs)) {
        return true;
    }
    // The game's queue did not get past its last release (or never will):
    // what it drew no longer matters, and Frame Generation's waits on the
    // bridge's queue must end. Deliberately so, though the game imported
    // "written" as a timeline semaphore: should its queue still run the
    // signals of those releases later, they no longer raise its value,
    // which Vulkan's rules for timeline semaphores forbid. Only after the
    // game's queue missed kRetireWaitMs; an escape from a hang, never seen
    // in a log, and the GPU bridge tests cover it on NVIDIA.
    std::scoped_lock lock(impl_->mutex);
    impl_->written->Signal(impl_->written_value);
    if (!lost) {
        impl_->Log("the game's queue did not reach its last release in time at teardown; the bridge's queue is "
                   "let through.");
    }
    return false;
}

bool VulkanBridge::Drain() {
    if (!impl_) {
        return true;
    }
    if (WaitIdle(kRetireWaitMs)) {
        return true;
    }
    {
        // The bridge's queue waits for Vulkan work that did not run in time:
        // whatever it drew no longer matters, and the queue must finish while
        // the runtime's images still exist.
        std::scoped_lock lock(impl_->mutex);
        impl_->written->Signal(impl_->written_value);
    }
    const bool idle = WaitIdle(kRetireWaitMs);
    if (!idle) {
        impl_->Log("its queue did not finish before the session ended.");
    }
    return idle;
}

void VulkanBridge::End() {
    queried_d3d12_requirements_ = false;
    if (!impl_) {
        return;
    }
    const bool idle = WaitIdle(kRetireWaitMs);
    if (!idle) {
        // The game's queue must not wait for good for copies that never run,
        // so "done" reaches every value handed out. "written" is left alone:
        // the copies still queued wait for it, and whatever they use is kept
        // for the process (the runtime's images included).
        {
            std::scoped_lock lock(impl_->mutex);
            impl_->done->Signal(impl_->done_value);
        }
        impl_->Log("its queue did not finish at teardown; its Direct3D 12 objects are kept for the process.");
    }
    std::uint64_t last_serial = 0;
    {
        std::scoped_lock lock(impl_->mutex);
        last_serial = impl_->last_serial;
    }
    const bool retired = impl_->WaitSubmissions(last_serial, kRetireWaitMs);
    if (retired) {
        std::scoped_lock lock(impl_->mutex);
        for (auto& [swapchain, chain] : impl_->swapchains) {
            impl_->DestroyVulkan(chain);
        }
        for (Impl::Swapchain& chain : impl_->retired) {
            impl_->DestroyVulkan(chain);
        }
        // Conformant OpenXR teardown (OpenXR 1.0 §9.2): before calling
        // xrDestroySession, the application must ensure no GPU work referencing
        // session swapchains remains in flight. Any unstamped pending_retire
        // private depth swapchains (destroyed mid-session without a subsequent
        // game_queue submit fence) are therefore safe to destroy here without
        // touching the externally synchronized game_queue; mid-session destroys
        // remain fenced via ReapPendingRetire().
        for (Impl::PendingRetire& pending : impl_->pending_retire) {
            impl_->DestroyVulkan(pending.chain);
        }
        impl_->pending_retire.clear();
        impl_->DestroySessionVulkan();
    } else {
        impl_->Log("the game's queue did not finish the bridge's submissions at teardown; their Vulkan objects are "
                   "kept for the process.");
    }
    if (!idle || !retired) {
        // Vulkan work that cannot be retired may still use the imported
        // images and semaphores, even after the Direct3D 12 queue is idle.
        // Keep their backing resources and shared fences alive with them.
        for (auto& [swapchain, chain] : impl_->swapchains) {
            Impl::DetachGpu(chain);
        }
        for (Impl::Swapchain& chain : impl_->retired) {
            Impl::DetachGpu(chain);
        }
        for (Impl::PendingRetire& pending : impl_->pending_retire) {
            Impl::DetachGpu(pending.chain);
        }
        impl_->queue.Detach();
        impl_->written.Detach();
        impl_->done.Detach();
        impl_->idle.Detach();
        impl_->device12.Detach();
    }
    if (impl_->loader) {
        FreeLibrary(impl_->loader);
    }
    impl_.reset();
}

bool VulkanBridge::Lost(std::string& reason) const {
    if (!impl_) {
        return false;
    }
    {
        std::scoped_lock lock(impl_->mutex);
        if (impl_->lost) {
            reason = "the game's Vulkan device was lost (" + impl_->lost_reason + ")";
            return true;
        }
    }
    const HRESULT hr = impl_->device12->GetDeviceRemovedReason();
    if (SUCCEEDED(hr)) {
        return false;
    }
    reason = "the bridge's Direct3D 12 device was removed (hr=" + Hex(static_cast<std::uint32_t>(hr)) + ")";
    return true;
}

void VulkanBridge::FrameEnded() {
    if (!impl_) {
        return;
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->NoteThread();
    impl_->ReportDebugMessages();
    // A lost device shows in its fences too (no queue is touched).
    impl_->PollFences();
    impl_->ReapPendingRetire();
    if (impl_->depth_probe) {
        const auto now = std::chrono::steady_clock::now();
        for (auto& [swapchain, chain] : impl_->swapchains) {
            // A private depth swapchain (multisampled, or its runtime images
            // no depth targets) is never handed over: its runtime images keep
            // their zero initialisation. It is never probed, but listed.
            const bool twin = chain.plan.mode == Impl::Mode::kTwinDepth;
            if (!twin && chain.plan.mode != Impl::Mode::kPrivate) continue;
            if (twin) impl_->FinishProbe(swapchain, chain);
            if (now >= chain.probe.next_describe) {
                chain.probe.next_describe = now + kProbeDescribeInterval;
                impl_->Info("depth probe: swapchain " + Hex(reinterpret_cast<std::uintptr_t>(swapchain)) + " so far (" +
                            impl_->Describe(chain) + ", probes=" + std::to_string(chain.probe.probes) + ")" +
                            (twin ? "." : ": it stays the game's own, so its runtime images are never written."));
            }
        }
    }
}

void VulkanBridge::WantDepthTimingCheck(bool want) {
    if (!impl_) {
        return;
    }
    std::scoped_lock lock(impl_->mutex);
    if (want && !impl_->check_reported && !impl_->check_always) {
        impl_->check_reported = true;
        impl_->Info("Frame Generation finds the game's depth the same all over: the bridge checks when the game "
                    "writes it (at the frame's end, or only by its next frame).");
    }
    impl_->check_wanted = want;
}

void VulkanBridge::SetKeepDepthPrivate(bool keep) {
    keep_depth_private_ = keep;
}

void VulkanBridge::SetDepthProbe(bool on) {

    if (!impl_) {
        return;
    }
    std::scoped_lock lock(impl_->mutex);
    if (on && !impl_->depth_probe) {
        impl_->Info("the depth probe is on (VECTORXR_FRAMEGEN_DEPTH_BRIDGE_PROBE=1, research): about once a second "
                    "each depth swapchain's twin is read on the game's queue at its hand-over, before the copy, and "
                    "its runtime image on the bridge's queue after it (a grid of " +
                    std::to_string(kProbePoints) + " texels a slice); nothing shown changes.");
    }
    impl_->depth_probe = on;
}

std::vector<std::int64_t> VulkanBridge::GameFormats(const std::vector<std::int64_t>& runtime_formats) const {
    std::vector<std::int64_t> formats = TranslatedFormats(runtime_formats);
    if (!impl_) {
        return formats;
    }
    formats.erase(std::remove_if(formats.begin(), formats.end(),
                                 [&](std::int64_t format) {
                                     const auto it = impl_->importable.find(format);
                                     return it == impl_->importable.end() ||
                                            !(it->second.plain || it->second.private_depth);
                                 }),
                  formats.end());
    return formats;
}

bool VulkanBridge::CheckSwapchain(const XrSwapchainCreateInfo& info, XrResult& refusal, std::string& reason) const {
    if (!impl_) {
        refusal = XR_ERROR_RUNTIME_FAILURE;
        reason = "the session is not bridged";
        return false;
    }
    Impl::Plan plan;
    if (!impl_->MakePlan(info, plan, refusal, reason)) {
        return false;
    }
    refusal = XR_SUCCESS;
    return true;
}

bool VulkanBridge::RuntimeCreateInfoForSession(const XrSwapchainCreateInfo& info, XrSwapchainCreateInfo& runtime,
                                               std::string& reason, bool* private_depth_1x1) const {
    if (private_depth_1x1) {
        *private_depth_1x1 = false;
    }
    if (!RuntimeCreateInfo(info, runtime, reason)) {
        return false;
    }
    if (!impl_) {
        return true;
    }
    Impl::Plan plan;
    XrResult refusal = XR_SUCCESS;
    std::string plan_reason;
    if (impl_->MakePlan(info, plan, refusal, plan_reason) && plan.mode == Impl::Mode::kPrivate &&
        ReadResearchSwitch("VECTORXR_FRAMEGEN_PRIVATE_DEPTH_1X1") != "off") {
        runtime.width = 1;
        runtime.height = 1;
        runtime.sampleCount = 1;
        runtime.arraySize = 1;
        runtime.mipCount = 1;
        if (private_depth_1x1) {
            *private_depth_1x1 = true;
        }
    }
    return true;
}

bool VulkanBridge::AddSwapchain(XrSwapchain swapchain, const XrSwapchainCreateInfo& info,
                                PFN_xrEnumerateSwapchainImages enumerate, std::string& reason) {
    reason.clear();
    if (!impl_) {
        reason = "the session is not bridged";
        return false;
    }
    Impl& impl = *impl_;
    Impl::Swapchain chain;
    XrResult refusal = XR_SUCCESS;
    if (!impl.MakePlan(info, chain.plan, refusal, reason)) {
        return false;
    }
    std::uint32_t count = 0;
    if (!enumerate || XR_FAILED(enumerate(swapchain, 0, &count, nullptr)) || count == 0) {
        reason = "the runtime's images could not be counted";
        return false;
    }
    std::vector<XrSwapchainImageD3D12KHR> runtime_images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    if (XR_FAILED(enumerate(swapchain, count, &count,
                            reinterpret_cast<XrSwapchainImageBaseHeader*>(runtime_images.data())))) {
        reason = "the runtime's Direct3D 12 images could not be enumerated";
        return false;
    }
    if (chain.plan.mode == Impl::Mode::kPrivate) {
        // Decided with the plan: multisampled, the switch to rule the
        // bridge's depth out (logged once a session, in the session's line),
        // or depth the game's device cannot import (reported once here).
        chain.private_reason = chain.plan.private_reason;
        bool report = false;
        if (chain.plan.import_refused) {
            std::scoped_lock lock(impl.mutex);
            report = !impl.import_private_reported;
            impl.import_private_reported = true;
        }
        if (report) {
            impl.Info("a depth swapchain stays private: " + chain.private_reason +
                      ", so the runtime gets no depth from it (reported once a session).");
        }
    } else if (chain.plan.mode == Impl::Mode::kTwinDepth) {
        for (const XrSwapchainImageD3D12KHR& image : runtime_images) {
            if (image.texture && (image.texture->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0) {
                // A runtime that made no depth target of it gets no depth from
                // the game: the depth stays the game's own.
                chain.plan.mode = Impl::Mode::kPrivate;
                chain.private_reason = "the runtime's depth images are not depth targets";
                impl.Info("a depth swapchain stays private: " + chain.private_reason + ".");
                break;
            }
        }
    }
    chain.hand_back = chain.plan.mode == Impl::Mode::kTwinDepth;
    chain.late.engaged = chain.plan.mode == Impl::Mode::kTwinDepth && impl.depth_timing == Impl::DepthTiming::kLate;
    const Impl::Plan& plan = chain.plan;

    // Everything made here is the swapchain's alone until it is added, and
    // nothing of it was submitted: a failure lets it all go.
    const auto fail = [&](std::uint32_t index, const std::string& why) {
        impl.DestroyVulkan(chain);
        reason = "image " + std::to_string(index) + ": " + why;
        return false;
    };
    VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool_info.queueFamilyIndex = impl.family;
    const VkResult pool_result = impl.vk.vkCreateCommandPool(impl.device, &pool_info, nullptr, &chain.pool);
    if (pool_result != VK_SUCCESS) {
        chain.pool = VK_NULL_HANDLE;
        reason = VkFailure("Creating the bridge's command pool", pool_result);
        return false;
    }
    if (plan.mode != Impl::Mode::kPrivate && impl.timestamp_frequency) {
        // Timestamps for each recording of each image's copy, read back
        // once the copy is done.
        const UINT queries = count * static_cast<UINT>(kCopyRecordings) * impl.CopyStride();
        D3D12_QUERY_HEAP_DESC heap_desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, queries, 0};
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = queries * sizeof(UINT64);
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* mapped = nullptr;
        if (FAILED(impl.device12->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&chain.timestamps))) ||
            FAILED(impl.device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                          D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                          IID_PPV_ARGS(&chain.stamps))) ||
            FAILED(chain.stamps->Map(0, nullptr, &mapped))) {
            // The copies go untimed.
            chain.timestamps.Reset();
            chain.stamps.Reset();
        } else {
            chain.stamp_data = static_cast<const UINT64*>(mapped);
        }
    }
    chain.images.resize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        Impl::Image& image = chain.images[i];
        image.runtime = runtime_images[i].texture;
        std::string why;
        if (plan.mode != Impl::Mode::kPrivate &&
            (!impl.CheckRuntime(plan, image, why) || !impl.MakeTwin(chain, image, why))) {
            return fail(i, why);
        }
        if ((plan.mode == Impl::Mode::kResolve || plan.mode == Impl::Mode::kPrivate) &&
            !impl.MakePrivate(plan, image, why)) {
            return fail(i, why);
        }
        if (!impl.RecordHandOvers(chain, image, why)) {
            return fail(i, why);
        }
        if (plan.mode != Impl::Mode::kPrivate) {
            image.copies.emplace_back();
            std::scoped_lock lock(impl.mutex);
            if (!impl.RecordCopy(chain, image, image.copies.back(),
                                 static_cast<UINT>(i * kCopyRecordings) * impl.CopyStride(), why)) {
                return fail(i, why);
            }
        }
    }
    std::scoped_lock lock(impl.mutex);
    impl.swapchains[swapchain] = std::move(chain);
    ++impl.swapchains_added;
    return true;
}

bool VulkanBridge::Bridged(XrSwapchain swapchain) const {
    if (!impl_) {
        return false;
    }
    std::scoped_lock lock(impl_->mutex);
    return impl_->Find(swapchain) != nullptr;
}

bool VulkanBridge::Unmirrored(XrSwapchain swapchain) const {
    if (!impl_) {
        return false;
    }
    std::scoped_lock lock(impl_->mutex);
    const Impl::Swapchain* chain = impl_->Find(swapchain);
    return chain && chain->plan.mode == Impl::Mode::kPrivate;
}

bool VulkanBridge::HasUnmirrored() const {
    if (!impl_) {
        return false;
    }
    std::scoped_lock lock(impl_->mutex);
    return std::any_of(impl_->swapchains.begin(), impl_->swapchains.end(),
                       [](const auto& entry) { return entry.second.plan.mode == Impl::Mode::kPrivate; });
}

std::vector<std::uint64_t> VulkanBridge::Images(XrSwapchain swapchain) const {
    std::vector<std::uint64_t> images;
    if (!impl_) {
        return images;
    }
    std::scoped_lock lock(impl_->mutex);
    if (const Impl::Swapchain* chain = impl_->Find(swapchain)) {
        for (const Impl::Image& image : chain->images) {
            images.push_back(reinterpret_cast<std::uint64_t>(image.private_image ? image.private_image
                                                                                 : image.twin_image));
        }
    }
    return images;
}

std::vector<void*> VulkanBridge::SharedImages(XrSwapchain swapchain) const {
    std::vector<void*> images;
    if (!impl_) {
        return images;
    }
    std::scoped_lock lock(impl_->mutex);
    if (const Impl::Swapchain* chain = impl_->Find(swapchain)) {
        for (const Impl::Image& image : chain->images) {
            images.push_back(image.twin.Get());
        }
    }
    return images;
}

XrResult VulkanBridge::EnumerateImages(XrSwapchain swapchain, std::uint32_t capacity, std::uint32_t* count,
                                       XrSwapchainImageBaseHeader* images) const {
    const std::vector<std::uint64_t> handles = Images(swapchain);
    if (handles.empty()) {
        return XR_ERROR_HANDLE_INVALID;
    }
    if (!count) {
        return XR_ERROR_VALIDATION_FAILURE;
    }
    *count = static_cast<std::uint32_t>(handles.size());
    if (capacity == 0) {
        return XR_SUCCESS;
    }
    if (capacity < handles.size()) {
        return XR_ERROR_SIZE_INSUFFICIENT;
    }
    if (!images || images->type != XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR) {
        return XR_ERROR_VALIDATION_FAILURE;
    }
    auto* vulkan_images = reinterpret_cast<XrSwapchainImageVulkanKHR*>(images);
    for (std::size_t i = 0; i < handles.size(); ++i) {
        vulkan_images[i].image = reinterpret_cast<VkImage>(handles[i]);
    }
    return XR_SUCCESS;
}

void VulkanBridge::Acquired(XrSwapchain swapchain, std::uint32_t index) {
    if (!impl_) {
        return;
    }
    Impl& impl = *impl_;
    std::scoped_lock lock(impl.mutex);
    impl.ReapPendingRetire();
    Impl::Swapchain* chain = impl.Find(swapchain);
    if (!chain) {
        return;
    }
    chain->acquired.push_back(index);
    chain->game_acquires = true;
    if (index >= chain->images.size()) {
        return;
    }
    impl.NoteThread();
    if (impl.lost) {
        return;
    }
    if (chain->plan.mode == Impl::Mode::kTwinDepth) {
        // What the game left in the image handed over last, after its frame's
        // end (LateDepth), before anything of this acquire.
        impl.LateAtAcquire(swapchain, *chain);
    }
    Impl::Image& image = chain->images[index];
    const Impl::Mode mode = chain->plan.mode;
    if (mode == Impl::Mode::kPrivate) {
        // Private images stay the game's: only their first use needs a layout.
        // Rendering into the image happens after Acquire returns, and ordinary
        // releases submit nothing on game_queue, so mark it unfenced.
        chain->private_unfenced = true;
        if (image.state != Impl::State::kUndefined) {
            return;
        }
        std::uint64_t serial = 0;
        if (impl.Submit(image.first_acquire, 0, 0, serial) == VK_SUCCESS) {
            image.state = Impl::State::kGame;
            chain->last_serial = serial;
        } else {
            ++chain->failed_submits;
        }
        return;
    }
    if (image.handed_back) {
        // Its release already gave it back, behind the copy.
        image.handed_back = false;
        return;
    }
    // Until the bridge's queue is done reading the image's last release, the
    // game must not write it again. The value's signal is already submitted
    // (at that release), so the wait always ends.
    const UINT64 wait = image.done && impl.done->GetCompletedValue() < image.done ? image.done : 0;
    // An image the game had last, without a release submitted (or never had),
    // starts over from UNDEFINED; one Direct3D 12 had comes back from it.
    const VkCommandBuffer commands = image.state == Impl::State::kExternal ? image.acquire : image.first_acquire;
    if (!commands && !wait) {
        image.state = Impl::State::kGame;
        return;
    }
    std::uint64_t serial = 0;
    if (impl.Submit(commands, wait, 0, serial) != VK_SUCCESS) {
        // The image stays where it was: its release submits nothing and copies nothing.
        ++chain->failed_submits;
        return;
    }
    image.state = Impl::State::kGame;
    chain->last_serial = serial;
    if (wait) {
        ++chain->done_waits;
        ++impl.done_waits;
    }
}

bool VulkanBridge::Released(XrSwapchain swapchain, bool teardown) {
    if (!impl_) {
        return true;
    }
    Impl& impl = *impl_;
    std::scoped_lock lock(impl.mutex);
    impl.ReapPendingRetire();
    Impl::Swapchain* chain = impl.Find(swapchain);
    if (!chain) {
        return true;
    }
    ++impl.releases;
    if (chain->acquired.empty()) {
        ++chain->unmatched_releases;
        ++impl.unmatched_releases;
        return false;
    }
    const std::uint32_t index = chain->acquired.front();
    chain->acquired.pop_front();
    if (index >= chain->images.size()) {
        return true;
    }
    if (chain->plan.mode == Impl::Mode::kPrivate) {
        if (teardown && !impl.lost) {
            // A private image has no release barrier or copy, but the game's
            // rendering came after its acquire. Cover it with a fenced empty
            // submission before End lets the image go, as a twin's release
            // barrier does. Ordinary releases still submit nothing.
            std::uint64_t serial = 0;
            if (impl.Submit(VK_NULL_HANDLE, 0, 0, serial) != VK_SUCCESS) {
                if (!impl.lost) impl.required_teardown_serial = impl.submit_serial + 1;
                ++chain->failed_submits;
                return false;
            }
            chain->last_serial = serial;
            chain->private_unfenced = false;
        } else {
            chain->private_unfenced = true;
        }
        return true;
    }
    impl.NoteThread();
    // The hand-over's whole CPU time, its submissions, copy and hand-back.
    struct Timed {
        Impl& impl;
        std::chrono::steady_clock::time_point start;
        ~Timed() {
            AddSample(impl.handover_us, impl.next_handover_sample, impl.handover_us_window_max,
                      std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
        }
    } timed{impl, std::chrono::steady_clock::now()};
    Impl::Image& image = chain->images[index];
    if (impl.lost || image.state != Impl::State::kGame) {
        // The game's device is lost, or the acquire's submission was refused:
        // the image was never the game's to hand over.
        return false;
    }
    // Research (VECTORXR_FRAMEGEN_DEPTH_BRIDGE_PROBE=1): about once a second,
    // a grid of a depth twin as the game left it, read just before its release.
    VkCommandBuffer probe = VK_NULL_HANDLE;
    if (impl.depth_probe && chain->plan.mode == Impl::Mode::kTwinDepth) {
        impl.FinishProbe(swapchain, *chain);
        probe = impl.ProbeCommands(*chain, image);
    }
    // When the game's depth is in its image (LateDepth): about once a second,
    // a grid of the twin as the copy reads it, read just before its release
    // (the same image is read again at the swapchain's next acquire).
    const bool depth = chain->plan.mode == Impl::Mode::kTwinDepth && !teardown;
    VkCommandBuffer check = VK_NULL_HANDLE;
    if (depth) {
        Impl::LateDepth& late = chain->late;
        impl.FinishLateCheck(swapchain, *chain);
        const auto now = std::chrono::steady_clock::now();
        // Only while depth looks empty to Frame Generation, or is taken late:
        // a game whose depth arrives in time submits exactly as before.
        const bool wanted = impl.check_wanted || impl.check_always || late.engaged;
        if (wanted && late.step == Impl::LateDepth::Step::kIdle && now >= late.next && impl.MakeLateCheck(*chain)) {
            check = impl.LateRead(*chain, image, index, 0);
            if (check) late.next = now + impl.late_check_interval;
        }
    }
    // Fast path when late depth is active and no probe/check needs to read the
    // twin on game_queue: `copy->late` copies from `chain->late.resource` (written
    // on the bridge's own D3D12 queue during LateAtAcquire) directly into
    // `image.runtime`, never touching `image.twin`. Skip the Vulkan QFOT release,
    // cross-API `written` wait, and QFOT hand-back acquire entirely (4 vkQueueSubmit
    // calls + 4 cross-API semaphore syncs saved per stereo frame).
    if (depth && chain->late.engaged && chain->late.fresh && chain->late.resource && !probe && !check) {
        Impl::Copy* copy = impl.ReadyCopy(*chain, image, index);
        if (!copy) {
            ++chain->skipped_copies;
            ++impl.skipped_copies;
            if (ReportNow(impl.skipped_copies, impl.next_skip_report)) {
                impl.Log("its queue is stalled; releases not copied into the runtime's images so far: " +
                         std::to_string(impl.skipped_copies) + ".");
            }
            return false;
        }
        std::string why;
        if (copy->late || impl.RecordCopyList(*chain, image, *copy, chain->late.resource.Get(), copy->late, why)) {
            Impl::LateDepth& taken = chain->late;
            taken.fresh = false;
            taken.handed = index;
            ++taken.used;
            ++impl.late_copies;
            impl.QueueCopy(*chain, image, *copy, 0, true);
            // The twin never left the game's queue; mark handed_back so the next
            // Acquired() does not issue an unnecessary first_acquire barrier.
            image.handed_back = true;
            return true;
        }
    }
    // The game's rendering into the image is handed to the bridge's queue...
    const UINT64 written = impl.written_value + 1;
    std::uint64_t serial = 0;
    VkCommandBuffer handed[3]{};
    std::size_t handed_count = 0;
    if (probe) handed[handed_count++] = probe;
    if (check) handed[handed_count++] = check;
    handed[handed_count++] = image.release;
    if (impl.Submit(std::span<const VkCommandBuffer>(handed, handed_count), 0, written, serial) != VK_SUCCESS) {
        // Nothing was handed over: no copy, and the image stays the game's.
        // At teardown its preceding rendering still needs a later marker;
        // the acquire's old fence cannot safely retire this image.
        if (teardown && !impl.lost) impl.required_teardown_serial = impl.submit_serial + 1;
        ++chain->failed_submits;
        return false;
    }
    impl.written_value = written;
    image.state = Impl::State::kExternal;
    chain->last_serial = serial;
    if (check) {
        chain->late.step = Impl::LateDepth::Step::kHandedOver;
        chain->late.image = index;
    }
    Impl::Copy* copy = impl.ReadyCopy(*chain, image, index);
    if (!copy) {
        if (probe) {
            // The runtime's image as it stays (logged as no copy).
            impl.QueueRuntimeProbe(*chain, image, index, serial, false);
        }
        // Every recording of the copy is still queued: the bridge's queue is
        // stalled. The runtime's image keeps what it had.
        ++chain->skipped_copies;
        ++impl.skipped_copies;
        if (ReportNow(impl.skipped_copies, impl.next_skip_report)) {
            impl.Log("its queue is stalled; releases not copied into the runtime's images so far: " +
                     std::to_string(impl.skipped_copies) + ".");
        }
        return false;
    }
    // ...which copies it into the runtime's image, ahead of anything else
    // queued on it for the release (Frame Generation's capture): while the
    // game's depth is taken after its frame's end, the copy the last acquire
    // made instead of the twin.
    bool late = false;
    if (depth) {
        Impl::LateDepth& taken = chain->late;
        late = taken.engaged && taken.fresh && taken.resource;
        std::string why;
        if (late && !copy->late && !impl.RecordCopyList(*chain, image, *copy, taken.resource.Get(), copy->late, why)) {
            late = false;
        }
        taken.fresh = false;
        taken.handed = index;
        if (late) {
            ++taken.used;
            ++impl.late_copies;
        }
    }
    const bool trace = impl.queue_trace && impl.queue_trace->Enabled();
    const auto queued = trace ? FrameGenTrace::Ns(std::chrono::steady_clock::now()) : 0;
    const UINT64 done = impl.QueueCopy(*chain, image, *copy, written, late);
    if (trace) {
        impl.queue_trace->Record("q.bridge", done, reinterpret_cast<std::uint64_t>(swapchain), index, written, queued,
                                 impl.written->GetCompletedValue(), impl.done->GetCompletedValue());
    }
    if (probe) {
        // ...and the runtime's image just after the copy.
        impl.QueueRuntimeProbe(*chain, image, index, serial, true);
    }
    if (chain->hand_back && image.acquire && !teardown) {
        // Back to the game's queue now, waiting for the copy (its signal is
        // queued above, so the wait always ends): whatever the game submits
        // next, the next frame's rendering included, comes after it.
        std::uint64_t back = 0;
        if (chain->motion) {
            impl.motion_submitted_at = std::chrono::steady_clock::now();
        }
        if (impl.Submit(image.acquire, done, 0, back) == VK_SUCCESS) {
            image.state = Impl::State::kGame;
            image.handed_back = true;
            chain->last_serial = back;
            ++chain->hand_backs;
            ++impl.hand_backs;
        } else {
            // It stays with the bridge: the next acquire gives it back.
            ++chain->failed_submits;
        }
    }
    return true;
}

bool VulkanBridge::MarkMotion(XrSwapchain swapchain) {
    if (!impl_) {
        return false;
    }
    Impl& impl = *impl_;
    std::scoped_lock lock(impl.mutex);
    Impl::Swapchain* chain = impl.Find(swapchain);
    if (!chain || chain->plan.mode != Impl::Mode::kTwin) {
        return false;
    }
    if (!chain->motion) {
        chain->motion = true;
        chain->hand_back = true;
        impl.Info("a swapchain holds the game's motion vectors: each release gives its image back to the game's queue "
                  "behind the copy (" +
                  impl.Describe(*chain) + ").");
    }
    return true;
}

bool VulkanBridge::UnmarkMotion(XrSwapchain swapchain) {
    if (!impl_) {
        return false;
    }
    Impl& impl = *impl_;
    std::scoped_lock lock(impl.mutex);
    Impl::Swapchain* chain = impl.Find(swapchain);
    if (!chain || !chain->motion) {
        return false;
    }
    chain->motion = false;
    chain->hand_back = chain->plan.mode == Impl::Mode::kTwinDepth;
    impl.Info("a swapchain's motion vectors are read no more: its releases give its images back at their next "
              "acquires again (" +
              impl.Describe(*chain) + ").");
    return true;
}

std::vector<bool> VulkanBridge::EndFrameMotion(const std::vector<std::pair<XrSwapchain, std::uint32_t>>& images) {
    std::vector<bool> copied(images.size(), false);
    if (!impl_ || images.empty()) {
        return copied;
    }
    Impl& impl = *impl_;
    std::scoped_lock lock(impl.mutex);
    if (impl.lost) {
        return copied;
    }
    impl.NoteThread();
    // The images to hand over: those of marked swapchains the game never
    // acquired (one it acquires is handed over at its releases), each once
    // (two views' slices of one image share it). By who has each:
    //   the game (as the bridge last gave it to it): handed over and copied;
    //   no one yet (the bridge never gave it to the game, which may never
    //     have rendered into it either: its layout is undefined): not copied,
    //     it starts over from UNDEFINED in the attachment layout, as at a
    //     first acquire, and is handed over from the next frame's end on;
    //   Direct3D 12 (a giving back refused at an earlier frame's end): given
    //     back, named or not (the game renders into it all the same).
    enum class Step { kHandOver, kStart, kGiveBack };
    struct Handed {
        Impl::Swapchain* chain{nullptr};
        Impl::Image* image{nullptr};
        std::uint32_t index{0};
        Step step{Step::kHandOver};
        std::vector<std::size_t> places; // in `images`
    };
    const auto step = [](const Impl::Image& image) {
        return image.state == Impl::State::kGame       ? Step::kHandOver
               : image.state == Impl::State::kExternal ? Step::kGiveBack
                                                       : Step::kStart;
    };
    std::vector<Handed> handed;
    std::vector<Impl::Swapchain*> chains;
    for (std::size_t i = 0; i < images.size(); ++i) {
        Impl::Swapchain* chain = impl.Find(images[i].first);
        if (!chain || !chain->motion || chain->game_acquires || images[i].second >= chain->images.size()) {
            continue;
        }
        Impl::Image& image = chain->images[images[i].second];
        const auto same = std::find_if(handed.begin(), handed.end(), [&](const Handed& h) { return h.image == &image; });
        if (same != handed.end()) {
            same->places.push_back(i);
            continue;
        }
        handed.push_back({chain, &image, images[i].second, step(image), {i}});
        if (std::find(chains.begin(), chains.end(), chain) == chains.end()) {
            chains.push_back(chain);
        }
    }
    for (Impl::Swapchain* chain : chains) {
        for (std::uint32_t k = 0; k < chain->images.size(); ++k) {
            Impl::Image& image = chain->images[k];
            if (image.state == Impl::State::kExternal &&
                std::none_of(handed.begin(), handed.end(), [&](const Handed& h) { return h.image == &image; })) {
                handed.push_back({chain, &image, k, Step::kGiveBack, {}});
            }
        }
    }
    if (handed.empty()) {
        return copied;
    }
    impl.motion_submitted_at = std::chrono::steady_clock::now();
    // The game's rendering into those it has so far is handed to the
    // bridge's queue (their release barriers take them from the attachment
    // layout, the layout OpenXR hands images out in)...
    std::vector<VkCommandBuffer> releases;
    for (const Handed& h : handed) {
        if (h.step == Step::kHandOver) releases.push_back(h.image->release);
    }
    const UINT64 written = impl.written_value + 1;
    if (!releases.empty()) {
        std::uint64_t serial = 0;
        if (impl.Submit(releases, 0, written, serial) != VK_SUCCESS) {
            for (const Handed& h : handed) ++h.chain->failed_submits;
            return copied;
        }
        impl.written_value = written;
        for (const Handed& h : handed) {
            if (h.step != Step::kHandOver) continue;
            h.image->state = Impl::State::kExternal;
            h.chain->last_serial = serial;
        }
    }
    // ...which copies each into its runtime image (one whose recordings are
    // all still queued is not waited for, the game's xrEndFrame never held
    // for it: it keeps what it had, not copied). The runtime's images, never
    // acquired from the runtime, are taken to be render targets at their
    // first copy, as Frame Generation takes a game's never-acquired motion
    // vector images (VECTORXR_FRAMEGEN_ENGINE_MV_STATE's default); the
    // copies leave them so, and nothing else uses them (the runtime never
    // gets the swapchain in a frame)...
    UINT64 wait = 0;
    std::vector<VkCommandBuffer> backs;
    for (const Handed& h : handed) {
        if (h.step == Step::kHandOver) {
            if (Impl::Copy* copy = impl.ReadyCopy(*h.chain, *h.image, h.index, false)) {
                if (h.chain->end_frame_copies == 0) {
                    impl.Info("a swapchain of the game's motion vectors it never acquires is copied at its frame's "
                              "end; its runtime images, never acquired, are taken to be render targets (" +
                              impl.Describe(*h.chain) + ").");
                }
                impl.QueueCopy(*h.chain, *h.image, *copy, written);
                ++h.chain->end_frame_copies;
                ++impl.end_frame_copies;
                for (const std::size_t place : h.places) copied[place] = true;
            } else {
                ++h.chain->skipped_copies;
                ++impl.skipped_copies;
            }
        }
        if (h.step == Step::kStart) {
            backs.push_back(h.image->first_acquire);
        } else {
            wait = std::max(wait, h.image->done);
            backs.push_back(h.image->acquire);
        }
    }
    // ...and they all go back to the game's queue behind the copies (their
    // signals are queued above, so the wait always ends): its next rendering
    // into them comes after.
    std::uint64_t back = 0;
    if (impl.Submit(backs, wait, 0, back) != VK_SUCCESS) {
        // Those handed over stay with the bridge until a later frame's end
        // gives them back; the others stay as they were.
        for (const Handed& h : handed) ++h.chain->failed_submits;
        return copied;
    }
    for (const Handed& h : handed) {
        h.image->state = Impl::State::kGame;
        h.chain->last_serial = back;
        if (h.step != Step::kStart) {
            ++h.chain->hand_backs;
            ++impl.hand_backs;
        }
    }
    return copied;
}

bool VulkanBridge::RemoveSwapchain(XrSwapchain swapchain) {
    if (!impl_) {
        return true;
    }
    UINT64 last_done = 0;
    UINT64 probe_idle = 0;
    std::uint64_t last_serial = 0;
    {
        std::scoped_lock lock(impl_->mutex);
        impl_->ReapPendingRetire();
        const auto it = impl_->swapchains.find(swapchain);
        if (it == impl_->swapchains.end()) {
            return true;
        }
        Impl::Swapchain& chain = it->second;
        if (chain.plan.mode == Impl::Mode::kPrivate && chain.private_unfenced && !impl_->lost) {
            // Ordinary releases of a private depth swapchain submit nothing on
            // game_queue, so chain.last_serial does not cover rendering after
            // its first acquire, and RemoveSwapchain must never touch game_queue
            // outside Acquire/Release. Defer destroying its private Vulkan
            // objects until a subsequent game_queue submission's fence completes
            // (or End() retires them). The runtime's D3D12 swapchain is never
            // touched by a private swapchain, so returning true lets the runtime
            // release its handle immediately without error.
            if (impl_->depth_probe) {
                impl_->Info("depth probe: swapchain " + Hex(reinterpret_cast<std::uintptr_t>(swapchain)) +
                            " destroyed (" + impl_->Describe(chain) + ", probes=" +
                            std::to_string(chain.probe.probes) + ").");
            }
            impl_->pending_retire.push_back({std::move(chain), 0, false});
            impl_->swapchains.erase(it);
            return true;
        }
        last_done = chain.last_done;
        last_serial = chain.last_serial;
        // The depth probe's read of the runtime's image runs on the bridge's
        // queue after the copy's "done" signal (or without a copy, the queue
        // stalled): its readback, list and allocator go with the swapchain.
        probe_idle = chain.probe.idle;
    }
    const bool copied = WaitFence(impl_->done.Get(), last_done, kRetireWaitMs);
    const bool probed = copied && WaitFence(impl_->idle.Get(), probe_idle, kRetireWaitMs);
    const bool submitted = probed && impl_->WaitSubmissions(last_serial, kRetireWaitMs);
    std::scoped_lock lock(impl_->mutex);
    const auto it = impl_->swapchains.find(swapchain);
    if (it == impl_->swapchains.end()) {
        return true;
    }
    if (submitted) {
        Impl::Swapchain& chain = it->second;
        // The last images may never be acquired again. This existing
        // retire fence also covers their final timestamp resolves.
        if (impl_->queue_trace && !impl_->lost && impl_->done) {
            const auto completed = impl_->done->GetCompletedValue();
            if (completed != UINT64_MAX) {
                for (Impl::Image& image : chain.images) {
                    impl_->ReadCopyTimes(chain, image, completed);
                }
            }
        }
        if (chain.probe.pending) {
            // Both of its reads are done: the last probe is logged.
            impl_->FinishProbe(swapchain, chain);
        }
        if (impl_->depth_probe && (chain.plan.mode == Impl::Mode::kTwinDepth || chain.plan.mode == Impl::Mode::kPrivate)) {
            impl_->Info("depth probe: swapchain " + Hex(reinterpret_cast<std::uintptr_t>(swapchain)) + " destroyed (" +
                        impl_->Describe(chain) + ", probes=" + std::to_string(chain.probe.probes) + ").");
        }
        impl_->DestroyVulkan(chain);
        impl_->swapchains.erase(it);
        return true;
    }
    impl_->Log(!copied   ? "copies into a destroyed swapchain did not finish; it is kept until the session ends."
               : !probed ? "the depth probe's read of a destroyed swapchain's runtime image did not finish; it is kept "
                           "until the session ends."
                         : "the game's queue did not finish the bridge's submissions for a destroyed swapchain; it is "
                           "kept until the session ends.");
    impl_->retired.push_back(std::move(it->second));
    impl_->swapchains.erase(it);
    return false;
}

bool VulkanBridge::WaitIdle(std::uint32_t timeout_ms) {
    if (!impl_) {
        return true;
    }
    UINT64 value = 0;
    {
        std::scoped_lock lock(impl_->mutex);
        value = impl_->MarkIdle();
    }
    return WaitFence(impl_->idle.Get(), value, timeout_ms);
}

std::string VulkanBridge::Describe(XrSwapchain swapchain) const {
    if (!impl_) {
        return "not bridged";
    }
    std::scoped_lock lock(impl_->mutex);
    const Impl::Swapchain* chain = impl_->Find(swapchain);
    return chain ? impl_->Describe(*chain) : "not bridged";
}

std::string VulkanBridge::Summary() const {
    if (!impl_) {
        return "inactive";
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->ReadAllCopyTimes();
    std::uint64_t twin_bytes = 0;
    std::uint64_t checks[3]{};
    for (const auto& [swapchain, chain] : impl_->swapchains) {
        twin_bytes += chain.twin_bytes + chain.late.bytes;
        checks[0] += chain.late.at_end_checks;
        checks[1] += chain.late.late_only_checks;
        checks[2] += chain.late.neither_checks;
    }
    const auto whole = [](double value) { return static_cast<std::uint64_t>(value + 0.5); };
    std::ostringstream stream;
    stream << "swapchains=" << impl_->swapchains_added << " (" << impl_->swapchains.size() << " live, "
           << impl_->retired.size() << " kept), liveTwinMiB=" << MiB(twin_bytes)
           << ", releases=" << impl_->releases << ", copies=" << impl_->copies
           << ", skippedCopies=" << impl_->skipped_copies << ", copyRecordings=" << impl_->recordings
           << ", doneWaits=" << impl_->done_waits << ", handBacks=" << impl_->hand_backs
           << ", unmatchedReleases=" << impl_->unmatched_releases << ", endFrameCopies=" << impl_->end_frame_copies
           << ", submits=" << impl_->submits << ", failedSubmits=" << impl_->failed_submits
           << ", submitUs p50/max=" << whole(Percentile(impl_->submit_us, 0.5)) << "/"
           << whole(std::exchange(impl_->submit_us_window_max, 0.0))
           << ", handoverUs p50/max=" << whole(Percentile(impl_->handover_us, 0.5)) << "/"
           << whole(std::exchange(impl_->handover_us_window_max, 0.0))
           << ", depth=" << Impl::DepthTimingName(impl_->depth_timing)

           << ", depthChecks=" << checks[0] << "/" << checks[1] << "/" << checks[2]
           << ", lateDepthCopies=" << impl_->late_copies << ", lateDepthSkips=" << impl_->late_skips

           << ", liveFences=" << impl_->fence_count
           << ", fenceGrowth=" << impl_->fence_growth << ", unfencedSubmits=" << impl_->unfenced_submits
           << ", semaphores=" << (impl_->timeline ? "timeline" : "binary")
           << ", copyGpuUs p50/p99=" << whole(Percentile(impl_->copy_gpu_us, 0.5)) << "/"
           << whole(Percentile(impl_->copy_gpu_us, 0.99))
           << ", copyGpuUsMax=" << whole(std::exchange(impl_->copy_gpu_us_window_max, 0.0))
           << ", writtenValue=" << impl_->written_value
           << ", doneValue=" << impl_->done_value
           << ", doneCompleted=" << (impl_->done ? impl_->done->GetCompletedValue() : 0)
           << ", secondThread=" << (impl_->reported_second_thread ? "yes" : "no")
           << ", lost=" << (impl_->lost ? "yes" : "no") << ", videoMemory=" << impl_->VideoMemory();
    return stream.str();
}

} // namespace depthxr
