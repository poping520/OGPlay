#include "game_window.h"

#include "../close_dialog_style.h"
#include "ogplay/hal/clock.h"
#include "ogplay/hal/host_environment.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d2d1.h>
#include <d2d1helper.h>
#include <dwrite_3.h>
#include <wrl/client.h>

namespace ogplay::hal::windows {
namespace {

using Microsoft::WRL::ComPtr;
using namespace close_dialog;
using namespace close_dialog::desktop;

constexpr float kUnbounded = 10000.0F;
constexpr const wchar_t* kFace = L"SN Pro";
constexpr UINT_PTR kAnimationTimer = 1;

constexpr int kNoButton = -1;
constexpr int kCancelButton = 0;
constexpr int kCloseButton = 1;

void Check(const HRESULT result, const char* const operation) {
    if (FAILED(result)) throw std::runtime_error(std::string(operation) + " failed: " + std::to_string(result));
}

std::wstring Wide(const std::string_view text) {
    if (text.empty()) return {};
    const auto size =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size == 0) throw std::invalid_argument("close confirmation text is not UTF-8");
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), result.data(), size);
    return result;
}

ATOM RegisterDialogClass(const wchar_t* const name, const WNDPROC procedure, const HBRUSH background) {
    WNDCLASSEXW descriptor{};
    descriptor.cbSize = sizeof(descriptor);
    descriptor.hInstance = GetModuleHandleW(nullptr);
    descriptor.lpfnWndProc = procedure;
    descriptor.lpszClassName = name;
    descriptor.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    descriptor.hbrBackground = background;
    const auto atom = RegisterClassExW(&descriptor);
    if (atom == 0) throw std::runtime_error("Cannot register close confirmation window class");
    return atom;
}

// The executable's icon as premultiplied BGRA rows, top down, for a game without one. Empty when it cannot be read:
// that only changes the artwork, so it is no reason to deny the user the dialog.
std::vector<std::uint8_t> LoadAppIconPixels(const int size) {
    const auto icon = static_cast<HICON>(
        LoadImageW(GetModuleHandleW(nullptr), L"OGPLAY_ICON", IMAGE_ICON, size, size, LR_DEFAULTCOLOR));
    if (icon == nullptr) return {};
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(size) * static_cast<std::size_t>(size) * 4U);
    ICONINFO parts{};
    auto rows = 0;
    if (GetIconInfo(icon, &parts)) {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = size;
        info.bmiHeader.biHeight = -size;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        const auto screen = GetDC(nullptr);
        rows = GetDIBits(screen, parts.hbmColor, 0, static_cast<UINT>(size), pixels.data(), &info, DIB_RGB_COLORS);
        ReleaseDC(nullptr, screen);
        DeleteObject(parts.hbmColor);
        DeleteObject(parts.hbmMask);
    }
    DestroyIcon(icon);
    if (rows != size) return {};

    // Icons store straight alpha, Direct2D wants it premultiplied.
    auto has_alpha = false;
    for (std::size_t offset = 0; offset < pixels.size(); offset += 4U) {
        const auto alpha = static_cast<unsigned>(pixels[offset + 3U]);
        has_alpha = has_alpha || alpha != 0U;
        for (std::size_t channel = 0; channel < 3U; ++channel) {
            auto& value = pixels[offset + channel];
            value = static_cast<std::uint8_t>((static_cast<unsigned>(value) * alpha + 127U) / 255U);
        }
    }
    // Without any alpha the frame has no usable transparency and would draw as nothing.
    if (!has_alpha) return {};
    return pixels;
}

// A 32-bit picture in memory that Direct2D draws into and UpdateLayeredWindow takes.
class Canvas final {
public:
    explicit Canvas(const SIZE size) {
        device_ = CreateCompatibleDC(nullptr);
        if (device_ == nullptr) throw std::runtime_error("Cannot create close confirmation canvas");
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = size.cx;
        info.bmiHeader.biHeight = -size.cy;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        bitmap_ = CreateDIBSection(device_, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bitmap_ == nullptr) {
            DeleteDC(device_);
            throw std::runtime_error("Cannot create close confirmation picture");
        }
        previous_ = SelectObject(device_, bitmap_);
    }

    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;

    ~Canvas() {
        SelectObject(device_, previous_);
        DeleteObject(bitmap_);
        DeleteDC(device_);
    }

