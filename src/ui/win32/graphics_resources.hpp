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

namespace mnm::ui::win32 {
// Owns the Direct2D/DirectWrite factories and the window render target.
// UI-thread-only; all methods are noexcept so cleanup cannot throw across the
// Win32 message boundary.
class GraphicsResources final {
public:
    GraphicsResources() = default;
    ~GraphicsResources();
    GraphicsResources(const GraphicsResources&) = delete;
    GraphicsResources& operator=(const GraphicsResources&) = delete;

    // Creates factories. On failure releases everything created so far and
    // returns the failing HRESULT.
    HRESULT initialize() noexcept;
    // Creates or resizes the HWND render target for a client area in physical
    // pixels at the given window DPI.
    HRESULT ensure_render_target(HWND window, UINT pixel_width, UINT pixel_height, UINT dpi) noexcept;
    // Releases the HWND render target; factories stay alive.
    void release_device_resources() noexcept;
    // Releases every resource. Safe to call repeatedly.
    void release() noexcept;

    [[nodiscard]] ID2D1HwndRenderTarget* target() noexcept { return render_target_; }
    [[nodiscard]] IDWriteFactory* dwrite_factory() noexcept { return dwrite_factory_; }

private:
    HRESULT create_render_target(HWND window, UINT pixel_width, UINT pixel_height, UINT dpi) noexcept;

    ID2D1Factory* d2d_factory_ = nullptr;
    IDWriteFactory* dwrite_factory_ = nullptr;
    ID2D1HwndRenderTarget* render_target_ = nullptr;
    UINT target_dpi_ = 0;
    UINT target_pixel_width_ = 0;
    UINT target_pixel_height_ = 0;
};
}
