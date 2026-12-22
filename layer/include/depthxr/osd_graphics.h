#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <openxr/openxr.h>

struct ID3D11Device;
namespace depthxr {
struct OsdBitmap;
struct OsdDispatch;
// Upload enqueues on the session's graphics queue. Busy never waits on the CPU.
enum class OsdUpload { Complete, Busy, Failed };
class OsdGraphics {
public:
    virtual ~OsdGraphics() = default;
    virtual const char* Name() const = 0;
    virtual std::vector<std::int64_t> Formats() const = 0;
    virtual bool Rgba(std::int64_t format) const = 0;
    virtual bool Images(XrSwapchain, const OsdDispatch&, std::string& error) = 0;
    virtual OsdUpload Upload(std::uint32_t, const OsdBitmap&, std::string& error) = 0;
    // The size of the swapchain's images: the OSD's unless set (before
    // Images) for another picture, such as Performance Crop's fill. Direct3D
    // 12 copies whole rows: four times the width must be a multiple of 256.
    void SetTextureSize(int width, int height) { texture_width_ = width; texture_height_ = height; }
    int TextureWidth() const { return texture_width_; }
    int TextureHeight() const { return texture_height_; }
    // As Upload, for the top `rows` rows of a picture of the texture's width:
    // 32-bit pixels in the swapchain format's channel order.
    virtual OsdUpload UploadRows(std::uint32_t, const std::uint32_t* pixels, int rows, std::string& error) = 0;
    // Only teardown/retry may wait for this backend's outstanding copy.
    virtual void Reset() = 0;
    // Direct3D 11: the game's device, whose immediate context Upload uses.
    virtual ID3D11Device* D3D11Device() const { return nullptr; }
  private:
    int texture_width_{960}, texture_height_{832}; // OsdBitmap's
};
std::unique_ptr<OsdGraphics> CreateOsdGraphics(const void* binding_chain, std::string& error);
// For images of another size (SetTextureSize).
std::unique_ptr<OsdGraphics> CreateOsdGraphics(const void* binding_chain, std::string& error, int width, int height);
std::unique_ptr<OsdGraphics> CreateOsdD3D11(ID3D11Device*);
}