    [[nodiscard]] HDC Device() const noexcept { return device_; }

private:
    HDC device_{};
    HBITMAP bitmap_{};
    HGDIOBJ previous_{};
};

// The launcher-styled card (close_dialog_style.h) in a layered window with per-pixel transparency for its round
// corners and shadow, over a second layered window that dims the game. Lengths are points; `scale_` is pixels per
// point.
class CloseDialog final {
public:
    CloseDialog(const HWND owner, const CloseConfirmation& text) : owner_(owner), text_(text) {}

    CloseDialog(const CloseDialog&) = delete;
    CloseDialog& operator=(const CloseDialog&) = delete;

    ~CloseDialog() {
        // The owner must be enabled before the dialog goes, or the system activates another application.
        if (owner_disabled_) EnableWindow(owner_, TRUE);
        if (dialog_ != nullptr) DestroyWindow(dialog_);
        if (scrim_ != nullptr) DestroyWindow(scrim_);
        if (owner_disabled_) SetForegroundWindow(owner_);
    }

    [[nodiscard]] bool Run() {
        // A window closed from the taskbar may be minimized and would have nothing to centre on.
        if (IsIconic(owner_)) ShowWindow(owner_, SW_RESTORE);
        auto dpi = GetDpiForWindow(owner_);
        if (dpi == 0) dpi = USER_DEFAULT_SCREEN_DPI;
        const auto area = OwnerClientArea();
        BuildText(area, static_cast<float>(dpi) / 96.0F);
        LoadArtwork();
        CreateScrim(area);
        CreateDialogWindow(area);
        Draw();

        BOOL animated = TRUE;
        if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animated, 0) && !animated) settled_ = true;
        started_ns_ = Clock::SteadyTimestampNs();
        if (!Show()) throw std::runtime_error("Cannot show close confirmation");
        EnableWindow(owner_, FALSE);
        owner_disabled_ = true;
        if (scrim_ != nullptr) ShowWindow(scrim_, SW_SHOWNOACTIVATE);
        ShowWindow(dialog_, SW_SHOW);
        SetForegroundWindow(dialog_);
        SetFocus(dialog_);
        // Without the timer the dialog would stay at the first, transparent frame.
        if (!settled_ && SetTimer(dialog_, kAnimationTimer, USER_TIMER_MINIMUM, nullptr) == 0) {
            settled_ = true;
            if (!Show()) throw std::runtime_error("Cannot show close confirmation");
        }

        MSG message{};
        while (!done_) {
            const auto status = GetMessageW(&message, nullptr, 0, 0);
            if (status <= 0) {
                // The application is quitting: leave the request for the owner's own event loop.
                if (status == 0) PostQuitMessage(static_cast<int>(message.wParam));
                break;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (failed_) throw std::runtime_error("Cannot redraw close confirmation");
        return chose_close_;
    }

private:
    struct Text final {
        ComPtr<IDWriteTextLayout> layout;
        float width{};
        float height{};
    };

    struct Button final {
        Text label;
        D2D1_RECT_F bounds{};  // relative to the card
    };

    // The launcher's Latin face, staged with the runtime data. Older systems that cannot load a variable font from a
    // file, and a missing file, leave the collection empty: Segoe UI then stands in.
    [[nodiscard]] ComPtr<IDWriteFontCollection1> LoadFace() const {
        ComPtr<IDWriteFactory5> factory;
        ComPtr<IDWriteFontFile> file;
        ComPtr<IDWriteFontSetBuilder1> builder;
        ComPtr<IDWriteFontSet> set;
        ComPtr<IDWriteFontCollection1> fonts;
        UINT32 index{};
        BOOL found{};
        const auto path = HostExecutableDirectory() / L"data" / L"fonts" / L"sn-pro-wght.ttf";
        if (FAILED(write_factory_.As(&factory)) ||
            FAILED(factory->CreateFontFileReference(path.c_str(), nullptr, file.GetAddressOf())) ||
            FAILED(factory->CreateFontSetBuilder(builder.GetAddressOf())) || FAILED(builder->AddFontFile(file.Get())) ||
            FAILED(builder->CreateFontSet(set.GetAddressOf())) ||
            FAILED(factory->CreateFontCollectionFromFontSet(set.Get(), fonts.GetAddressOf())) ||
            FAILED(fonts->FindFamilyName(kFace, &index, &found)) || !found)
            return {};
        return fonts;
    }

    // One line, cut with an ellipsis at `room`; with `line` set, wrapped at `room` in lines of that height.
    [[nodiscard]] Text Set(const std::string_view value, const float size, const DWRITE_FONT_WEIGHT weight,
                           const float room, const float line = 0.0F) const {
        // The wording's locale makes DirectWrite fall back to that language's face for CJK (Microsoft YaHei UI for
        // zh-CN, JhengHei for zh-TW, Yu Gothic for ja, Malgun Gothic for ko).
        const auto locale = Wide(text_.language.empty() ? std::string_view("zh-CN") : text_.language);
        ComPtr<IDWriteTextFormat> format;
        Check(write_factory_->CreateTextFormat(face_ != nullptr ? kFace : L"Segoe UI", face_.Get(), weight,
                                               DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size,
                                               locale.c_str(), format.GetAddressOf()),
              "IDWriteFactory::CreateTextFormat");
        if (line > 0.0F) {
            Check(format->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, line, line * 0.74F),
                  "IDWriteTextFormat::SetLineSpacing");
        } else {
            Check(format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP), "IDWriteTextFormat::SetWordWrapping");
            ComPtr<IDWriteInlineObject> ellipsis;
            Check(write_factory_->CreateEllipsisTrimmingSign(format.Get(), ellipsis.GetAddressOf()),
                  "IDWriteFactory::CreateEllipsisTrimmingSign");
            const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            Check(format->SetTrimming(&trimming, ellipsis.Get()), "IDWriteTextFormat::SetTrimming");
        }
        const auto wide = Wide(value);
        Text text;
        Check(write_factory_->CreateTextLayout(wide.c_str(), static_cast<UINT32>(wide.size()), format.Get(), room,
                                               kUnbounded, text.layout.GetAddressOf()),
              "IDWriteFactory::CreateTextLayout");
        DWRITE_TEXT_METRICS metrics{};
        Check(text.layout->GetMetrics(&metrics), "IDWriteTextLayout::GetMetrics");
        text.width = metrics.width;
        text.height = metrics.height;
        return text;
    }

    // Sets the text and with it the card's size, for a game window of this client area at `density` pixels per point.
    void BuildText(const RECT& area, const float density) {
        Check(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory_.GetAddressOf()), "D2D1CreateFactory");
        Check(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                  reinterpret_cast<IUnknown**>(write_factory_.GetAddressOf())),
              "DWriteCreateFactory");
        face_ = LoadFace();

        const auto window_width = static_cast<float>(area.right - area.left) / density;
        const auto window_height = static_cast<float>(area.bottom - area.top) / density;
        width_ = CardWidth(window_width);
        message_ =
            Set(text_.message, kMessageSize, DWRITE_FONT_WEIGHT_SEMI_BOLD, width_ - kPadding * 2.0F, kMessageLine);
        height_ = std::ceil(CardHeight(message_.height));
        scale_ = density * CardScale(window_width, window_height, width_, height_);

        const auto text_room = width_ - kPadding * 2.0F - kHeader - kTextGap;
        title_ = Set(text_.title, kTitleSize, DWRITE_FONT_WEIGHT_EXTRA_BOLD, text_room);
        if (!text_.game_name.empty()) name_ = Set(text_.game_name, kNameSize, DWRITE_FONT_WEIGHT_BOLD, text_room);
        escape_ = Set("esc", kEscSize, DWRITE_FONT_WEIGHT_EXTRA_BOLD, kUnbounded);

        const std::array words{text_.cancel_label, text_.confirm_label};
        const std::array key_widths{kEscKeyWidth, kKeyHeight};
        const auto pill = (width_ - kPadding * 2.0F - kPillGap) / 2.0F;
        // The key badges show only where both labels leave them room.
        keyed_ = true;
        for (std::size_t index = 0; index < buttons_.size(); ++index) {
            const auto label = Set(words[index], kLabelSize, DWRITE_FONT_WEIGHT_EXTRA_BOLD, kUnbounded);
            keyed_ = keyed_ && kKeyInset + key_widths[index] + kKeyGap + label.width + kLabelInset <= pill;
        }
        const auto top = height_ - kPadding - kPillHeight;
        auto left = kPadding;
        for (std::size_t index = 0; index < buttons_.size(); ++index) {
            const auto taken = keyed_ ? kKeyInset + key_widths[index] + kKeyGap + kLabelInset : kLabelInset * 2.0F;
            buttons_[index].label = Set(words[index], kLabelSize, DWRITE_FONT_WEIGHT_EXTRA_BOLD, pill - taken);
            buttons_[index].bounds = D2D1::RectF(left, top, left + pill, top + kPillHeight);
            left += pill + kPillGap;
        }
    }

    void LoadArtwork() {
        const auto& icon = text_.icon;
        icon_inset_ = icon.rgba.empty() ? 0.0F : kIconInset;  // the application's icon has no margin of its own
        icon_side_ = static_cast<UINT32>(std::lround((kHeader + icon_inset_ * 2.0F) * scale_));
        icon_pixels_ = icon.rgba.empty() ? LoadAppIconPixels(static_cast<int>(icon_side_))
                                         : PremultipliedBgra(icon.rgba, icon.width, icon.height, icon_side_);
        glow_ = icon.rgba.empty() ? kBrandGlow : GlowColor(icon.rgba);
    }

    [[nodiscard]] RECT OwnerClientArea() const {
        RECT area{};
        POINT origin{};
        if (!GetClientRect(owner_, &area) || !ClientToScreen(owner_, &origin))
            throw std::runtime_error("Cannot locate game window");
        OffsetRect(&area, origin.x, origin.y);
        return area;
    }

    void CreateScrim(const RECT& area) {
        if (area.right <= area.left || area.bottom <= area.top) return;
        // The class keeps its brush for the life of the process.
        static const auto scrim_class =
            RegisterDialogClass(L"OGPlayDialogScrim", &DefWindowProcW,
                                CreateSolidBrush(RGB((kScrim >> 16U) & 255U, (kScrim >> 8U) & 255U, kScrim & 255U)));
        // Disabled and never activated: it only dims the game, and clicks on it do nothing.
        scrim_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, MAKEINTRESOURCEW(scrim_class),
                                 L"", WS_POPUP | WS_DISABLED, area.left, area.top, area.right - area.left,
                                 area.bottom - area.top, owner_, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (scrim_ == nullptr) throw std::runtime_error("Cannot create close confirmation backdrop");
    }

    void CreateDialogWindow(const RECT& area) {
        static const auto dialog_class = RegisterDialogClass(L"OGPlayCloseDialog", &CloseDialog::WindowProc, nullptr);
        const auto margin = std::lround(kShadowMargin * scale_);
        const auto card_width = std::lround(width_ * scale_);
        const auto card_height = std::lround(height_ * scale_);
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        if (!GetMonitorInfoW(MonitorFromWindow(owner_, MONITOR_DEFAULTTONEAREST), &monitor))
            throw std::runtime_error("Cannot query game window monitor");
        // Centred on the game, but on screen where the game's window reaches past the monitor's edge.
        const auto& work = monitor.rcWork;
        const auto left = (std::clamp)((area.left + area.right - card_width) / 2, work.left,
                                       (std::max)(work.left, work.right - card_width));
        const auto top = (std::clamp)((area.top + area.bottom - card_height) / 2, work.top,
                                      (std::max)(work.top, work.bottom - card_height));
        size_ = {card_width + margin * 2, card_height + margin * 2};
        position_ = {left - margin, top - margin};
        dialog_ = CreateWindowExW(WS_EX_LAYERED, MAKEINTRESOURCEW(dialog_class), Wide(text_.title).c_str(), WS_POPUP,
                                  position_.x, position_.y, size_.cx, size_.cy, owner_, nullptr,
                                  GetModuleHandleW(nullptr), this);
        if (dialog_ == nullptr) throw std::runtime_error("Cannot create close confirmation window");
        canvas_ = std::make_unique<Canvas>(size_);
        // Drawn in software: the card is small, rarely redrawn and must not depend on the game's graphics device.
        const auto properties = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0F, 96.0F);
        Check(factory_->CreateDCRenderTarget(&properties, target_.GetAddressOf()),
              "ID2D1Factory::CreateDCRenderTarget");
        // ClearType needs an opaque background.
        target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        Check(target_->CreateSolidColorBrush(D2D1::ColorF(kInk), brush_.GetAddressOf()),
              "ID2D1RenderTarget::CreateSolidColorBrush");
        Check(factory_->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                                      D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
                                          nullptr, 0, round_.GetAddressOf()),
              "ID2D1Factory::CreateStrokeStyle");
    }

    [[nodiscard]] ComPtr<ID2D1GradientStopCollection> Stops(const D2D1_GRADIENT_STOP* const stops,
                                                            const UINT32 count) const {
        ComPtr<ID2D1GradientStopCollection> collection;
        Check(target_->CreateGradientStopCollection(stops, count, collection.GetAddressOf()),
              "ID2D1RenderTarget::CreateGradientStopCollection");
        return collection;
    }

    void Paint(const std::uint32_t color, const float opacity = 1.0F) {
        brush_->SetColor(D2D1::ColorF(color, opacity));
    }

    void Write(const Text& text, const float x, const float y, const std::uint32_t color) {
        Paint(color);
        target_->DrawTextLayout(D2D1::Point2F(x, y), text.layout.Get(), brush_.Get());
    }

    void DrawCard() {
        for (const auto& step : ShadowSteps()) {
            Paint(0x000000, step.alpha);
            const auto shape = D2D1::RectF(-step.spread, kShadowOffset - step.spread, width_ + step.spread,
                                           height_ + kShadowOffset + step.spread);
            const auto radius = kCardRadius + step.spread;
            target_->FillRoundedRectangle(D2D1::RoundedRect(shape, radius, radius), brush_.Get());
        }
        const auto card = D2D1::RoundedRect(D2D1::RectF(0.0F, 0.0F, width_, height_), kCardRadius, kCardRadius);
        const std::array night_stops{D2D1::GradientStop(0.0F, D2D1::ColorF(kCardTop)),
                                     D2D1::GradientStop(1.0F, D2D1::ColorF(kCardBottom))};
        const auto night_colors = Stops(night_stops.data(), static_cast<UINT32>(night_stops.size()));
        ComPtr<ID2D1LinearGradientBrush> night;
        Check(target_->CreateLinearGradientBrush(
                  D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0F, 0.0F), D2D1::Point2F(0.0F, height_)),
                  night_colors.Get(), night.GetAddressOf()),
              "ID2D1RenderTarget::CreateLinearGradientBrush");
        target_->FillRoundedRectangle(card, night.Get());

        const std::array light_stops{D2D1::GradientStop(0.0F, D2D1::ColorF(glow_, kGlowAlpha)),
                                     D2D1::GradientStop(0.5F, D2D1::ColorF(glow_, kGlowMidAlpha)),
                                     D2D1::GradientStop(1.0F, D2D1::ColorF(glow_, 0.0F))};
        const auto light_colors = Stops(light_stops.data(), static_cast<UINT32>(light_stops.size()));
        const auto center = kPadding + kHeader / 2.0F;
        const auto radius = width_ * kGlowRadius;
        ComPtr<ID2D1RadialGradientBrush> light;
        Check(target_->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(D2D1::Point2F(center, center),
                                                                                     D2D1::Point2F(0.0F, 0.0F), radius,
                                                                                     radius),
                                                 light_colors.Get(), light.GetAddressOf()),
              "ID2D1RenderTarget::CreateRadialGradientBrush");
        target_->FillRoundedRectangle(card, light.Get());

        Paint(0xffffff, kEdgeAlpha);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5F, 0.5F, width_ - 0.5F, height_ - 0.5F),
                                                        kCardRadius - 0.5F, kCardRadius - 0.5F),
                                      brush_.Get(), 1.0F);
    }

    void DrawIcon() {
        if (icon_pixels_.empty()) return;
        ComPtr<ID2D1Bitmap> bitmap;
        const auto format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        Check(target_->CreateBitmap(D2D1::SizeU(icon_side_, icon_side_), icon_pixels_.data(), icon_side_ * 4U,
                                    D2D1::BitmapProperties(format), bitmap.GetAddressOf()),
              "ID2D1RenderTarget::CreateBitmap");
        const auto left = kPadding - icon_inset_;
        const auto right = kPadding + kHeader + icon_inset_;
        target_->DrawBitmap(bitmap.Get(), D2D1::RectF(left, left, right, right));
    }

    void DrawPowerSign(const float x, const float y) {
        // A ring open at the top, and the stem through the opening.
        constexpr float kRadius = 6.0F;
        constexpr float kSine = 0.57357644F;  // of 35 degrees, the half gap at the top
        constexpr float kCosine = 0.81915204F;
        ComPtr<ID2D1PathGeometry> ring;
        ComPtr<ID2D1GeometrySink> sink;
        Check(factory_->CreatePathGeometry(ring.GetAddressOf()), "ID2D1Factory::CreatePathGeometry");
        Check(ring->Open(sink.GetAddressOf()), "ID2D1PathGeometry::Open");
        const auto middle = y + 0.5F;
        sink->BeginFigure(D2D1::Point2F(x + kRadius * kSine, middle - kRadius * kCosine), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(x - kRadius * kSine, middle - kRadius * kCosine),
                                      D2D1::SizeF(kRadius, kRadius), 0.0F, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                      D2D1_ARC_SIZE_LARGE));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        Check(sink->Close(), "ID2D1GeometrySink::Close");
        target_->DrawGeometry(ring.Get(), brush_.Get(), 2.2F, round_.Get());
        target_->DrawLine(D2D1::Point2F(x, y - 7.0F), D2D1::Point2F(x, y - 0.5F), brush_.Get(), 2.2F, round_.Get());
    }

    void DrawButton(const int index) {
        const auto& button = buttons_[static_cast<std::size_t>(index)];
        const auto& box = button.bounds;
        const auto danger = index == kCloseButton;
        const auto lit = index == hover_;
        const auto ink = danger ? (lit ? kDangerInk : kInk) : kYellowInk;
        const auto key = danger ? (lit ? kDangerInk : kKey) : kYellowInk;
        const auto key_ink = danger ? (lit ? kDanger : kKeyInk) : kYellow;
        const auto radius = kPillHeight / 2.0F;
        const auto shape = D2D1::RoundedRect(box, radius, radius);
        if (danger && !lit) {
            Paint(0xffffff, kGlassAlpha);
        } else {
            Paint(danger ? kDanger : (lit ? kYellowLit : kYellow));
        }
        target_->FillRoundedRectangle(shape, brush_.Get());
        if (lit && index == pressed_) {
            Paint(0x000000, 0.14F);
            target_->FillRoundedRectangle(shape, brush_.Get());
        }
        if (ringed_ && index == focus_) {
            const auto gap = kFocusGap + 1.0F;
            Paint(kYellow);
            target_->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(box.left - gap, box.top - gap, box.right + gap, box.bottom + gap),
                                  radius + gap, radius + gap),
                brush_.Get(), 2.0F);
        }

        const auto middle = (box.top + box.bottom) / 2.0F;
        auto edge = box.left, start = edge + kLabelInset;
        if (keyed_) {
            const auto wide = danger ? kKeyHeight : kEscKeyWidth;
            const auto left = box.left + kKeyInset;
            Paint(key);
            target_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(left, middle - kKeyHeight / 2.0F, left + wide,
                                                                        middle + kKeyHeight / 2.0F),
                                                            kKeyHeight / 2.0F, kKeyHeight / 2.0F),
                                          brush_.Get());
            if (danger) {
                Paint(key_ink);
                DrawPowerSign(left + wide / 2.0F, middle);
            } else {
                Write(escape_, left + (wide - escape_.width) / 2.0F, middle - escape_.height / 2.0F - 0.5F, key_ink);
            }
            edge = left + wide;
            start = edge + kKeyGap;
        }
        // Halfway between the pill's centre and that of the room beside the badge.
        const auto center = ((box.left + box.right) / 2.0F + (edge + box.right) / 2.0F) / 2.0F;
        Write(button.label, (std::max)(start, center - button.label.width / 2.0F), middle - button.label.height / 2.0F,
              ink);
    }

    // Draws the card into the canvas.
    void Draw() {
        const RECT bounds{0, 0, size_.cx, size_.cy};
        Check(target_->BindDC(canvas_->Device(), &bounds), "ID2D1DCRenderTarget::BindDC");
        target_->BeginDraw();
        target_->Clear(D2D1::ColorF(0x000000, 0.0F));
        target_->SetTransform(
            D2D1::Matrix3x2F::Scale(scale_, scale_) *
            D2D1::Matrix3x2F::Translation(std::round(kShadowMargin * scale_), std::round(kShadowMargin * scale_)));
        DrawCard();
        DrawIcon();
        const auto text_left = kPadding + kHeader + kTextGap;
        const auto name_height = name_.layout != nullptr ? name_.height + kNameGap : 0.0F;
        const auto text_top = kPadding + (kHeader - title_.height - name_height) / 2.0F;
        Write(title_, text_left, text_top, kInk);
        if (name_.layout != nullptr) Write(name_, text_left, text_top + title_.height + kNameGap, kMuted);
        Write(message_, kPadding, kPadding + kHeader + kHeaderGap, kSoft);
        DrawButton(kCancelButton);
        DrawButton(kCloseButton);
        Check(target_->EndDraw(), "ID2D1RenderTarget::EndDraw");
    }

    // Puts the canvas on screen at this moment of the opening: both windows fade in while the card rises.
    [[nodiscard]] bool Show() noexcept {
        auto opacity = 1.0F;
        auto offset = 0.0F;
        if (!settled_) {
            const auto elapsed = static_cast<float>(Clock::SteadyTimestampNs() - started_ns_) / 1.0e9F;
            const auto left = 1.0F - (std::min)(1.0F, elapsed / kRiseSeconds);
            opacity = (std::min)(1.0F, elapsed / kFadeSeconds);
            offset = kRise * left * left * left;
            settled_ = elapsed >= (std::max)(kFadeSeconds, kRiseSeconds);
        }
        if (scrim_ != nullptr)
            SetLayeredWindowAttributes(scrim_, 0, static_cast<BYTE>(std::lround(kScrimAlpha * opacity * 255.0F)),
                                       LWA_ALPHA);
        POINT origin{};
        POINT position{position_.x, position_.y + std::lround(offset * scale_)};
        SIZE size = size_;
        BLENDFUNCTION blend{};
        blend.BlendOp = AC_SRC_OVER;
        blend.SourceConstantAlpha = static_cast<BYTE>(std::lround(opacity * 255.0F));
        blend.AlphaFormat = AC_SRC_ALPHA;
        return UpdateLayeredWindow(dialog_, nullptr, &position, &size, canvas_->Device(), &origin, 0, &blend,
                                   ULW_ALPHA) != FALSE;
    }

    void Redraw() noexcept {
        try {
            Draw();
            if (Show()) return;
        } catch (...) {
            // Reported below: never unwind through the window procedure.
        }
        // A modal dialog that no longer shows its state would trap the user; report it to the caller instead.
        failed_ = true;
        Finish(false);
    }

    void Finish(const bool chose_close) noexcept {
        chose_close_ = chose_close;
        done_ = true;
        // A close sent from outside arrives inside GetMessageW, which would otherwise keep waiting.
        PostMessageW(dialog_, WM_NULL, 0, 0);
    }

    [[nodiscard]] int ButtonAt(const LPARAM position) const noexcept {
        const auto x = static_cast<float>(static_cast<short>(LOWORD(position))) / scale_ - kShadowMargin;
        const auto y = static_cast<float>(static_cast<short>(HIWORD(position))) / scale_ - kShadowMargin;
        for (int index = kCancelButton; index <= kCloseButton; ++index) {
            const auto& box = buttons_[static_cast<std::size_t>(index)].bounds;
            if (x >= box.left && x < box.right && y >= box.top && y < box.bottom) return index;
        }
        return kNoButton;
    }

    void SetHover(const int index) noexcept {
        if (hover_ == index) return;
        hover_ = index;
        Redraw();
    }

    void SetPressed(const int index) noexcept {
        if (pressed_ == index) return;
        pressed_ = index;
        Redraw();
    }

    void SetFocusedButton(const int index) noexcept {
        focus_ = index;
        ringed_ = true;
        Redraw();
    }

    void OnKeyDown(const WPARAM key) noexcept {
        switch (key) {
        case VK_LEFT: SetFocusedButton(kCancelButton); break;
        case VK_RIGHT: SetFocusedButton(kCloseButton); break;
        case VK_TAB: SetFocusedButton(focus_ == kCloseButton ? kCancelButton : kCloseButton); break;
        case VK_RETURN:
        case VK_SPACE: Finish(focus_ == kCloseButton); break;
        case VK_ESCAPE: Finish(false); break;
        default: break;
        }
    }

    static LRESULT CALLBACK WindowProc(const HWND window, const UINT message, const WPARAM wp,
                                       const LPARAM lp) noexcept {
        if (message == WM_NCCREATE) {
            const auto* const create = reinterpret_cast<const CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* const self = reinterpret_cast<CloseDialog*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (self == nullptr || self->dialog_ != window) return DefWindowProcW(window, message, wp, lp);
        switch (message) {
        case WM_TIMER:
            if (wp != kAnimationTimer) break;
            if (!self->Show()) {
                self->failed_ = true;
                self->Finish(false);
            }
            if (self->settled_ || self->failed_) KillTimer(window, kAnimationTimer);
            return 0;
        case WM_KEYDOWN:
            // A key still held from play repeats here; only a fresh press may answer the dialog.
            if ((HIWORD(lp) & KF_REPEAT) == 0) self->OnKeyDown(wp);
            return 0;
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(self->hover_ == kNoButton ? 32512 : 32649)));
            return TRUE;
        case WM_MOUSEMOVE:
            if (!self->tracking_mouse_) {
                TRACKMOUSEEVENT track{};
                track.cbSize = sizeof(track);
                track.dwFlags = TME_LEAVE;
                track.hwndTrack = window;
                self->tracking_mouse_ = TrackMouseEvent(&track) != FALSE;
            }
            self->SetHover(self->ButtonAt(lp));
            return 0;
        case WM_MOUSELEAVE:
            self->tracking_mouse_ = false;
            self->SetHover(kNoButton);
            return 0;
        case WM_LBUTTONDOWN: {
            const auto hit = self->ButtonAt(lp);
            if (hit != kNoButton) SetCapture(window);
            self->SetPressed(hit);
            return 0;
        }
        case WM_LBUTTONUP: {
            const auto pressed = self->pressed_;
            // Before the capture goes: WM_CAPTURECHANGED arrives inside ReleaseCapture.
            self->SetPressed(kNoButton);
            if (GetCapture() == window) ReleaseCapture();
            if (pressed != kNoButton && pressed == self->ButtonAt(lp)) self->Finish(pressed == kCloseButton);
            return 0;
        }
        case WM_CAPTURECHANGED: self->SetPressed(kNoButton); return 0;
        case WM_CLOSE: self->Finish(false); return 0;  // Alt+F4 answers "keep playing", like Esc.
        case WM_NCDESTROY:
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            self->dialog_ = nullptr;
            break;
        default: break;
        }
        return DefWindowProcW(window, message, wp, lp);
    }

    HWND owner_;
    const CloseConfirmation& text_;
    HWND scrim_{};
    HWND dialog_{};
    SIZE size_{};       // of the dialog window, shadow included
    POINT position_{};  // where it rests
    float width_{};     // of the card
    float height_{};
    float scale_{1.0F};
    ComPtr<ID2D1Factory> factory_;
    ComPtr<IDWriteFactory> write_factory_;
    ComPtr<IDWriteFontCollection1> face_;
    std::unique_ptr<Canvas> canvas_;
    ComPtr<ID2D1DCRenderTarget> target_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1StrokeStyle> round_;
    std::vector<std::uint8_t> icon_pixels_;
    UINT32 icon_side_{};
    float icon_inset_{};
    std::uint32_t glow_{};
    Text title_;
    Text name_;
    Text message_;
    Text escape_;
    std::array<Button, 2> buttons_;
    int focus_{kCancelButton};  // Enter keeps the game running, so keys still pressed in play cannot close it.
    int hover_{kNoButton};
    int pressed_{kNoButton};
    std::uint64_t started_ns_{};
    bool settled_{};  // the opening animation is over
    bool keyed_{};
    bool ringed_{};  // the focus ring appears with the first key that moves it
    bool tracking_mouse_{};
    bool owner_disabled_{};
    bool done_{};
    bool failed_{};
    bool chose_close_{};
};

}  // namespace

bool ShowCloseConfirmation(void* const hwnd, const CloseConfirmation& text) {
    if (hwnd == nullptr) throw std::runtime_error("The window has no Win32 handle for a close confirmation");
    CloseDialog dialog(static_cast<HWND>(hwnd), text);
    return dialog.Run();
}

}  // namespace ogplay::hal::windows
