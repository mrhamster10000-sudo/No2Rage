#include "graphics_resources.hpp"

#include <d2d1helper.h>

namespace mnm::ui::win32 {
namespace {
constexpr UINT kFallbackDpi = 96;

template <class T>
void safe_release(T*& resource) noexcept {
    if (resource) {
        resource->Release();
        resource = nullptr;
    }
}
}

GraphicsResources::~GraphicsResources() {
    release();
}

HRESULT GraphicsResources::initialize() noexcept {
    if (d2d_factory_ && dwrite_factory_) return S_OK;
    release();

    HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), nullptr,
                                   reinterpret_cast<void**>(&d2d_factory_));
    if (FAILED(hr)) {
        release();
        return hr;
    }

    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                             reinterpret_cast<IUnknown**>(&dwrite_factory_));
    if (FAILED(hr)) {
        release();
        return hr;
    }
    return S_OK;
}

HRESULT GraphicsResources::ensure_render_target(HWND window, UINT pixel_width, UINT pixel_height,
                                                UINT dpi) noexcept {
    if (!d2d_factory_) return E_UNEXPECTED;
    if (pixel_width == 0 || pixel_height == 0) return S_OK;
    if (dpi == 0) dpi = kFallbackDpi;

    if (!render_target_) {
        const HRESULT hr = create_render_target(window, pixel_width, pixel_height, dpi);
        if (FAILED(hr)) return hr;
        target_dpi_ = dpi;
        target_pixel_width_ = pixel_width;
        target_pixel_height_ = pixel_height;
        return S_OK;
    }

    if (target_dpi_ != dpi) {
        const float scale = static_cast<float>(dpi);
        render_target_->SetDpi(scale, scale);
        target_dpi_ = dpi;
    }
    if (target_pixel_width_ != pixel_width || target_pixel_height_ != pixel_height) {
        const HRESULT hr = render_target_->Resize(D2D1::SizeU(pixel_width, pixel_height));
        if (FAILED(hr)) {
            release_device_resources();
            return hr;
        }
        target_pixel_width_ = pixel_width;
        target_pixel_height_ = pixel_height;
    }
    return S_OK;
}

HRESULT GraphicsResources::create_render_target(HWND window, UINT pixel_width, UINT pixel_height,
                                                UINT dpi) noexcept {
    const D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_UNKNOWN),
        static_cast<float>(dpi), static_cast<float>(dpi));
    const D2D1_HWND_RENDER_TARGET_PROPERTIES window_properties = D2D1::HwndRenderTargetProperties(
        window, D2D1::SizeU(pixel_width, pixel_height), D2D1_PRESENT_OPTIONS_NONE);
    return d2d_factory_->CreateHwndRenderTarget(&properties, &window_properties, &render_target_);
}

void GraphicsResources::release_device_resources() noexcept {
    safe_release(render_target_);
    target_dpi_ = 0;
    target_pixel_width_ = 0;
    target_pixel_height_ = 0;
}

void GraphicsResources::release() noexcept {
    release_device_resources();
    safe_release(dwrite_factory_);
    safe_release(d2d_factory_);
}
}
