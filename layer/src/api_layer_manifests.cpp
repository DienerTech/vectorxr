#include <windows.h>

#include "depthxr/api_layer_manifests.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>

namespace depthxr {
namespace {

// A JSON string starting at its opening quote; `at` ends past the closing
// one. Escapes are kept simple: \" \\ \/ and the control letters; a \u
// sequence is copied as it is (layer names and paths here are ASCII, and a
// path that is not is still compared whole).
bool ReadString(std::string_view json, std::size_t& at, std::string& out) {
    if (at >= json.size() || json[at] != '"') return false;
    out.clear();
    for (++at; at < json.size(); ++at) {
        const char c = json[at];
        if (c == '"') {
            ++at;
            return true;
        }
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (++at >= json.size()) return false;
        switch (json[at]) {
        case 'n':
            out.push_back('\n');
            break;
        case 't':
            out.push_back('\t');
            break;
        case 'r':
            out.push_back('\r');
            break;
        case 'b':
        case 'f':
            break;
        case 'u':
            out += "\\u";
            break;
        default:
            out.push_back(json[at]); // " \ /
            break;
        }
    }
    return false;
}

void SkipSpace(std::string_view json, std::size_t& at) {
    while (at < json.size() && (json[at] == ' ' || json[at] == '\t' || json[at] == '\r' || json[at] == '\n')) ++at;
}

// Past a value of any kind (strings, nested objects and arrays included).
bool SkipValue(std::string_view json, std::size_t& at) {
    SkipSpace(json, at);
    if (at >= json.size()) return false;
    if (json[at] == '"') {
        std::string ignored;
        return ReadString(json, at, ignored);
    }
    if (json[at] == '{' || json[at] == '[') {
        int depth = 0;
        while (at < json.size()) {
            const char c = json[at];
            if (c == '"') {
                std::string ignored;
                if (!ReadString(json, at, ignored)) return false;
                continue;
            }
            if (c == '{' || c == '[') ++depth;
            if (c == '}' || c == ']') --depth;
            ++at;
            if (depth == 0) return true;
        }
        return false;
    }
    while (at < json.size() && json[at] != ',' && json[at] != '}' && json[at] != ']') ++at;
    return true;
}

// The members of the object at `at` (its opening brace): each key with where
// its value starts.
bool ForEachMember(std::string_view json, std::size_t& at,
                   const std::function<bool(const std::string& key, std::size_t& value)>& member) {
    SkipSpace(json, at);
    if (at >= json.size() || json[at] != '{') return false;
    ++at;
    for (;;) {
        SkipSpace(json, at);
        if (at >= json.size()) return false;
        if (json[at] == '}') {
            ++at;
            return true;
        }
        if (json[at] == ',') {
            ++at;
            continue;
        }
        std::string key;
        if (!ReadString(json, at, key)) return false;
        SkipSpace(json, at);
        if (at >= json.size() || json[at] != ':') return false;
        ++at;
        SkipSpace(json, at);
        if (!member(key, at)) return false;
    }
}

std::wstring Widen(const std::string& text) {
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(length > 0 ? length : 0), L'\0');
    if (length > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

bool ReadFile(const std::wstring& path, std::string& text) {
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"rb") != 0 || !file) return false;
    char buffer[4096];
    std::size_t read = 0;
    // A manifest is a few hundred bytes; anything huge is not one.
    while ((read = fread(buffer, 1, sizeof(buffer), file)) > 0 && text.size() < (1u << 20)) text.append(buffer, read);
    fclose(file);
    return true;
}

void AddImplicitLayers(HKEY root, std::vector<ImplicitApiLayer>& layers) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return;
    }
    for (DWORD index = 0;; ++index) {
        wchar_t name[1024];
        DWORD name_length = static_cast<DWORD>(std::size(name));
        DWORD type = 0;
        DWORD value = 1;
        DWORD value_size = sizeof(value);
        const LSTATUS status =
            RegEnumValueW(key, index, name, &name_length, nullptr, &type, reinterpret_cast<BYTE*>(&value), &value_size);
        if (status == ERROR_NO_MORE_ITEMS) break;
        if (status != ERROR_SUCCESS && status != ERROR_MORE_DATA) break;
        // The value's name is the manifest's path; 0 means enabled.
        if (status != ERROR_SUCCESS || type != REG_DWORD || value != 0) continue;
        ImplicitApiLayer layer;
        layer.manifest_path.assign(name, name_length);
        std::string text;
        if (!ReadFile(layer.manifest_path, text) || !ParseApiLayerManifest(text, layer.manifest)) continue;
        try {
            std::filesystem::path library(Widen(layer.manifest.library_path));
            if (library.is_relative()) {
                library = std::filesystem::path(layer.manifest_path).parent_path() / library;
            }
            std::error_code ignored;
            const std::filesystem::path resolved = std::filesystem::weakly_canonical(library, ignored);
            layer.library = (ignored ? library.lexically_normal() : resolved).wstring();
        } catch (...) {
            continue;
        }
        layers.push_back(std::move(layer));
    }
    RegCloseKey(key);
}

} // namespace

