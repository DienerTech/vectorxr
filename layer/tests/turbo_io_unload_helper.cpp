#include "depthxr/openxr_layer.h"

#include <chrono>
#include <Windows.h>

namespace depthxr {
class TurboFrameTestPeer {
  public:
    static bool StartStuckTaskAndDetach(HANDLE entered_event, HANDLE release_event, HANDLE completed_event) {
        auto& layer = OpenXrLayer::Instance();
        layer.EnqueueTurboIo([entered_event, release_event, completed_event] {
            if (entered_event) {
                SetEvent(entered_event);
            }
            if (release_event) {
                WaitForSingleObject(release_event, 5000);
            }
            if (completed_event) {
                SetEvent(completed_event);
            }
        });
        if (!entered_event || WaitForSingleObject(entered_event, 3000) != WAIT_OBJECT_0) {
            return false;
        }
        layer.StopTurboIoWorker(std::chrono::milliseconds(50));
        return true;
    }
};
} // namespace depthxr

extern "C" __declspec(dllexport) int __stdcall StartBlockedTurboIoAndDetach(
    HANDLE entered_event,
    HANDLE release_event,
    HANDLE completed_event) {
    return depthxr::TurboFrameTestPeer::StartStuckTaskAndDetach(entered_event, release_event, completed_event) ? 1 : 0;
}
