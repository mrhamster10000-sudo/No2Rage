#include "graphics_resources.hpp"

#include "resource_ids.h"

#include <d2d1helper.h>
#include <objbase.h>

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
}  // namespace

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

    // Flags are cosmetic. A missing COM apartment, WIC component, or embedded
    // bundle must never prevent the dashboard from starting.
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&wic_factory_)))) {
        wic_factory_ = nullptr;
    }
    load_flag_pack();
    load_brand_logo_png();
    return S_OK;
}

void GraphicsResources::load_brand_logo_png() noexcept {
    brand_logo_png_.clear();
    const HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_BRAND_LOGO), RT_RCDATA);
    if (!resource) return;
    const DWORD size = SizeofResource(nullptr, resource);
    if (size == 0) return;
    const HGLOBAL handle = LoadResource(nullptr, resource);
    if (!handle) return;
    const void* data = LockResource(handle);
    if (!data) return;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    brand_logo_png_.assign(bytes, bytes + size);
}

void GraphicsResources::load_flag_pack() noexcept {
    flag_pack_.reset();
    const HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_FLAGS_PACK), RT_RCDATA);
    if (!resource) return;
    const DWORD size = SizeofResource(nullptr, resource);
    if (size == 0) return;
    const HGLOBAL handle = LoadResource(nullptr, resource);
    if (!handle) return;
    const void* data = LockResource(handle);
    if (!data) return;
    flag_pack_ = FlagPack::parse(std::span<const std::uint8_t>(
        static_cast<const std::uint8_t*>(data), static_cast<std::size_t>(size)));
}

ID2D1Bitmap* GraphicsResources::decode_png(std::span<const std::uint8_t> png) noexcept {
    if (!wic_factory_ || !render_target_ || png.empty()) return nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    ID2D1Bitmap* bitmap = nullptr;
    HRESULT hr = wic_factory_->CreateStream(&stream);
    if (SUCCEEDED(hr)) {
        hr = stream->InitializeFromMemory(
            const_cast<BYTE*>(reinterpret_cast<const BYTE*>(png.data())),
            static_cast<DWORD>(png.size()));
    }
    if (SUCCEEDED(hr)) {
        hr = wic_factory_->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand,
                                                   &decoder);
    }
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = wic_factory_->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr)) {
        hr = converter->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                   nullptr, 0.0, WICBitmapPaletteTypeCustom);
    }
    if (SUCCEEDED(hr)) hr = render_target_->CreateBitmapFromWicBitmap(converter, nullptr, &bitmap);
    safe_release(converter);
    safe_release(frame);
    safe_release(decoder);
    safe_release(stream);
    if (FAILED(hr)) {
        safe_release(bitmap);
        return nullptr;
    }
    return bitmap;
}

ID2D1Bitmap* GraphicsResources::decode_flag(std::span<const std::uint8_t> png) noexcept {
    return decode_png(png);
}

ID2D1Bitmap* GraphicsResources::brand_logo_bitmap() noexcept {
    if (!render_target_ || brand_logo_png_.empty()) return nullptr;
    if (!brand_logo_bitmap_) {
        brand_logo_bitmap_ = decode_png(std::span<const std::uint8_t>(
            brand_logo_png_.data(), brand_logo_png_.size()));
    }
    return brand_logo_bitmap_;
}

ID2D1Bitmap* GraphicsResources::flag_bitmap(std::string_view code) noexcept {
    if (!flag_pack_ || code.size() != 2) return nullptr;
    std::string key;
    key.reserve(2);
    for (const char c : code) {
        key.push_back(c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c);
    }
    if (key[0] < 'A' || key[0] > 'Z' || key[1] < 'A' || key[1] > 'Z') return nullptr;
    const auto cached = flag_cache_.find(key);
    if (cached != flag_cache_.end()) return cached->second;
    ID2D1Bitmap* bitmap = nullptr;
    const auto png = flag_pack_->find(key);
    if (!png.empty() && render_target_) bitmap = decode_flag(png);
    flag_cache_.emplace(std::move(key), bitmap);
    return bitmap;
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
    for (auto& entry : flag_cache_) safe_release(entry.second);
    flag_cache_.clear();
    safe_release(brand_logo_bitmap_);
    safe_release(render_target_);
    target_dpi_ = 0;
    target_pixel_width_ = 0;
    target_pixel_height_ = 0;
}

void GraphicsResources::release() noexcept {
    release_device_resources();
    brand_logo_png_.clear();
    flag_pack_.reset();
    safe_release(wic_factory_);
    safe_release(dwrite_factory_);
    safe_release(d2d_factory_);
}
}  // namespace mnm::ui::win32