bool ParseApiLayerManifest(std::string_view json, ApiLayerManifest& manifest) {
    manifest = {};
    std::size_t at = 0;
    bool found = false;
    const bool parsed = ForEachMember(json, at, [&](const std::string& key, std::size_t& value) {
        if (key != "api_layer") return SkipValue(json, value);
        found = true;
        return ForEachMember(json, value, [&](const std::string& member, std::size_t& inner) {
            std::string* target = member == "name"                  ? &manifest.name
                                  : member == "library_path"        ? &manifest.library_path
                                  : member == "disable_environment" ? &manifest.disable_environment
                                  : member == "enable_environment"  ? &manifest.enable_environment
                                                                    : nullptr;
            if (target && inner < json.size() && json[inner] == '"') return ReadString(json, inner, *target);
            return SkipValue(json, inner);
        });
    });
    return parsed && found && !manifest.name.empty();
}

std::vector<ImplicitApiLayer> EnumerateImplicitApiLayers() {
    std::vector<ImplicitApiLayer> layers;
    AddImplicitLayers(HKEY_LOCAL_MACHINE, layers);
    AddImplicitLayers(HKEY_CURRENT_USER, layers);
    return layers;
}

int ModuleMajorVersion(void* module) {
    if (!module) return 0;
    const HMODULE handle = static_cast<HMODULE>(module);
    const HRSRC found = FindResourceW(handle, MAKEINTRESOURCEW(VS_VERSION_INFO),
                                        reinterpret_cast<LPCWSTR>(RT_VERSION));
    const HGLOBAL loaded = found ? LoadResource(handle, found) : nullptr;
    const auto* bytes = static_cast<const unsigned char*>(loaded ? LockResource(loaded) : nullptr);
    // VS_VERSIONINFO: three WORDs and its name, L"VS_VERSION_INFO" with the
    // terminator, then the fixed part on a DWORD boundary.
    constexpr std::size_t kFixed = (3 * sizeof(WORD) + sizeof(L"VS_VERSION_INFO") + 3) / 4 * 4;
    if (!bytes || SizeofResource(handle, found) < kFixed + sizeof(VS_FIXEDFILEINFO)) return 0;
    VS_FIXEDFILEINFO fixed{};
    std::memcpy(&fixed, bytes + kFixed, sizeof(fixed));
    return fixed.dwSignature == VS_FFI_SIGNATURE ? static_cast<int>(HIWORD(fixed.dwFileVersionMS)) : 0;
}

std::vector<std::string> ExplicitApiLayerNames(std::string_view enable_api_layers) {
    std::vector<std::string> names;
    std::size_t start = 0;
    while (start <= enable_api_layers.size()) {
        std::size_t end = enable_api_layers.find_first_of(";:", start);
        if (end == std::string_view::npos) end = enable_api_layers.size();
        std::string_view name = enable_api_layers.substr(start, end - start);
        while (!name.empty() && name.front() == ' ') name.remove_prefix(1);
        while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
        if (!name.empty()) names.emplace_back(name);
        start = end + 1;
    }
    return names;
}

bool ApiLayerEnabled(const std::vector<ImplicitApiLayer>& implicit, const std::vector<std::string>& explicit_names,
                     const std::function<bool(std::string_view)>& matches,
                     const std::function<bool(const std::wstring&)>& loaded,
                     const std::function<bool(const std::string&)>& environment) {
    for (const ImplicitApiLayer& layer : implicit) {
        if (!matches(layer.manifest.name)) continue;
        if (!layer.manifest.disable_environment.empty() && environment(layer.manifest.disable_environment)) continue;
        if (!layer.manifest.enable_environment.empty() && !environment(layer.manifest.enable_environment)) continue;
        // Registered and switched on is not loaded: a library the loader
        // could not load is not in the chain.
        if (loaded(layer.library)) return true;
    }
    for (const std::string& name : explicit_names) {
        if (matches(name)) return true;
    }
    return false;
}

} // namespace depthxr
