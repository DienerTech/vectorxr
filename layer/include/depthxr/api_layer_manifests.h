#pragma once

// Which OpenXR API layers are enabled for this process, by the names their
// manifests give them: what the loader itself reads. A layer below VectorXR
// is in the chain VectorXR is handed; one above it is not, and is found here:
// in the implicit layers' registry keys (each value names a manifest, whose
// "name" is the layer's and whose "library_path" its DLL), in
// XR_ENABLE_API_LAYERS and in the names the application asked for. A layer's
// DLL can be called anything, so its file name is never guessed from the
// layer's name.

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace depthxr {

// What a manifest says of its layer (the "api_layer" object's own strings).
struct ApiLayerManifest {
    std::string name;                // "XR_APILAYER_..."
    std::string library_path;        // as written: relative to the manifest, or absolute
    std::string disable_environment; // set to anything: the loader leaves the layer out
    std::string enable_environment;  // when given: the layer is used only while this is set
};

// Reads the "api_layer" object of a manifest's JSON text; false when there
// is none or it names no layer. Strings nested deeper (an extension's
// "name") are not the layer's.
bool ParseApiLayerManifest(std::string_view json, ApiLayerManifest& manifest);

// An implicit layer the registry lists as enabled (its value is 0), read
// from its manifest file.
struct ImplicitApiLayer {
    ApiLayerManifest manifest;
    std::wstring manifest_path;
    std::wstring library; // the DLL's full path, resolved against the manifest's folder
};

// The enabled implicit layers of HKLM and HKCU
// (SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit, this process's registry
// view). Manifests that cannot be read are left out.
std::vector<ImplicitApiLayer> EnumerateImplicitApiLayers();

// The major file version in the version resource of a DLL in this process (an
// HMODULE); 0 when it has none.
int ModuleMajorVersion(void* module);

// The names of XR_ENABLE_API_LAYERS (';'-separated on Windows).
std::vector<std::string> ExplicitApiLayerNames(std::string_view enable_api_layers);

// Whether a layer whose name `matches` is enabled for this process other
// than as a layer below VectorXR: an implicit layer whose manifest is
// enabled (not switched off by its disable variable, switched on by its
// enable variable where it has one) and whose library is loaded, or an
// explicit one named in `explicit_names` (XR_ENABLE_API_LAYERS and the
// application's own list). `loaded` says whether a DLL (full path) is in the
// process; `environment` whether a variable is set.
bool ApiLayerEnabled(const std::vector<ImplicitApiLayer>& implicit, const std::vector<std::string>& explicit_names,
                     const std::function<bool(std::string_view)>& matches,
                     const std::function<bool(const std::wstring&)>& loaded,
                     const std::function<bool(const std::string&)>& environment);

} // namespace depthxr
