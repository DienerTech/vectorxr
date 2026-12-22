#include "depthxr/turbo_recovery.h"
#include "depthxr/atomic_file.h"
#include "depthxr/runtime_relay.h"
#include <chrono>
#include <fstream>
#include <sstream>
#include <string_view>
#include <thread>
#include <atomic>
#include <algorithm>
#if defined(_WIN32)
#include <windows.h>
#endif
namespace depthxr {
namespace {
std::optional<std::size_t> ValueStart(std::string_view content, std::string_view key) {
    const std::string token = "\"" + std::string(key) + "\"";
    std::size_t position = content.find(token);
    if (position == std::string_view::npos) return std::nullopt;
    position = content.find(':', position + token.size());
    if (position == std::string_view::npos) return std::nullopt;
    ++position;
    while (position < content.size() && (content[position] == ' ' || content[position] == '\t' || content[position] == '\r' || content[position] == '\n')) ++position;
    return position;
}

std::optional<std::uint64_t> ReadUnsigned(std::string_view content, std::string_view key) {
    const auto start = ValueStart(content, key);
    if (!start || *start >= content.size() || content[*start] < '0' || content[*start] > '9') return std::nullopt;
    std::uint64_t value = 0;
    std::size_t position = *start;
    while (position < content.size() && content[position] >= '0' && content[position] <= '9') {
        const std::uint64_t digit = static_cast<std::uint64_t>(content[position] - '0');
        if (value > (UINT64_MAX - digit) / 10) return std::nullopt;
        value = value * 10 + digit;
        ++position;
    }
    return value;
}

std::optional<bool> ReadBool(std::string_view content, std::string_view key) {
    const auto start = ValueStart(content, key);
    if (!start) return std::nullopt;
    if (content.substr(*start, 4) == "true") return true;
    if (content.substr(*start, 5) == "false") return false;
    return std::nullopt;
}

std::optional<std::string> ReadString(std::string_view content, std::string_view key) {
    const auto start = ValueStart(content, key);
    if (!start || *start >= content.size() || content[*start] != '"') return std::nullopt;
    std::string result;
    for (std::size_t position = *start + 1; position < content.size(); ++position) {
        const char character = content[position];
        if (character == '"') return result;
        if (character == '\\') {
            if (++position >= content.size()) return std::nullopt;
            const char escaped = content[position];
            if (escaped == '"' || escaped == '\\' || escaped == '/') result.push_back(escaped);
            else if (escaped == 'n') result.push_back('\n');
            else if (escaped == 'r') result.push_back('\r');
            else if (escaped == 't') result.push_back('\t');
            else return std::nullopt;
        } else result.push_back(character);
    }
    return std::nullopt;
}

std::string EscapeJson(std::string_view value) {
    std::string escaped;
    for (const char character : value) {
        switch (character) {
        case '"': escaped += "\\\""; break;
        case '\\': escaped += "\\\\"; break;
        case '\n': escaped += "\\n"; break;
        case '\r': escaped += "\\r"; break;
        case '\t': escaped += "\\t"; break;
        default: escaped.push_back(character); break;
        }
    }
    return escaped;
}

bool WriteAtomically(const std::filesystem::path& path, const std::string& content, std::string* error) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) { if (error) *error = "Unable to create runtime relay directory: " + ec.message(); return false; }
    const std::filesystem::path temporary_path = UniqueTemporaryPath(path);
    {
        std::ofstream stream(temporary_path, std::ios::trunc);
        if (!stream) { if (error) *error = "Unable to write runtime relay temporary file"; return false; }
        stream << content;
        stream.flush();
        if (!stream) { if (error) *error = "Unable to flush recovery record"; return false; }
    }
    // Retries a replace antivirus or indexing briefly blocks: one failure here
    // used to keep Turbo off for the whole session.
    std::uint32_t move_error = 0;
    if (!ReplaceFileAtomically(temporary_path, path, &move_error)) {
        if (error) *error = "Unable to replace runtime relay file: Win32 error " + std::to_string(move_error);
        return false;
    }
    return true;
}


// Saves a record's text to fault history, named after the marker at `path`
// and the record's own timestamp. The marker itself is not read or written.
bool ArchiveRecord(const std::filesystem::path& path, const std::string& content) {
    const auto timestamp = ReadUnsigned(content, "updatedAtUnixMilliseconds");
    if (!timestamp) return false;
    auto name = path.stem();
    name += "-" + std::to_string(*timestamp) + ".json";
    const auto destination = path.parent_path() / "faults" / name;
    std::error_code ec;
    auto cleared = path.parent_path() / "faults-cleared" / destination.filename();
    cleared.replace_extension("txt");
    if (std::filesystem::exists(cleared, ec)) return true;
    if (std::filesystem::exists(destination, ec)) return true;
    return WriteAtomically(destination, content, nullptr);
}

