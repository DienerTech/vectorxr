#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <Windows.h>

namespace {

void Expect(bool cond, const char* msg) {
    if (!cond) {
        throw std::runtime_error(msg);
    }
}

using StartFn = int(__stdcall*)(HANDLE, HANDLE, HANDLE);

} // namespace

// Audit F1: Disposable host verifying that a detached Turbo I/O worker keeps
// its owning DLL mapped across the host's final FreeLibrary, resumes cleanly
// when blocked I/O returns, and unloads the DLL via FreeLibraryAndExitThread.
int main() {
    try {
        wchar_t exe_path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
        Expect(len > 0 && len < MAX_PATH, "GetModuleFileNameW failed");
        const std::filesystem::path exe_dir = std::filesystem::path(exe_path).parent_path();

        // AGENTS.md: redirect LOCALAPPDATA beside the test executable.
        const std::filesystem::path local_dir = exe_dir / "turbo_io_unload_test_localappdata";
        std::error_code ec;
        std::filesystem::create_directories(local_dir, ec);
        SetEnvironmentVariableW(L"LOCALAPPDATA", local_dir.c_str());

        const std::filesystem::path dll_path = exe_dir / "depthxr_turbo_io_unload_helper.dll";
        HMODULE helper = LoadLibraryW(dll_path.c_str());
        Expect(helper != nullptr, "F1: LoadLibraryW failed for depthxr_turbo_io_unload_helper.dll");

        auto start_fn = reinterpret_cast<StartFn>(GetProcAddress(helper, "StartBlockedTurboIoAndDetach"));
        Expect(start_fn != nullptr, "F1: GetProcAddress(StartBlockedTurboIoAndDetach) failed");

        HANDLE entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE completed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        Expect(entered && release && completed, "F1: CreateEventW failed");

        Expect(start_fn(entered, release, completed) == 1,
               "F1: StartBlockedTurboIoAndDetach must start blocked worker and detach boundedly");

        // Drop the host's only reference to the DLL (simulating OpenXR loader
        // unloading the layer DLL immediately after xrDestroyInstance returns).
        Expect(FreeLibrary(helper) != FALSE, "F1: FreeLibrary(helper) failed");

        // The detached worker MUST still hold a module reference keeping the DLL mapped.
        Expect(GetModuleHandleW(dll_path.c_str()) != nullptr,
               "F1: helper DLL unloaded prematurely while detached Turbo I/O worker is still blocked");

        // Unblock the detached worker: it must run its remaining code and C++
        // destructors cleanly, then unload the DLL via FreeLibraryAndExitThread.
        Expect(SetEvent(release) != FALSE, "F1: SetEvent(release) failed");
        Expect(WaitForSingleObject(completed, 5000) == WAIT_OBJECT_0,
               "F1: detached Turbo I/O worker did not complete after unblock");

        bool unloaded = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            if (GetModuleHandleW(dll_path.c_str()) == nullptr) {
                unloaded = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CloseHandle(entered);
        CloseHandle(release);
        CloseHandle(completed);
        std::filesystem::remove_all(local_dir, ec);

        Expect(unloaded, "F1: helper DLL remained loaded after detached Turbo I/O worker exited (module reference leak)");
        std::cout << "F1 detached Turbo I/O worker DLL lifetime & FreeLibraryAndExitThread unload test passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << "\n";
        return 1;
    }
}
