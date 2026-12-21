#pragma once

// Reads the Turbo flight recorder's text (turbo_trace.cpp) back into typed
// events, rebuilds what the application and the runtime did from them, and
// turns that into a plan a scripted runtime can replay against the layer.
// Nothing here touches the layer or OpenXR: results are plain integers
// (XrResult values, negative for failures), times are nanoseconds.

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace depthxr::turbo_replay {

// --- Parsing -----------------------------------------------------------------

enum class Phase { kNone, kEnter, kExit, kStall };

struct TraceEvent {
    std::string name;
    std::int64_t ns{};
    std::uint64_t thread{}, id{}, seq{};
    std::int64_t a{}, b{}, c{};
    std::optional<std::int64_t> unix_ms;
    Phase phase{Phase::kNone};
    bool operator==(const TraceEvent&) const = default;
};

// The recorder's line for an event, without the newline.
inline std::string FormatEvent(const TraceEvent& e) {
    std::string line = "ns=" + std::to_string(e.ns) + " thread=" + std::to_string(e.thread) +
        " id=" + std::to_string(e.id) + " event=" + e.name + " a=" + std::to_string(e.a) +
        " b=" + std::to_string(e.b) + " c=" + std::to_string(e.c) + " seq=" + std::to_string(e.seq);
    if (e.unix_ms) line += " unixMs=" + std::to_string(*e.unix_ms);
    if (e.phase != Phase::kNone) {
        line += e.phase == Phase::kEnter ? " phase=enter" : e.phase == Phase::kExit ? " phase=exit" : " phase=stall";
    }
    return line;
}

namespace detail {
template <typename T> bool Number(std::string_view text, T& value) {
    if (text.empty()) return false;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}
}

// One recorder line, or one of the ordinary log's sampled copies (the same
// text after a "Turbo-trace " prefix). Anything else, and a line cut short of
// a required field, is no event. Fields this reader does not know are skipped,
// so a recorder that grows a field still reads.
inline std::optional<TraceEvent> ParseLine(std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
    constexpr std::string_view kSampledPrefix = "Turbo-trace ";
    if (!line.starts_with("ns=")) {
        const auto at = line.find(kSampledPrefix);
        if (at == std::string_view::npos) return std::nullopt;
        line.remove_prefix(at + kSampledPrefix.size());
        if (!line.starts_with("ns=")) return std::nullopt;
    }
    enum : unsigned { kNs = 1, kThread = 2, kId = 4, kEvent = 8, kA = 16, kB = 32, kC = 64, kSeq = 128,
                      kUnix = 256, kPhase = 512 };
    constexpr unsigned kRequired = kNs | kThread | kId | kEvent | kA | kB | kC | kSeq;
    TraceEvent event;
    unsigned seen = 0;
    while (!line.empty()) {
        const auto space = line.find(' ');
        const std::string_view token = line.substr(0, space);
        line.remove_prefix(space == std::string_view::npos ? line.size() : space + 1);
        if (token.empty()) continue;
        const auto equals = token.find('=');
        if (equals == std::string_view::npos) return std::nullopt;
        const std::string_view key = token.substr(0, equals);
        const std::string_view value = token.substr(equals + 1);
        unsigned field = 0;
        bool ok = true;
        if (key == "ns") { field = kNs; ok = detail::Number(value, event.ns); }
        else if (key == "thread") { field = kThread; ok = detail::Number(value, event.thread); }
        else if (key == "id") { field = kId; ok = detail::Number(value, event.id); }
        else if (key == "event") { field = kEvent; ok = !value.empty(); event.name = std::string(value); }
        else if (key == "a") { field = kA; ok = detail::Number(value, event.a); }
        else if (key == "b") { field = kB; ok = detail::Number(value, event.b); }
        else if (key == "c") { field = kC; ok = detail::Number(value, event.c); }
        else if (key == "seq") { field = kSeq; ok = detail::Number(value, event.seq); }
        else if (key == "unixMs") {
            field = kUnix;
            std::int64_t unix_ms = 0;
            ok = detail::Number(value, unix_ms);
            event.unix_ms = unix_ms;
        } else if (key == "phase") {
            field = kPhase;
            event.phase = value == "enter" ? Phase::kEnter : value == "exit" ? Phase::kExit :
                          value == "stall" ? Phase::kStall : Phase::kNone;
            ok = event.phase != Phase::kNone;
        }
        if (!ok || (seen & field)) return std::nullopt;
        seen |= field;
    }
    if ((seen & kRequired) != kRequired) return std::nullopt;
    return event;
}

struct ParseStats {
    std::uint64_t lines{0};     // non-empty lines seen
    std::uint64_t events{0};
    std::uint64_t malformed{0}; // not an event: a cut first line, other log text
    std::uint64_t cut_tail{0};  // a last line without its newline, dropped
};

// A file's events in file order. The recorder ends every line with a newline,
// so a last line without one was cut (a crash mid-write, an exported tail) and
// is dropped even when what is left of it still reads as an event: its last
// number may be short.
inline std::vector<TraceEvent> ParseText(std::string_view text, ParseStats& stats) {
    std::vector<TraceEvent> events;
    while (!text.empty()) {
        const auto newline = text.find('\n');
        const std::string_view line = text.substr(0, newline);
        const bool terminated = newline != std::string_view::npos;
        text.remove_prefix(terminated ? newline + 1 : text.size());
        if (line.find_first_not_of(" \r\t") == std::string_view::npos) continue;
        ++stats.lines;
        if (!terminated) {
            ++stats.cut_tail;
            continue;
        }
        if (auto event = ParseLine(line)) {
            events.push_back(std::move(*event));
            ++stats.events;
        } else {
            ++stats.malformed;
        }
    }
    return events;
}

// One recording session of the recorder (TurboTimingTrace::Start to Stop):
// `seq` and `ns` start again with each, and a recorder file is appended to by
// the next, so a file can hold several.
struct Capture {
    std::int64_t start_unix_ms{0}; // 0: the lines carry no unixMs
    std::vector<TraceEvent> events; // by seq, each once
    std::uint64_t missing{0};    // seq numbers absent between the first and last event
    std::uint64_t duplicates{0}; // the same record read from more than one file
    std::uint64_t conflicts{0};  // two different records with one seq (the first read is kept)
    bool head_lost{false};       // the first record is not the capture's first
};

struct Trace {
    std::vector<Capture> captures; // oldest first
    ParseStats stats;
};

// Joins files' events into captures. The two rotating parts (and a frozen
// snapshot, which is a copy of both) may be given in any order: records are
// placed by seq, and a record present twice counts once. A capture is known by
// its start time, which every line of it carries (unixMs minus the line's
// whole milliseconds of ns); without unixMs, by seq starting again.
inline Trace Merge(const std::vector<std::vector<TraceEvent>>& files, ParseStats stats = {}) {
    struct Group {
        std::int64_t key{0};
        std::vector<TraceEvent> events;
    };
    std::vector<Group> groups;
    for (const auto& file : files) {
        Group* current = nullptr;
        std::uint64_t previous_seq = 0;
        for (const auto& event : file) {
            const std::int64_t key = event.unix_ms ? *event.unix_ms - event.ns / 1'000'000 : 0;
            // The same start time with seq starting again is another capture.
            const bool restarted = current && current->key == key && event.seq <= previous_seq;
            if (!current || current->key != key || restarted) {
                current = nullptr;
                if (!restarted) {
                    // The other part's half of the same capture, if it was read first.
                    for (auto group = groups.rbegin(); group != groups.rend(); ++group) {
                        if (group->key == key) { current = &*group; break; }
                    }
                }
                if (!current) {
                    groups.push_back({key, {}});
                    current = &groups.back();
                }
            }
            current->events.push_back(event);
            previous_seq = event.seq;
        }
    }
    std::stable_sort(groups.begin(), groups.end(), [](const Group& l, const Group& r) { return l.key < r.key; });
    Trace trace;
    trace.stats = stats;
    for (auto& group : groups) {
        std::stable_sort(group.events.begin(), group.events.end(),
                         [](const TraceEvent& l, const TraceEvent& r) { return l.seq < r.seq; });
        Capture capture;
        capture.start_unix_ms = group.key;
        for (auto& event : group.events) {
            if (!capture.events.empty() && capture.events.back().seq == event.seq) {
                ++(capture.events.back() == event ? capture.duplicates : capture.conflicts);
                continue;
            }
            if (!capture.events.empty()) capture.missing += event.seq - capture.events.back().seq - 1;
            capture.events.push_back(std::move(event));
        }
        capture.head_lost = !capture.events.empty() && capture.events.front().seq != 1;
        if (!capture.events.empty()) trace.captures.push_back(std::move(capture));
    }
    return trace;
}

inline std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

inline Trace LoadTrace(const std::vector<std::filesystem::path>& paths) {
    ParseStats stats;
    std::vector<std::vector<TraceEvent>> files;
    for (const auto& path : paths) files.push_back(ParseText(ReadFile(path), stats));
    return Merge(files, stats);
}

// The files to read for a path a user names: either rotating part brings the
// other with it, and a session log brings its two parts. Anything else (a
// frozen snapshot, an exported tail, a log with only sampled copies) is read
// as it is.
inline std::vector<std::filesystem::path> RecorderFiles(const std::filesystem::path& path) {
    const std::string name = path.filename().string();
    const auto sibling = [&](const std::string& stem, unsigned part) {
        return path.parent_path() / (stem + ".flight-recorder." + std::to_string(part) + ".log");
    };
    std::vector<std::filesystem::path> files;
    const auto existing = [&](const std::string& stem) {
        for (unsigned part = 0; part < 2; ++part) {
            std::error_code error;
            if (std::filesystem::exists(sibling(stem, part), error)) files.push_back(sibling(stem, part));
        }
    };
    for (const char* suffix : {".flight-recorder.0.log", ".flight-recorder.1.log"}) {
        if (name.size() > std::string_view(suffix).size() && name.ends_with(suffix)) {
            existing(name.substr(0, name.size() - std::string_view(suffix).size()));
            return files;
        }
    }
    if (name.find(".flight-recorder.") == std::string::npos && path.extension() == ".log") {
        existing(path.stem().string());
    }
    if (files.empty()) files.push_back(path);
    return files;
}

// --- Reconstruction ----------------------------------------------------------

enum class AppCall { kWait, kBegin, kEnd };

inline const char* Name(AppCall call) {
    return call == AppCall::kWait ? "xrWaitFrame" : call == AppCall::kBegin ? "xrBeginFrame" : "xrEndFrame";
}

// A frame call the application made into the layer.
struct AppOp {
    AppCall kind{AppCall::kWait};
    std::uint64_t thread{0};
    std::int64_t enter_ns{0}, duration_ns{0};
    bool complete{false};   // its return was recorded
    // No return record, yet its thread made the same call again later: the
    // call returned and the record was dropped. How long it took is unknown.
    bool return_lost{false};
    bool head_partial{false}; // no entry record (older than the history, or dropped): placed by its return
    // Wait: what the layer returned (wait.return), and how it answered.
    bool traced{false};     // wait.enter recorded: Turbo's wait path saw it
    bool returned{false};
    std::int64_t display_time{0}, period{0};
    int result{0};
    bool fabricated{false};      // answered from Turbo's cache (predict.state)
    bool reached_runtime{false}; // a runtime call ran inside it, on its thread
    // End: the display time and layer count the application submitted
    // (submit.enter, or runtime.end.raise's original time). Absent when the
    // frame never reached the runtime's xrEndFrame.
    std::optional<std::int64_t> submitted_time;
    std::optional<std::int64_t> layer_count;
    bool below_public_entry{false}; // a forward.end with no app.end around it
};

struct RuntimeWait {
    std::uint64_t thread{0};
    std::int64_t enter_ns{0}, duration_ns{0};
    bool complete{false};
    bool return_lost{false}; // as AppOp's
    bool returned{false}; // runtime.wait.return recorded: the three values below
    std::int64_t display_time{0}, period{0};
    int result{0};
    std::optional<bool> should_render; // runtime.wait.state: sampled bursts only
};

struct RuntimeBegin {
    std::uint64_t thread{0};
    std::int64_t enter_ns{0}, duration_ns{0};
    bool complete{false};
    bool return_lost{false};
    std::optional<int> result; // runtime.begin.return: a failure, or a sampled burst
};

struct RuntimeEnd {
    std::uint64_t thread{0};
    std::int64_t enter_ns{0}, duration_ns{0};
    bool complete{false};
    bool return_lost{false};
    std::optional<std::int64_t> display_time, layer_count; // submit.enter
    std::optional<int> result; // submit.return: a failure, or a sampled burst
};

struct Incident {
    std::string kind; // IncidentKind
    std::int64_t ns{0};
};

// What the layer reported as wrong, by kind: a fault with its result, a
// recovery, a dropped frame, a call outstanding for two seconds.
inline std::optional<std::string> IncidentKind(const TraceEvent& event) {
    const std::string_view name(event.name);
    if (event.phase == Phase::kStall) return "stall " + event.name;
    if (name == "fault.prediction" || name == "frame.dropped" || name.starts_with("recover.")) return event.name;
    if (name.starts_with("fault.")) return event.name + " result=" + std::to_string(event.a);
    return std::nullopt;
}

struct Recording {
    std::vector<AppOp> ops;            // by entry time
    std::vector<RuntimeWait> waits;    // by entry time, as are the next two
    std::vector<RuntimeBegin> begins;
    std::vector<RuntimeEnd> ends;
    std::vector<Incident> incidents;
    std::map<std::string, std::uint64_t> event_counts;
    std::int64_t first_ns{0}, last_ns{0};
    // predict.state's pacing mode at each fabricated wait.
    std::uint64_t async_waits{0}, sequenced_waits{0};
    std::optional<bool> first_fabricated_sequenced;
    std::vector<std::pair<std::int64_t, bool>> turbo_states; // turbo.state: ns, engaged
    std::uint64_t experimental_events{0}; // limit.* and gate.*: experimental timing was on
    std::uint64_t raises{0};              // runtime.end.raise
    std::uint64_t swapchain_calls{0}, locates{0};
    std::uint64_t records_dropped{0}, calls_untracked{0}, idle_reports{0};
    std::uint64_t returns_without_entry{0}; // calls open when the history starts
    std::uint64_t calls_left_open{0};       // calls still open when the history ends
    std::uint64_t returns_lost{0};          // calls whose return record was dropped
};

inline Recording Reconstruct(const Capture& capture) {
    enum class Kind { kOther, kAppWait, kAppBegin, kAppEnd, kForwardEnd, kRuntimeWait, kRuntimeBegin, kRuntimeEnd };
    const auto kind_of = [](std::string_view name) {
        return name == "app.wait" ? Kind::kAppWait : name == "app.begin" ? Kind::kAppBegin :
               name == "app.end" ? Kind::kAppEnd : name == "forward.end" ? Kind::kForwardEnd :
               name == "runtime.wait" ? Kind::kRuntimeWait : name == "runtime.begin" ? Kind::kRuntimeBegin :
               name == "runtime.end" ? Kind::kRuntimeEnd : Kind::kOther;
    };
    struct Open {
        Kind kind;
        std::uint64_t token;
        std::size_t index; // into the list of its kind
    };
    struct Thread {
        std::vector<Open> open;
        std::optional<std::size_t> app_wait, app_begin, app_end; // the op in progress
        bool forward_is_end{false}; // app_end stands for a forward.end with no app.end
        std::optional<std::int64_t> submit_time, submit_layers, raised_from;
        std::optional<std::size_t> submit_end; // the submission's last runtime.end
    };
    Recording recording;
    std::unordered_map<std::uint64_t, Thread> threads;
    std::unordered_map<std::uint64_t, std::size_t> wait_by_trace_id;
    const auto innermost = [](Thread& thread, Kind kind) -> Open* {
        for (auto open = thread.open.rbegin(); open != thread.open.rend(); ++open) {
            if (open->kind == kind) return &*open;
        }
        return nullptr;
    };
    if (!capture.events.empty()) {
        recording.first_ns = recording.last_ns = capture.events.front().ns;
    }
    for (const auto& event : capture.events) {
        ++recording.event_counts[event.name];
        recording.first_ns = std::min(recording.first_ns, event.ns);
        recording.last_ns = std::max(recording.last_ns, event.ns);
        if (auto incident = IncidentKind(event)) recording.incidents.push_back({std::move(*incident), event.ns});
        Thread& thread = threads[event.thread];
        const Kind kind = kind_of(event.name);
        const std::string_view name(event.name);
        if (event.phase == Phase::kStall) continue;
        if (event.phase == Phase::kEnter || event.phase == Phase::kExit) {
            if (name.starts_with("app.") && kind == Kind::kOther) {
                // Swapchain image calls; app.locateViews is counted by its `locate` record.
                if (event.phase == Phase::kEnter && name != "app.locateViews") ++recording.swapchain_calls;
                continue;
            }
            if (kind == Kind::kOther) continue;
            // A return whose entry is older than the history: its age places the entry.
            const bool exit = event.phase == Phase::kExit;
            auto open = thread.open.end();
            if (exit) {
                open = std::find_if(thread.open.begin(), thread.open.end(),
                                    [&](const Open& o) { return o.kind == kind && o.token == event.id; });
            }
            const bool start = !exit || open == thread.open.end();
            const std::int64_t enter_ns = exit ? event.ns - event.a : event.ns;
            if (!exit) {
                // A thread cannot make a call it is still inside: the one
                // still open returned, and its return record was dropped.
                const auto stale = std::find_if(thread.open.begin(), thread.open.end(),
                                                [&](const Open& o) { return o.kind == kind; });
                if (stale != thread.open.end()) {
                    ++recording.returns_lost;
                    switch (kind) {
                    case Kind::kRuntimeWait: recording.waits[stale->index].return_lost = true; break;
                    case Kind::kRuntimeBegin: recording.begins[stale->index].return_lost = true; break;
                    case Kind::kRuntimeEnd: recording.ends[stale->index].return_lost = true; break;
                    case Kind::kForwardEnd:
                        if (!recording.ops[stale->index].below_public_entry) break;
                        [[fallthrough]];
                    case Kind::kAppWait:
                    case Kind::kAppBegin:
                    case Kind::kAppEnd:
                        recording.ops[stale->index].return_lost = true;
                        if (kind == Kind::kAppWait) thread.app_wait.reset();
                        if (kind == Kind::kAppBegin) thread.app_begin.reset();
                        if (kind != Kind::kAppWait && kind != Kind::kAppBegin) {
                            thread.app_end.reset();
                            thread.forward_is_end = false;
                        }
                        break;
                    case Kind::kOther:
                        break;
                    }
                    thread.open.erase(stale);
                }
            }
            std::size_t index = start ? 0 : open->index;
            if (start) {
                if (exit) ++recording.returns_without_entry;
                switch (kind) {
                case Kind::kAppWait:
                case Kind::kAppBegin:
                case Kind::kAppEnd:
                case Kind::kForwardEnd: {
                    if (kind == Kind::kForwardEnd && (thread.app_end && !thread.forward_is_end)) {
                        index = *thread.app_end; // the app.end around it is the op
                        break;
                    }
                    AppOp op;
                    op.kind = kind == Kind::kAppWait ? AppCall::kWait : kind == Kind::kAppBegin ? AppCall::kBegin
                                                                                                 : AppCall::kEnd;
                    op.thread = event.thread;
                    op.enter_ns = enter_ns;
                    op.head_partial = exit;
                    op.below_public_entry = kind == Kind::kForwardEnd;
                    index = recording.ops.size();
                    recording.ops.push_back(op);
                    if (!exit) {
                        if (kind == Kind::kAppWait) thread.app_wait = index;
                        if (kind == Kind::kAppBegin) thread.app_begin = index;
                        if (kind == Kind::kAppEnd || kind == Kind::kForwardEnd) {
                            thread.app_end = index;
                            thread.forward_is_end = kind == Kind::kForwardEnd;
                        }
                    }
                    break;
                }
                case Kind::kRuntimeWait: {
                    RuntimeWait wait;
                    wait.thread = event.thread;
                    wait.enter_ns = enter_ns;
                    index = recording.waits.size();
                    recording.waits.push_back(wait);
                    if (thread.app_wait) recording.ops[*thread.app_wait].reached_runtime = true;
                    break;
                }
                case Kind::kRuntimeBegin: {
                    RuntimeBegin begin;
                    begin.thread = event.thread;
                    begin.enter_ns = enter_ns;
                    index = recording.begins.size();
                    recording.begins.push_back(begin);
                    if (thread.app_begin) recording.ops[*thread.app_begin].reached_runtime = true;
                    break;
                }
                case Kind::kRuntimeEnd: {
                    RuntimeEnd end;
                    end.thread = event.thread;
                    end.enter_ns = enter_ns;
                    end.display_time = thread.submit_time;
                    end.layer_count = thread.submit_layers;
                    index = recording.ends.size();
                    recording.ends.push_back(end);
                    thread.submit_end = index;
                    break;
                }
                case Kind::kOther:
                    break;
                }
                if (kind == Kind::kForwardEnd) {
                    thread.submit_time.reset();
                    thread.submit_layers.reset();
                    thread.submit_end.reset();
                }
                if (!exit) thread.open.push_back({kind, event.id, index});
            }
            if (!exit) continue;
            if (open != thread.open.end()) thread.open.erase(open);
            switch (kind) {
            case Kind::kAppWait:
            case Kind::kAppBegin:
            case Kind::kAppEnd:
            case Kind::kForwardEnd: {
                // A forward.end inside an app.end is part of that op, not one of its own.
                if (kind != Kind::kForwardEnd || recording.ops[index].below_public_entry) {
                    recording.ops[index].duration_ns = event.a;
                    recording.ops[index].complete = true;
                }
                if (kind == Kind::kAppWait) thread.app_wait.reset();
                if (kind == Kind::kAppBegin) thread.app_begin.reset();
                if (kind == Kind::kAppEnd || (kind == Kind::kForwardEnd && thread.forward_is_end)) {
                    thread.app_end.reset();
                    thread.forward_is_end = false;
                }
                break;
            }
            case Kind::kRuntimeWait:
                recording.waits[index].duration_ns = event.a;
                recording.waits[index].complete = true;
                break;
            case Kind::kRuntimeBegin:
                recording.begins[index].duration_ns = event.a;
                recording.begins[index].complete = true;
                break;
            case Kind::kRuntimeEnd:
                recording.ends[index].duration_ns = event.a;
                recording.ends[index].complete = true;
                break;
            case Kind::kOther:
                break;
            }
            continue;
        }
        // Numeric records. Each belongs to the call open on its thread.
        if (name == "wait.enter") {
            if (thread.app_wait) recording.ops[*thread.app_wait].traced = true;
        } else if (name == "wait.return") {
            if (thread.app_wait) {
                AppOp& op = recording.ops[*thread.app_wait];
                op.returned = true;
                op.display_time = event.a;
                op.period = event.b;
                op.result = static_cast<int>(event.c);
            }
        } else if (name == "predict.state") {
            const bool sequenced = event.c == 1;
            ++(sequenced ? recording.sequenced_waits : recording.async_waits);
            if (!recording.first_fabricated_sequenced) recording.first_fabricated_sequenced = sequenced;
            if (thread.app_wait) recording.ops[*thread.app_wait].fabricated = true;
        } else if (name == "runtime.wait.return") {
            if (const Open* open = innermost(thread, Kind::kRuntimeWait)) {
                RuntimeWait& wait = recording.waits[open->index];
                wait.returned = true;
                wait.display_time = event.a;
                wait.period = event.b;
                wait.result = static_cast<int>(event.c);
                wait_by_trace_id[event.id] = open->index;
            }
        } else if (name == "runtime.wait.state") {
            // Recorded after the watched call has returned: found by its id.
            if (const auto wait = wait_by_trace_id.find(event.id); wait != wait_by_trace_id.end()) {
                recording.waits[wait->second].should_render = event.a != 0;
            }
        } else if (name == "runtime.begin.return") {
            if (const Open* open = innermost(thread, Kind::kRuntimeBegin)) {
                recording.begins[open->index].result = static_cast<int>(event.a);
            }
        } else if (name == "runtime.end.raise") {
            ++recording.raises;
            thread.raised_from = event.a;
        } else if (name == "submit.enter") {
            thread.submit_time = event.a;
            thread.submit_layers = event.b;
            if (thread.app_end) {
                AppOp& op = recording.ops[*thread.app_end];
                op.submitted_time = thread.raised_from.value_or(event.a);
                op.layer_count = event.b;
            }
            thread.raised_from.reset();
        } else if (name == "submit.return") {
            if (thread.submit_end) recording.ends[*thread.submit_end].result = static_cast<int>(event.a);
        } else if (name == "turbo.state") {
            recording.turbo_states.emplace_back(event.ns, event.a != 0);
        } else if (name.starts_with("limit.") || name.starts_with("gate.")) {
            ++recording.experimental_events;
        } else if (name == "records.dropped") {
            recording.records_dropped += static_cast<std::uint64_t>(event.a);
            recording.calls_untracked += static_cast<std::uint64_t>(event.b);
        } else if (name == "producer.idle") {
            ++recording.idle_reports;
        } else if (name == "locate") {
            ++recording.locates;
        }
    }
    for (const auto& [id, thread] : threads) recording.calls_left_open += thread.open.size();
    const auto by_entry = [](const auto& l, const auto& r) { return l.enter_ns < r.enter_ns; };
    std::stable_sort(recording.ops.begin(), recording.ops.end(), by_entry);
    std::stable_sort(recording.waits.begin(), recording.waits.end(), by_entry);
    std::stable_sort(recording.begins.begin(), recording.begins.end(), by_entry);
    std::stable_sort(recording.ends.begin(), recording.ends.end(), by_entry);
    return recording;
}

// --- Replay plan -------------------------------------------------------------

enum class Mode { kPassThrough, kAsync, kSequenced };

inline const char* Name(Mode mode) {
    return mode == Mode::kPassThrough ? "pass-through" : mode == Mode::kAsync ? "async" : "sequenced";
}

struct PlanOp {
    AppCall kind{AppCall::kWait};
    std::size_t thread{0};       // replay thread, numbered by first use
    std::int64_t at_ns{0};       // entry, from the plan's start
    std::int64_t think_ns{0};    // from its thread's previous return to this entry
    bool first_on_thread{false};
    std::int64_t recorded_duration_ns{0};
    // The latest call of each other thread that had returned before this one
    // was made: it is made only once they have returned in the replay too.
    std::vector<std::size_t> after;
    // End: the time to submit is the one wait `time_from` returned in the
    // replay plus `time_offset_ns`, or `time_offset_ns` alone without one.
    std::optional<std::size_t> time_from;
    std::int64_t time_offset_ns{0};
    std::int64_t recorded_layer_count{0};
};

struct ScriptedWait {
    std::int64_t at_ns{0}; // recorded entry, from the plan's start
    std::int64_t duration_ns{0}, display_time{0}, period{0};
    int result{0};
    bool should_render{true};
};

struct ScriptedCall {
    std::int64_t at_ns{0};
    std::int64_t duration_ns{0};
    int result{0};
};

struct Plan {
    Mode mode{Mode::kPassThrough};
    std::vector<PlanOp> ops;
    std::vector<std::uint64_t> threads; // the recorded thread of each replay thread
    std::vector<ScriptedWait> waits;
    std::vector<ScriptedCall> begins, ends;
    // The runtime accepted begins while its wait was still out, as runtimes
    // that hold an off-thread wait until the next submission do.
    bool interlocked{false};
    std::uint64_t interlock_evidence{0};
    // A waited frame is ready to begin when the replay starts.
    bool initial_wait_token{false};
    std::int64_t duration_ns{0};
    std::int64_t longest_quiet_ns{0}; // the longest recorded call or gap between calls
    std::size_t trimmed_ops{0};
    std::map<std::string, std::uint64_t> incidents; // recorded, by kind, in the replayed stretch
    std::uint64_t failed_app_waits{0};
    std::uint64_t failed_runtime[3]{};  // recorded runtime failures: wait, begin, end
    bool predictions_monotonic{true};   // the runtime's recorded predictions only ever rose
    // Why the trace cannot be replayed at all (empty: it can).
    std::vector<std::string> blockers;
    // Where the replay stands in for something the trace does not hold.
    std::vector<std::string> approximate;
};

// Builds the replay of a recording. It starts at the first xrEndFrame: the
// layer under replay starts with a frame begun and waiting for its end, so
// the calls before that end have no state to land on and are left out.
inline Plan BuildPlan(const Recording& recording) {
    Plan plan;
    const auto first_end = std::find_if(recording.ops.begin(), recording.ops.end(),
                                        [](const AppOp& op) { return op.kind == AppCall::kEnd && !op.head_partial; });
    if (first_end == recording.ops.end()) {
        plan.blockers.push_back("no application xrEndFrame is recorded from its entry on");
        return plan;
    }
    const std::int64_t cut = first_end->enter_ns;
    // How long a call with no recorded return is taken to have lasted: to the
    // end of the history when it was still open there, and the median of its
    // kind when only its return record was lost.
    const auto median = [](const auto& calls, const auto& counts) {
        std::vector<std::int64_t> durations;
        for (const auto& call : calls) {
            if (call.complete && counts(call)) durations.push_back(call.duration_ns);
        }
        if (durations.empty()) return std::int64_t{0};
        std::nth_element(durations.begin(), durations.begin() + durations.size() / 2, durations.end());
        return durations[durations.size() / 2];
    };
    const auto all = [](const auto&) { return true; };
    const std::int64_t median_op[3] = {
        median(recording.ops, [](const AppOp& op) { return op.kind == AppCall::kWait; }),
        median(recording.ops, [](const AppOp& op) { return op.kind == AppCall::kBegin; }),
        median(recording.ops, [](const AppOp& op) { return op.kind == AppCall::kEnd; })};
    const std::int64_t median_wait = median(recording.waits, all), median_begin = median(recording.begins, all),
                       median_end = median(recording.ends, all);
    std::uint64_t lost_returns = 0;
    const auto lasted = [&](const auto& call, std::int64_t typical) {
        if (call.complete) return call.duration_ns;
        if (!call.return_lost) return recording.last_ns - call.enter_ns;
        ++lost_returns;
        return typical;
    };
    const std::size_t first = static_cast<std::size_t>(first_end - recording.ops.begin());
    plan.trimmed_ops = first;

    std::uint64_t untraced_waits = 0, fabricated = 0;
    for (std::size_t i = first; i < recording.ops.size(); ++i) {
        const AppOp& op = recording.ops[i];
        if (op.kind != AppCall::kWait) continue;
        if (op.complete && !op.traced && !op.head_partial) ++untraced_waits;
        if (op.fabricated) ++fabricated;
        if (op.returned && op.result < 0) ++plan.failed_app_waits;
    }
    if (untraced_waits) {
        plan.blockers.push_back(std::to_string(untraced_waits) + " application waits were paced outside Turbo's "
            "wait path (no wait.enter record): Frame Generation owned the frame loop, which needs a graphics "
            "device to replay");
    }
    // The mode of the first wait Turbo answered itself.
    if (fabricated) {
        plan.mode = recording.first_fabricated_sequenced.value_or(false) ? Mode::kSequenced : Mode::kAsync;
        if (recording.async_waits && recording.sequenced_waits) {
            plan.approximate.push_back("pacing mode: the recording changed between async and sequenced pacing (" +
                std::to_string(recording.async_waits) + " and " + std::to_string(recording.sequenced_waits) +
                " waits); the replay starts in the first and the layer makes its own changes");
        }
    } else {
        plan.mode = Mode::kPassThrough;
        plan.approximate.push_back("Turbo setting: no wait was answered by Turbo, so the replay runs with Turbo "
            "disabled; the trace does not tell Turbo disabled from Turbo enabled and not engaged");
    }
    if (recording.experimental_events) {
        plan.approximate.push_back("experimental timing: limit/gate records show experimental Turbo timing was on (" +
            std::to_string(recording.experimental_events) + " records); its settings are not in the trace and the "
            "replay runs without them");
    }

    // Application calls, on as many threads as made them.
    std::unordered_map<std::uint64_t, std::size_t> thread_index;
    std::unordered_map<std::size_t, std::int64_t> previous_exit; // by replay thread
    std::vector<std::vector<std::pair<std::int64_t, std::size_t>>> returned; // by replay thread: return ns, plan op
    std::vector<std::size_t> source; // recording.ops index of each plan op
    std::uint64_t unknown_times = 0, offset_times = 0, open_ops = 0, layered_ends = 0;
    for (std::size_t i = first; i < recording.ops.size(); ++i) {
        const AppOp& op = recording.ops[i];
        PlanOp planned;
        planned.kind = op.kind;
        const auto [thread, added] = thread_index.try_emplace(op.thread, plan.threads.size());
        if (added) {
            plan.threads.push_back(op.thread);
            returned.emplace_back();
        }
        planned.thread = thread->second;
        for (std::size_t other = 0; other < returned.size(); ++other) {
            if (other == planned.thread) continue;
            // A thread's calls return in the order it made them.
            const auto later = std::upper_bound(returned[other].begin(), returned[other].end(),
                std::pair<std::int64_t, std::size_t>(op.enter_ns, plan.ops.size()));
            if (later != returned[other].begin()) planned.after.push_back(std::prev(later)->second);
        }
        if (op.complete || op.return_lost) {
            returned[planned.thread].emplace_back(op.enter_ns + planned.recorded_duration_ns, plan.ops.size());
        }
        planned.at_ns = op.enter_ns - cut;
        planned.recorded_duration_ns = lasted(op, median_op[static_cast<int>(op.kind)]);
        if (!op.complete && !op.return_lost) ++open_ops;
        const auto previous = previous_exit.find(planned.thread);
        planned.first_on_thread = previous == previous_exit.end();
        planned.think_ns = planned.first_on_thread ? 0 : std::max<std::int64_t>(0, op.enter_ns - previous->second);
        previous_exit[planned.thread] = op.enter_ns + planned.recorded_duration_ns;
        plan.longest_quiet_ns = std::max({plan.longest_quiet_ns, planned.recorded_duration_ns, planned.think_ns});
        if (op.kind == AppCall::kEnd) {
            planned.recorded_layer_count = op.layer_count.value_or(0);
            if (planned.recorded_layer_count > 0) ++layered_ends;
            // The wait that handed the application this time: the latest one
            // returned before this end with the same time, else the latest
            // returned at all, with the difference carried over.
            // An application holds a handful of frames at most: the search
            // goes no further back than that.
            constexpr std::size_t kSearch = 64;
            std::optional<std::size_t> same, latest;
            for (std::size_t j = plan.ops.size(); j-- > 0 && plan.ops.size() - j <= kSearch;) {
                const AppOp& wait = recording.ops[source[j]];
                if (wait.kind != AppCall::kWait || !wait.complete || !wait.returned || wait.result < 0) continue;
                if (wait.enter_ns + wait.duration_ns > op.enter_ns) continue;
                if (!latest) latest = j;
                if (op.submitted_time && wait.display_time == *op.submitted_time) { same = j; break; }
                if (!op.submitted_time) break;
            }
            if (same) {
                planned.time_from = same;
            } else if (latest && op.submitted_time) {
                planned.time_from = latest;
                planned.time_offset_ns = *op.submitted_time - recording.ops[source[*latest]].display_time;
                ++offset_times;
            } else if (latest) {
                planned.time_from = latest;
                ++unknown_times;
            } else if (op.submitted_time) {
                planned.time_offset_ns = *op.submitted_time; // the recorded time itself
            } else {
                ++unknown_times;
            }
        }
        // To the last call's return: an idle tail of the history is no part of it.
        plan.duration_ns = std::max(plan.duration_ns, planned.at_ns + planned.recorded_duration_ns);
        source.push_back(i);
        plan.ops.push_back(planned);
    }
    if (offset_times) {
        plan.approximate.push_back("submitted display times: " + std::to_string(offset_times) + " frames ended with "
            "a time no recorded wait returned (the first frames' waits are older than the history, or the "
            "application changed the time); they keep their distance from the latest wait before them");
    }
    if (unknown_times) {
        plan.approximate.push_back("submitted display times: " + std::to_string(unknown_times) + " frames never "
            "reached the runtime's xrEndFrame in the recording, so their time is not recorded; the replay "
            "submits the latest wait's time");
    }
    if (open_ops) {
        plan.approximate.push_back("calls open when the history ends: " + std::to_string(open_ops) + " application "
            "calls (a hang, or the last calls recorded); they are issued and taken to have lasted until then");
    }
    if (layered_ends) {
        plan.approximate.push_back("frame content: " + std::to_string(layered_ends) + " frames were submitted with "
            "composition layers; only their count is recorded, and the replay submits every frame with none "
            "(Turbo's cadence gate and probe guard count such frames as not renderable)");
    }

    // The runtime's answers from the cut on, each call in its own order.
    std::uint64_t unreturned = 0, open_runtime = 0, unsampled_render = 0;
    std::int64_t last_time = 0;
    for (const RuntimeWait& wait : recording.waits) {
        if (wait.enter_ns < cut) continue;
        ScriptedWait scripted;
        scripted.at_ns = wait.enter_ns - cut;
        scripted.duration_ns = lasted(wait, median_wait);
        if (!wait.complete && !wait.return_lost) ++open_runtime;
        if (wait.returned) {
            scripted.display_time = wait.display_time;
            scripted.period = wait.period;
            scripted.result = wait.result;
        } else if (!plan.waits.empty()) {
            scripted.period = plan.waits.back().period;
            scripted.display_time = plan.waits.back().display_time + scripted.period;
            ++unreturned;
        } else {
            ++unreturned;
        }
        if (wait.should_render) scripted.should_render = *wait.should_render;
        else ++unsampled_render;
        if (scripted.result >= 0) {
            if (!plan.waits.empty() && scripted.display_time <= last_time) plan.predictions_monotonic = false;
            last_time = scripted.display_time;
        } else {
            ++plan.failed_runtime[0];
        }
        plan.waits.push_back(scripted);
        plan.longest_quiet_ns = std::max(plan.longest_quiet_ns, scripted.duration_ns);
    }
    std::uint64_t unsampled_begins = 0, unsampled_ends = 0;
    for (const RuntimeBegin& begin : recording.begins) {
        if (begin.enter_ns < cut) continue;
        if (!begin.complete && !begin.return_lost) ++open_runtime;
        if (!begin.result) ++unsampled_begins;
        plan.begins.push_back({begin.enter_ns - cut, lasted(begin, median_begin), begin.result.value_or(0)});
        if (plan.begins.back().result < 0) ++plan.failed_runtime[1];
        plan.longest_quiet_ns = std::max(plan.longest_quiet_ns, plan.begins.back().duration_ns);
    }
    for (const RuntimeEnd& end : recording.ends) {
        if (end.enter_ns < cut) continue;
        if (!end.complete && !end.return_lost) ++open_runtime;
        if (!end.result) ++unsampled_ends;
        plan.ends.push_back({end.enter_ns - cut, lasted(end, median_end), end.result.value_or(0)});
        if (plan.ends.back().result < 0) ++plan.failed_runtime[2];
        plan.longest_quiet_ns = std::max(plan.longest_quiet_ns, plan.ends.back().duration_ns);
    }
    if (unreturned) {
        plan.approximate.push_back("runtime predictions: " + std::to_string(unreturned) + " runtime waits have no "
            "runtime.wait.return record; they return the prediction before them plus a period");
    }
    if (open_runtime) {
        plan.approximate.push_back("runtime calls open when the history ends: " + std::to_string(open_runtime) +
            "; they are taken to have lasted until then");
    }
    if (lost_returns) {
        plan.approximate.push_back("lost return records: " + std::to_string(lost_returns) + " calls returned (their "
            "thread made the same call again) with no return record; they take the median duration of their kind");
    }
    if (unsampled_render) {
        plan.approximate.push_back("shouldRender: recorded for " +
            std::to_string(plan.waits.size() - unsampled_render) + " of " + std::to_string(plan.waits.size()) +
            " runtime waits (sampled bursts only); the others return true");
    }
    if (unsampled_begins || unsampled_ends) {
        plan.approximate.push_back("runtime begin/end results: recorded for failures and in sampled bursts only (" +
            std::to_string(plan.begins.size() - unsampled_begins) + " of " + std::to_string(plan.begins.size()) +
            " begins, " + std::to_string(plan.ends.size() - unsampled_ends) + " of " + std::to_string(plan.ends.size()) +
            " ends); the others succeed, and XR_FRAME_DISCARDED follows the scripted runtime's own frame state");
    }

    // A begin the runtime accepted with no waited frame to begin, while a wait
    // was still inside it. Counted once a wait has returned, so the frame
    // state before the history cannot stand in for one.
    {
        struct Step {
            std::int64_t ns;
            int kind; // 0 wait entry, 1 wait return, 2 begin
            bool ok;
        };
        std::vector<Step> steps;
        for (const RuntimeWait& wait : recording.waits) {
            steps.push_back({wait.enter_ns, 0, true});
            if (wait.complete) steps.push_back({wait.enter_ns + wait.duration_ns, 1, !wait.returned || wait.result >= 0});
        }
        for (const RuntimeBegin& begin : recording.begins) {
            steps.push_back({begin.enter_ns, 2, begin.result.value_or(0) >= 0});
        }
        std::stable_sort(steps.begin(), steps.end(), [](const Step& l, const Step& r) { return l.ns < r.ns; });
        int open_waits = 0, tokens = 0;
        bool wait_returned = false;
        for (const Step& step : steps) {
            if (step.kind == 0) {
                ++open_waits;
            } else if (step.kind == 1) {
                open_waits = std::max(0, open_waits - 1);
                if (step.ok) ++tokens;
                wait_returned = true;
            } else if (step.ok) {
                if (tokens == 0 && open_waits > 0 && wait_returned) ++plan.interlock_evidence;
                tokens = std::max(0, tokens - 1);
            }
        }
        plan.interlocked = plan.interlock_evidence >= 2;
    }
    if (plan.mode == Mode::kPassThrough) {
        // A begin before any replayed wait begins a frame waited before the cut.
        for (const PlanOp& op : plan.ops) {
            if (op.kind == AppCall::kWait) break;
            if (op.kind == AppCall::kBegin) { plan.initial_wait_token = true; break; }
        }
    }
    for (const Incident& incident : recording.incidents) {
        if (incident.ns >= cut) ++plan.incidents[incident.kind];
    }
    if (recording.records_dropped || recording.calls_untracked) {
        plan.approximate.push_back("lost records: the recorder dropped " + std::to_string(recording.records_dropped) +
            " records and left " + std::to_string(recording.calls_untracked) + " calls untracked under contention");
    }
    // Always true of a replay, whatever the trace.
    plan.approximate.push_back("runtime blocking: a runtime call lasts as long as it was recorded to, in the order "
        "the replayed layer makes its calls; what the runtime was waiting for (a vertical sync, a begin, a "
        "submission, the GPU) is not recorded" +
        std::string(plan.interlocked ? "; an off-thread wait is also held until the next submission, as the "
                                       "recording shows the runtime doing" : ""));
    if (plan.threads.size() > 1) {
        plan.approximate.push_back("application threads: which earlier call a call was waiting on is not recorded; "
            "a call is made once every call of another thread that had returned before it in the recording has "
            "returned in the replay, and no sooner after its own thread's previous call than recorded");
    }
    plan.approximate.push_back("starting state: the layer starts as Turbo's test harness sets it (a frame begun, " +
        std::string(plan.mode == Mode::kPassThrough ? "Turbo off" : "Turbo engaged with a steady cadence and its "
        "pacing mode forced") + "); the state the recorded session was in at that point is not in the trace");
    plan.approximate.push_back("time: real sleeps on the steady clock (the layer's clock cannot be set); the "
        "runtime's clock (xrConvertWin32PerformanceCounterToTimeKHR) is absent in the replay, and its relation to "
        "the trace's ns is recorded in sampled bursts only");
    return plan;
}

// Shortens a plan to its first `frames` application frames: the calls up to
// the last of those ends, and the runtime's answers recorded by the time it
// returned. What the recording reported after that is no longer expected.
inline void Truncate(Plan& plan, std::size_t frames) {
    std::size_t ends = 0, keep = plan.ops.size();
    for (std::size_t i = 0; i < plan.ops.size(); ++i) {
        if (plan.ops[i].kind == AppCall::kEnd && ++ends == frames) { keep = i + 1; break; }
    }
    if (keep == plan.ops.size()) return;
    plan.ops.resize(keep);
    plan.duration_ns = 0;
    for (const PlanOp& op : plan.ops) plan.duration_ns = std::max(plan.duration_ns, op.at_ns + op.recorded_duration_ns);
    const auto shorten = [&](auto& script) {
        const auto later = std::find_if(script.begin(), script.end(),
                                        [&](const auto& call) { return call.at_ns > plan.duration_ns; });
        script.erase(later, script.end());
    };
    shorten(plan.waits);
    shorten(plan.begins);
    shorten(plan.ends);
    plan.approximate.push_back("shortened: the replay stops after " + std::to_string(frames) + " frames; faults "
        "the recording reported later still count as recorded");
}

// --- Verdict -----------------------------------------------------------------

struct AppWaitSeen {
    std::int64_t entered_ns{0}, returned_ns{0};
    std::int64_t display_time{0};
};

// What a replay saw.
struct Observed {
    bool completed{false};
    std::string stuck; // which calls never returned
    // The scripted runtime's view of the layer's calls.
    std::uint64_t runtime_calls[3]{}; // wait, begin, end
    std::uint64_t begins_without_wait{0};
    std::uint64_t ends_without_begin{0};
    std::uint64_t max_concurrent_waits{0}, max_concurrent_ends{0};
    std::uint64_t stale_ends{0};     // a display time older than the frame begun before this one
    std::uint64_t waits_never_released{0}; // a wait behind an unbegun frame that no begin let go
    std::uint64_t waits_behind_unbegun{0};
    std::uint64_t discarded_begins{0};
    // The application's view.
    std::vector<AppWaitSeen> waits; // successful ones
    std::uint64_t app_failures[3]{}; // wait, begin, end
    std::map<std::string, std::uint64_t> incidents; // the replay's own recorder, by kind
    bool recorder_read{false};
};

struct Verdict {
    std::vector<std::string> failures, notes;
    bool Ok() const { return failures.empty(); }
};

inline Verdict Judge(const Plan& plan, const Observed& seen) {
    Verdict verdict;
    const auto count = [](std::uint64_t n, const char* what) { return std::to_string(n) + " " + what; };
    // 1. Bounded completion.
    if (!seen.completed) verdict.failures.push_back("deadlock: the replay did not complete (" + seen.stuck + ")");
    // 2. The order of the calls the runtime saw.
    if (seen.begins_without_wait) {
        verdict.failures.push_back("call order: " + count(seen.begins_without_wait, "runtime xrBeginFrame calls "
            "had no completed xrWaitFrame before them"));
    }
    if (seen.ends_without_begin) {
        verdict.failures.push_back("call order: " + count(seen.ends_without_begin, "runtime xrEndFrame calls had "
            "no begun frame to end"));
    }
    if (seen.max_concurrent_waits > 1) {
        verdict.failures.push_back("call order: " + count(seen.max_concurrent_waits, "runtime xrWaitFrame calls "
            "were in flight at once"));
    }
    if (seen.max_concurrent_ends > 1) {
        verdict.failures.push_back("call order: " + count(seen.max_concurrent_ends, "runtime xrEndFrame calls "
            "were in flight at once"));
    }
    if (seen.waits_never_released) {
        verdict.failures.push_back("call order: " + count(seen.waits_never_released, "runtime xrWaitFrame calls "
            "stayed behind a waited frame that was never begun"));
    }
    if (seen.stale_ends) {
        verdict.failures.push_back("call order: " + count(seen.stale_ends, "runtime xrEndFrame calls carried a "
            "display time older than the prediction of the frame begun before theirs"));
    }
    if (seen.waits_behind_unbegun) {
        verdict.notes.push_back(count(seen.waits_behind_unbegun, "runtime waits arrived while a waited frame was "
            "not begun yet, and were held until its begin"));
    }
    // 3. The display times handed to the application only rise. Two waits
    // that overlapped are not compared: which returned first is not known.
    {
        std::vector<AppWaitSeen> by_return = seen.waits, by_entry = seen.waits;
        std::sort(by_return.begin(), by_return.end(),
                  [](const AppWaitSeen& l, const AppWaitSeen& r) { return l.returned_ns < r.returned_ns; });
        std::sort(by_entry.begin(), by_entry.end(),
                  [](const AppWaitSeen& l, const AppWaitSeen& r) { return l.entered_ns < r.entered_ns; });
        std::size_t returned = 0;
        std::optional<std::int64_t> highest;
        std::uint64_t backwards = 0;
        for (const AppWaitSeen& wait : by_entry) {
            for (; returned < by_return.size() && by_return[returned].returned_ns <= wait.entered_ns; ++returned) {
                highest = std::max(highest.value_or(by_return[returned].display_time),
                                   by_return[returned].display_time);
            }
            if (highest && wait.display_time <= *highest) ++backwards;
        }
        if (backwards && plan.mode == Mode::kPassThrough && !plan.predictions_monotonic) {
            verdict.notes.push_back(count(backwards, "application waits returned a display time not above an "
                "earlier one, as the recorded runtime's own predictions did (Turbo off passes them through)"));
        } else if (backwards) {
            verdict.failures.push_back("display times: " + count(backwards, "application waits returned a "
                "predicted display time not above one returned before them"));
        }
    }
    // 4. Nothing reported that the recording did not report.
    for (const auto& [kind, times] : seen.incidents) {
        const auto recorded = plan.incidents.find(kind);
        if (recorded == plan.incidents.end()) {
            verdict.failures.push_back("new fault: the layer reported \"" + kind + "\" " + std::to_string(times) +
                " times; the recording has none");
        } else if (times > recorded->second) {
            verdict.notes.push_back("\"" + kind + "\" was reported " + std::to_string(times) + " times, " +
                std::to_string(recorded->second) + " in the recording");
        }
    }
    if (!seen.recorder_read) {
        verdict.failures.push_back("new fault: the replay's own flight recorder could not be read, so the layer's "
            "faults are unknown");
    }
    const std::uint64_t recorded_failures[3] = {plan.failed_app_waits + plan.failed_runtime[0], plan.failed_runtime[1],
                                                plan.failed_runtime[2]};
    for (int call = 0; call < 3; ++call) {
        if (!seen.app_failures[call]) continue;
        const std::string text = count(seen.app_failures[call], "application ") +
            Name(static_cast<AppCall>(call)) + " calls failed";
        if (recorded_failures[call] == 0) {
            verdict.failures.push_back("new fault: " + text + "; the recording has no failed " +
                Name(static_cast<AppCall>(call)));
        } else {
            verdict.notes.push_back(text + " (" + std::to_string(recorded_failures[call]) + " recorded failures)");
        }
    }
    for (int call = 0; call < 3; ++call) {
        const std::size_t scripted = call == 0 ? plan.waits.size() : call == 1 ? plan.begins.size() : plan.ends.size();
        if (seen.runtime_calls[call] != scripted) {
            verdict.notes.push_back("the runtime saw " + std::to_string(seen.runtime_calls[call]) + " " +
                Name(static_cast<AppCall>(call)) + " calls, " + std::to_string(scripted) + " in the recording; "
                "answers are matched to calls by their order, so they no longer line up frame for frame");
        }
    }
    return verdict;
}

} // namespace depthxr::turbo_replay