bool ArchiveFault(const std::filesystem::path& path) {
    std::ifstream stream(path);
    if (!stream) return false;
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return ArchiveRecord(path, buffer.str());
}

std::uint64_t FileTimeValue(
#if defined(_WIN32)
    FILETIME value
#else
    std::uint64_t value
#endif
) {
#if defined(_WIN32)
    return (static_cast<std::uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
#else
    return value;
#endif
}
} // namespace

std::uint64_t TurboProcessCreationTime() {
#if defined(_WIN32)
    FILETIME created{}, exited{}, kernel{}, user{};
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return FileTimeValue(created);
#endif
    return 0;
}

bool TurboProcessAlive(std::uint32_t pid, std::uint64_t created) {
#if defined(_WIN32)
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!process) return GetLastError() != ERROR_INVALID_PARAMETER;
    const DWORD wait = WaitForSingleObject(process, 0);
    FILETIME start{}, exited{}, kernel{}, user{};
    const bool known = GetProcessTimes(process, &start, &exited, &kernel, &user) != FALSE;
    const bool same = !known || created == 0 || FileTimeValue(start) == created;
    CloseHandle(process);
    return wait != WAIT_OBJECT_0 && same;
#else
    return true;
#endif
}

void TurboRecoveryGuard::Configure(std::filesystem::path root, TurboRecoveryRecord identity) {
    root_ = std::move(root);
    record_ = std::move(identity);
    ++generation_;
    static std::atomic<std::uint64_t> sequence{0};
    own_path_ = root_ / (std::to_string(record_.process_id) + "-" +
        std::to_string(record_.process_created) + "-" + std::to_string(++sequence) + ".json");
    exit_file_.Disarm();
    checked_ = armed_ = blocked_ = failed_ = false;
    interrupted_.clear();
    reason_.clear();
}

std::string TurboRecoveryGuard::Serialize() {
    record_.updated_at = (std::max)(RuntimeRelayUnixMilliseconds(), record_.updated_at + 1);
    std::ostringstream json;
    json << "{\n  \"version\": 1,\n";
    const auto field = [&](const char* key, const std::string& value) {
        json << "  \"" << key << "\": \"" << EscapeJson(value) << "\",\n";
    };
    field("fingerprint", record_.fingerprint);
    field("application", record_.application);
    field("runtime", record_.runtime);
    field("runtimeVersion", record_.runtime_version);
    field("systemName", record_.system_name);
    field("graphicsApi", record_.graphics_api);
    field("mode", record_.mode);
    field("reason", record_.reason);
    field("state", record_.state);
    // Process creation time is a string so JavaScript cannot round the identity.
    field("processCreated", std::to_string(record_.process_created));
    json << "  \"processId\": " << record_.process_id << ",\n"
         << "  \"updatedAtUnixMilliseconds\": " << record_.updated_at << "\n}\n";
    return json.str();
}

// Saves the live marker. A caller decides what a failure means for Turbo.
bool TurboRecoveryGuard::Write() {
    return WriteAtomically(own_path_, Serialize(), nullptr);
}

