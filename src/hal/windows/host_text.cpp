#include "ogplay/hal/host_text.h"
#include "ogplay/hal/host_environment.h"
#include "launcher_font.h"

#include <d2d1.h>
#include <d2d1helper.h>

#include <cmath>
#include <cstddef>
#include <stdexcept>

namespace ogplay::hal {
namespace windows {

using Microsoft::WRL::ComPtr;

ComPtr<IDWriteFontCollection1> LoadLauncherFace(IDWriteFactory* const write_factory) {
    ComPtr<IDWriteFactory5> factory;
    ComPtr<IDWriteFontFile> file;
    ComPtr<IDWriteFontSetBuilder1> builder;
    ComPtr<IDWriteFontSet> set;
    ComPtr<IDWriteFontCollection1> fonts;
    UINT32 index{};
    BOOL found{};
    const auto path = HostExecutableDirectory() / L"data" / L"fonts" / L"sn-pro-wght.ttf";
    if (FAILED(write_factory->QueryInterface(IID_PPV_ARGS(factory.GetAddressOf()))) ||
        FAILED(factory->CreateFontFileReference(path.c_str(), nullptr, file.GetAddressOf())) ||
        FAILED(factory->CreateFontSetBuilder(builder.GetAddressOf())) || FAILED(builder->AddFontFile(file.Get())) ||
        FAILED(builder->CreateFontSet(set.GetAddressOf())) ||
        FAILED(factory->CreateFontCollectionFromFontSet(set.Get(), fonts.GetAddressOf())) ||
        FAILED(fonts->FindFamilyName(kLauncherFace, &index, &found)) || !found)
        return {};
    return fonts;
}

std::wstring WideText(const std::string_view text) {
    if (text.empty()) return {};
    const auto size =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size == 0) throw std::invalid_argument("host text is not UTF-8");
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), result.data(), size);
    return result;
}

namespace {

void Check(const HRESULT result, const char* const operation) {
    if (FAILED(result))
        throw std::runtime_error(std::string("host text: ") + operation + " failed: " + std::to_string(result));
}

// A top-down 32-bit picture in memory that Direct2D draws into.
class Picture final {
public:
    Picture(const LONG width, const LONG height) : device_(CreateCompatibleDC(nullptr)) {
        if (device_ == nullptr) throw std::runtime_error("host text: CreateCompatibleDC failed");
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        bitmap_ = CreateDIBSection(device_, &info, DIB_RGB_COLORS, &bits_, nullptr, 0);
        if (bitmap_ == nullptr) {
            DeleteDC(device_);
            throw std::runtime_error("host text: CreateDIBSection failed");
        }
        previous_ = SelectObject(device_, bitmap_);
    }

    Picture(const Picture&) = delete;
    Picture& operator=(const Picture&) = delete;

    ~Picture() {
        SelectObject(device_, previous_);
        DeleteObject(bitmap_);
        DeleteDC(device_);
    }

    [[nodiscard]] HDC Device() const noexcept { return device_; }

    [[nodiscard]] const std::uint8_t* Bytes() const noexcept { return static_cast<const std::uint8_t*>(bits_); }

private:
    HDC device_{};
    HBITMAP bitmap_{};
    HGDIOBJ previous_{};
    void* bits_{};
};

struct Typesetter final {
    ComPtr<ID2D1Factory> draw;
    ComPtr<IDWriteFactory> write;
    ComPtr<IDWriteFontCollection1> face;

    Typesetter() {
        Check(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, draw.GetAddressOf()), "D2D1CreateFactory");
        Check(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                  reinterpret_cast<IUnknown**>(write.GetAddressOf())),
              "DWriteCreateFactory");
        face = LoadLauncherFace(write.Get());
    }
};

}  // namespace
}  // namespace windows

TextMask RasterizeHostText(const std::string_view text, const float size, const TextWeight weight,
                           const std::string_view language) {
    using namespace windows;
    // Kept for the process: at exit the font libraries may already be gone.
    static const auto& type = *new Typesetter;
    // The locale makes DirectWrite fall back to that language's face for CJK.
    const auto locale = WideText(language);
    const auto wide = WideText(text);
    ComPtr<IDWriteTextFormat> format;
    Check(type.write->CreateTextFormat(
              type.face != nullptr ? kLauncherFace : L"Segoe UI", type.face.Get(),
              weight == TextWeight::heavy ? DWRITE_FONT_WEIGHT_EXTRA_BOLD : DWRITE_FONT_WEIGHT_SEMI_BOLD,
              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, locale.c_str(), format.GetAddressOf()),
          "CreateTextFormat");
    Check(format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP), "SetWordWrapping");
    constexpr float kUnbounded = 100000.0F;
    ComPtr<IDWriteTextLayout> layout;
    Check(type.write->CreateTextLayout(wide.c_str(), static_cast<UINT32>(wide.size()), format.Get(), kUnbounded,
                                       kUnbounded, layout.GetAddressOf()),
          "CreateTextLayout");
    DWRITE_TEXT_METRICS metrics{};
    Check(layout->GetMetrics(&metrics), "GetMetrics");
    DWRITE_LINE_METRICS line{};
    UINT32 lines{};
    Check(layout->GetLineMetrics(&line, 1, &lines), "GetLineMetrics");

    const auto padding = static_cast<std::int32_t>(std::ceil(size * 0.15F)) + 1;
    TextMask mask;
    mask.origin = padding;
    mask.baseline = static_cast<std::int32_t>(std::lround(line.baseline)) + padding;
    mask.advance = metrics.widthIncludingTrailingWhitespace;
    mask.width = static_cast<std::uint32_t>(static_cast<std::int32_t>(std::ceil(mask.advance)) + 2 * padding);
    mask.height = static_cast<std::uint32_t>(static_cast<std::int32_t>(std::ceil(line.height)) + 2 * padding);

    const Picture picture(static_cast<LONG>(mask.width), static_cast<LONG>(mask.height));
    const auto properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0F, 96.0F);
    ComPtr<ID2D1DCRenderTarget> target;
    ComPtr<ID2D1SolidColorBrush> brush;
    Check(type.draw->CreateDCRenderTarget(&properties, target.GetAddressOf()), "CreateDCRenderTarget");
    target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    Check(target->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), brush.GetAddressOf()),
          "CreateSolidColorBrush");
    const RECT bounds{0, 0, static_cast<LONG>(mask.width), static_cast<LONG>(mask.height)};
    Check(target->BindDC(picture.Device(), &bounds), "BindDC");
    target->BeginDraw();
    target->Clear(D2D1::ColorF(0x000000, 0.0F));
    target->DrawTextLayout(
        D2D1::Point2F(static_cast<float>(padding), static_cast<float>(mask.baseline) - line.baseline), layout.Get(),
        brush.Get());
    Check(target->EndDraw(), "EndDraw");
    GdiFlush();
    mask.coverage.resize(static_cast<std::size_t>(mask.width) * mask.height);
    for (std::size_t at = 0; at < mask.coverage.size(); ++at)
        mask.coverage[at] = picture.Bytes()[at * 4U + 3U];
    return mask;
}

}  // namespace ogplay::hal
