#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>

#include "mnm/app/flag_pack.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mnm::ui::win32 {
// Owns the Direct2D/DirectWrite factories, the optional WIC factory used for
// embedded country flags, and the window render target. UI-thread-only; all
// methods are noexcept so cleanup cannot throw across the Win32 message
// boundary.
class GraphicsResources final {
public:
    GraphicsResources() = default;
    ~GraphicsResources();
    GraphicsResources(const GraphicsResources&) = delete;
    GraphicsResources& operator=(const GraphicsResources&) = delete;

    // Creates factories. On failure releases everything created so far and
    // returns the failing HRESULT. WIC and the embedded flag bundle are
    // optional: when either is unavailable the app still runs and the UI
    // draws a neutral placeholder instead of a flag.
    HRESULT initialize() noexcept;
    // Creates or resizes the HWND render target for a client area in physical
    // pixels at the given window DPI.
    HRESULT ensure_render_target(HWND window, UINT pixel_width, UINT pixel_height, UINT dpi) noexcept;
    // Releases the HWND render target and cached device-dependent bitmaps;
    // factories stay alive.
    void release_device_resources() noexcept;
    // Releases every resource. Safe to call repeatedly.
    void release() noexcept;

    [[nodiscard]] ID2D1HwndRenderTarget* target() noexcept { return render_target_; }
    [[nodiscard]] IDWriteFactory* dwrite_factory() noexcept { return dwrite_factory_; }

    // Returns a cached flag bitmap for a two-letter country code (case
    // insensitive) or nullptr when the code is unknown or no render target or
    // flag bundle is available. The bitmap is owned by GraphicsResources and
    // released with the device resources.
    [[nodiscard]] ID2D1Bitmap* flag_bitmap(std::string_view code) noexcept;
    // Approved No2Rage primary logo bitmap, cached with the device resources.
    [[nodiscard]] ID2D1Bitmap* brand_logo_bitmap() noexcept;

private:
    HRESULT create_render_target(HWND window, UINT pixel_width, UINT pixel_height, UINT dpi) noexcept;
    void load_flag_pack() noexcept;
    void load_brand_logo_png() noexcept;
    ID2D1Bitmap* decode_png(std::span<const std::uint8_t> png) noexcept;
    ID2D1Bitmap* decode_flag(std::span<const std::uint8_t> png) noexcept;

    ID2D1Factory* d2d_factory_ = nullptr;
    IDWriteFactory* dwrite_factory_ = nullptr;
    IWICImagingFactory* wic_factory_ = nullptr;
    ID2D1HwndRenderTarget* render_target_ = nullptr;
    UINT target_dpi_ = 0;
    UINT target_pixel_width_ = 0;
    UINT target_pixel_height_ = 0;
    std::optional<FlagPack> flag_pack_;
    std::map<std::string, ID2D1Bitmap*, std::less<>> flag_cache_;
    std::vector<std::uint8_t> brand_logo_png_;
    ID2D1Bitmap* brand_logo_bitmap_ = nullptr;
};
}  // namespace mnm::ui::win32