bool TurboRecoveryGuard::Prepare(bool enabled, bool retry, const std::string& mode, const ProcessAlive& alive) {
    if (!enabled) {
        record_.mode = mode;
        std::error_code ec;
        exit_file_.Disarm();
        if (armed_) std::filesystem::remove(own_path_, ec);
        armed_ = blocked_ = failed_ = checked_ = false;
        reason_.clear();
        return true;
    }
    if (root_.empty()) return true; // No real session (e.g. frame-loop harness).
    if (retry) {
        if (failed_ && !ArchiveFault(own_path_)) {
            reason_ = "Fault history could not be saved. Clear the block from Turbo Safety after storage is available.";
            return false;
        }
        checked_ = blocked_ = failed_ = false;
        reason_.clear();
    }
    if (!checked_) {
        interrupted_.clear();
        bool runtime_errors = false;
        std::error_code ec;
        if (std::filesystem::exists(root_, ec)) {
            for (auto iterator = std::filesystem::directory_iterator(root_, ec);
                 !ec && iterator != std::filesystem::directory_iterator(); iterator.increment(ec)) {
                const auto& entry = *iterator;
                if (entry.path() == own_path_ || entry.path().extension() != ".json") continue;
                if (entry.file_size(ec) > 32 * 1024 || ec) { ec.clear(); continue; }
                std::ifstream stream(entry.path());
                std::ostringstream buffer;
                buffer << stream.rdbuf();
                const auto text = buffer.str();
                if (ReadUnsigned(text, "version") != 1 || ReadString(text, "fingerprint") != record_.fingerprint) continue;
                const auto state = ReadString(text, "state");
                const auto pid = ReadUnsigned(text, "processId");
                const auto created_text = ReadString(text, "processCreated");
                if (!pid || *pid > UINT32_MAX || !created_text || !state) continue;
                std::uint64_t created = 0;
                try { created = std::stoull(*created_text); } catch (...) { continue; }
                if (*state == "failed" || (*state == "armed" && !alive(static_cast<std::uint32_t>(*pid), created))) {
                    ArchiveFault(entry.path());
                    interrupted_.push_back(entry.path());
                    runtime_errors |= *state == "failed";
                }
            }
        }
        if (ec) {
            checked_ = true; // Retry only on user intent, never rescan a broken path every frame.
            blocked_ = true;
            reason_ = "Recovery history could not be read. Turbo remains off while automatic recovery is enabled.";
            return false;
        }
        checked_ = true;
        blocked_ = !retry && !interrupted_.empty();
        // OpenXR teardown and a normal process exit (ExitProcess) remove an
        // armed marker. One left behind cannot tell a crash or a forced close
        // from a game that quits by TerminateProcess or crashes on its way
        // out, so the reason does not say which.
        if (blocked_) {
            reason_ = std::string(runtime_errors
                ? "The previous Turbo session stopped Turbo after runtime errors."
                : "The previous Turbo session ended without a clean shutdown: a crash, a forced close, or a game "
                  "that skips OpenXR cleanup when it quits.") +
                " Turbo is disabled for this application and runtime. Use the Turbo toggle to retry.";
        }
    }
    if (blocked_) return false;
    if (!armed_ || retry) {
        if (failed_) ArchiveFault(own_path_);
        record_.mode = mode;
        record_.state = "armed";
        record_.reason.clear();
        if (!Write()) {
            exit_file_.Disarm();
            blocked_ = true;
            reason_ = "Recovery record could not be saved. Turbo remains off while automatic recovery is enabled.";
            return false;
        }
        armed_ = true;
        // A normal process exit removes the marker the way OpenXR teardown
        // would, for games that never call xrDestroySession. A game that
        // quits by TerminateProcess, or crashes on its way out, leaves it.
        exit_file_.Arm(own_path_);
        // Establish the new marker before clearing the evidence it supersedes.
        for (const auto& path : interrupted_) {
            // Preserve evidence before an explicit retry clears a block.
            if (ArchiveFault(path)) { std::error_code ec; std::filesystem::remove(path, ec); }
        }
        interrupted_.clear();
    }
    return true;
}

void TurboRecoveryGuard::Fail(const std::string& reason) {
    reason_ = reason;
    // First, so an exit while the failure is being written keeps the marker.
    exit_file_.Disarm();
    if (root_.empty()) return;
    if (!armed_) {
        // Opt-outs still retain diagnostics without creating a persistent block.
        record_.state = "observed";
        record_.reason = reason;
        if (Write() && ArchiveFault(own_path_)) {
            std::error_code ec;
            std::filesystem::remove(own_path_, ec);
        }
        return;
    }
    failed_ = true;
    record_.state = "failed";
    record_.reason = reason;
    Write();
    ArchiveFault(own_path_);
}

void TurboRecoveryGuard::NoteRecovered(const std::string& reason) {
    if (root_.empty()) return;
    // The history record goes straight to fault history. The live marker is
    // never rewritten here: a crash right after a runtime failure must still
    // find it armed. Serialize keeps the monotonic timestamp it advanced, so a
    // later archive can never collide with this one.
    const std::string saved_state = record_.state;
    const std::string saved_reason = record_.reason;
    record_.state = "recovered";
    record_.reason = reason;
    const std::string content = Serialize();
    record_.state = saved_state;
    record_.reason = saved_reason;
    // History that cannot be saved is lost; Turbo and its status are unaffected.
    ArchiveRecord(own_path_, content);
}

bool TurboRecoveryGuard::ConsumeClearRequest() {
    if ((!blocked_ && !failed_) || root_.empty()) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now - last_clear_check_ < std::chrono::seconds(1)) return false;
    last_clear_check_ = now;
    std::error_code ec;
    // The UI archives then removes failed markers. Never treat an unreadable
    // directory or a live marker as permission to retry.
    if (failed_) {
        if (std::filesystem::exists(own_path_, ec) || ec) return false;
    } else {
        if (interrupted_.empty()) return false;
        for (const auto& path : interrupted_) {
            if (std::filesystem::exists(path, ec) || ec) return false;
        }
    }
    exit_file_.Disarm();
    checked_ = blocked_ = failed_ = armed_ = false;
    reason_.clear();
    return true;
}

void TurboRecoveryGuard::Complete() {
    exit_file_.Disarm();
    if (armed_ && !failed_) { std::error_code ec; std::filesystem::remove(own_path_, ec); }
    armed_ = false;
    checked_ = false;
}
} // namespace depthxr
