#pragma once

#include <string_view>

#include "depthxr/settings.h"

namespace depthxr {

bool ExeNameMatches(std::string_view lhs, std::string_view rhs);
const RegisteredApplication* FindMatchingApplication(const ConfigDocument& config, std::string_view exe_name);
const DepthXrProfile* FindMatchingDepthXrProfile(const ConfigDocument& config, std::string_view exe_name);
DepthXrResolvedSettings ResolveDepthXrSettings(const ConfigDocument& config, std::string_view exe_name);
const QuadViewsProfile* FindMatchingQuadViewsProfile(const ConfigDocument& config, std::string_view exe_name);
QuadViewsResolvedSettings ResolveQuadViewsSettings(const ConfigDocument& config, std::string_view exe_name);
TurboResolvedSettings ResolveTurboSettings(const ConfigDocument& config, std::string_view exe_name);
const FrameGenProfile* FindMatchingFrameGenProfile(const ConfigDocument& config, std::string_view exe_name);
FrameGenResolvedSettings ResolveFrameGenSettings(const ConfigDocument& config, std::string_view exe_name);
const CropProfile* FindMatchingCropProfile(const ConfigDocument& config, std::string_view exe_name);
CropResolvedSettings ResolveCropSettings(const ConfigDocument& config, std::string_view exe_name);
const ImageProfile* FindMatchingImageProfile(const ConfigDocument& config, std::string_view exe_name);
ImageResolvedSettings ResolveImageSettings(const ConfigDocument& config, std::string_view exe_name);
const MirrorProfile* FindMatchingMirrorProfile(const ConfigDocument& config, std::string_view exe_name);
MirrorResolvedSettings ResolveMirrorSettings(const ConfigDocument& config, std::string_view exe_name);
ResolvedRuntimeConfig ResolveRuntimeConfig(const ConfigDocument& config, std::string_view exe_name);

} // namespace depthxr
