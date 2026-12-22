#include "../close_dialog_style.h"
#include "../host_platform.h"
#include "ogplay/hal/clock.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/hal/window_input.h"

#include <SDL3/SDL.h>
#include <fontconfig/fontconfig.h>
#include <pango/pangocairo.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <string>
#include <vector>

namespace ogplay::hal {
namespace {
using namespace close_dialog;
using namespace close_dialog::desktop;

void Check(bool success) {
    if (!success) throw std::runtime_error(std::string("Linux close dialog: ") + SDL_GetError());
}

struct Rgb {
    double red, green, blue;

    explicit Rgb(std::uint32_t hex)
        : red(((hex >> 16) & 255) / 255.), green(((hex >> 8) & 255) / 255.), blue((hex & 255) / 255.) {}
};

void Color(cairo_t* cr, std::uint32_t hex, double alpha = 1) {
    const Rgb color(hex);
    cairo_set_source_rgba(cr, color.red, color.green, color.blue, alpha);
}

void Stop(cairo_pattern_t* pattern, double at, std::uint32_t hex, double alpha = 1) {
    const Rgb color(hex);
    cairo_pattern_add_color_stop_rgba(pattern, at, color.red, color.green, color.blue, alpha);
}

void Rounded(cairo_t* cr, double x, double y, double w, double h, double r) {
    constexpr double quarter = std::numbers::pi / 2;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -quarter, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, quarter);
    cairo_arc(cr, x + r, y + h - r, r, quarter, 2 * quarter);
    cairo_arc(cr, x + r, y + r, r, 2 * quarter, 3 * quarter);
    cairo_close_path(cr);
}

template <auto Release>
struct Releaser {
    void operator()(auto* object) const { Release(object); }
};

using Surface = std::unique_ptr<cairo_surface_t, Releaser<cairo_surface_destroy>>;
using Context = std::unique_ptr<cairo_t, Releaser<cairo_destroy>>;
using Pattern = std::unique_ptr<cairo_pattern_t, Releaser<cairo_pattern_destroy>>;
using Font = std::unique_ptr<PangoFontDescription, Releaser<pango_font_description_free>>;
using FontOptions = std::unique_ptr<cairo_font_options_t, Releaser<cairo_font_options_destroy>>;
using Attributes = std::unique_ptr<PangoAttrList, Releaser<pango_attr_list_unref>>;
using Texture = std::unique_ptr<SDL_Texture, Releaser<SDL_DestroyTexture>>;
using Cursor = std::unique_ptr<SDL_Cursor, Releaser<SDL_DestroyCursor>>;
template <typename T>
using Object = std::unique_ptr<T, Releaser<g_object_unref>>;

// Pango over a font map of its own: the map reads the fonts once, and the launcher's Latin face (staged with the
// runtime data) must be among them. Without it, and for other scripts, the system's sans serif is used; the language
// picks the CJK glyph forms.
class Typesetter {
public:
    explicit Typesetter(std::string_view language) {
        [[maybe_unused]] static const auto added = FcConfigAppFontAddFile(
            FcConfigGetCurrent(),
            reinterpret_cast<const FcChar8*>((HostExecutableDirectory() / "data/fonts/sn-pro-wght.ttf").c_str()));
        map_.reset(pango_cairo_font_map_new());
        context_.reset(pango_font_map_create_context(map_.get()));
        pango_context_set_language(context_.get(), pango_language_from_string(std::string(language).c_str()));
        // Grey antialiasing: the popup is transparent. Unhinted, so text keeps its width at every scale.
        const FontOptions options(cairo_font_options_create());
        cairo_font_options_set_antialias(options.get(), CAIRO_ANTIALIAS_GRAY);
        cairo_font_options_set_hint_style(options.get(), CAIRO_HINT_STYLE_NONE);
        cairo_font_options_set_hint_metrics(options.get(), CAIRO_HINT_METRICS_OFF);
        pango_cairo_context_set_font_options(context_.get(), options.get());
        pango_context_set_round_glyph_positions(context_.get(), FALSE);
    }

    void Target(cairo_t* cr) const { pango_cairo_update_context(cr, context_.get()); }

    [[nodiscard]] PangoContext* Get() const { return context_.get(); }

private:
    Object<PangoFontMap> map_;
    Object<PangoContext> context_;
};

struct Label {
    Object<PangoLayout> layout;
    double width{}, height{};

    // One line, cut with an ellipsis at `room`; with `line` set, wrapped at `room` in lines of that height.
    Label(const Typesetter& type, std::string_view value, float size, PangoWeight weight, double room, float line = 0)
        : layout(pango_layout_new(type.Get())) {
        const Font font(pango_font_description_from_string("SN Pro, Sans"));
        pango_font_description_set_absolute_size(font.get(), static_cast<double>(size) * PANGO_SCALE);
        pango_font_description_set_weight(font.get(), weight);
        pango_layout_set_font_description(layout.get(), font.get());
        pango_layout_set_text(layout.get(), value.data(), static_cast<int>(value.size()));
        pango_layout_set_width(layout.get(), static_cast<int>(std::ceil(room * PANGO_SCALE)));
        if (line > 0) {
            pango_layout_set_wrap(layout.get(), PANGO_WRAP_WORD_CHAR);
            const Attributes attributes(pango_attr_list_new());
            pango_attr_list_insert(attributes.get(),
                                   pango_attr_line_height_new_absolute(static_cast<int>(line * PANGO_SCALE)));
            pango_layout_set_attributes(layout.get(), attributes.get());
        } else {
            pango_layout_set_ellipsize(layout.get(), PANGO_ELLIPSIZE_END);
        }
        PangoRectangle extents;
        pango_layout_get_extents(layout.get(), nullptr, &extents);
        width = static_cast<double>(extents.width) / PANGO_SCALE;
        height = static_cast<double>(extents.height) / PANGO_SCALE;
    }

    void Draw(cairo_t* cr, double x, double y, std::uint32_t color) const {
        Color(cr, color);
        cairo_move_to(cr, x, y);
        pango_cairo_show_layout(cr, layout.get());
    }
};

constexpr double kUnbounded = 10000;
constexpr int kCancel = 0, kConfirm = 1;

struct Dialog {
    const CloseConfirmation& text;
    Typesetter type{text.language};
    std::uint32_t glow{text.icon.rgba.empty() ? kBrandGlow : GlowColor(text.icon.rgba)};
    std::vector<std::uint8_t> icon_pixels;
    Surface icon;
    std::array<SDL_FRect, 2> buttons{};  // in window units
    Texture picture;
    int focus{kCancel}, hover{-1}, pressed{-1};
    bool ringed{};  // the focus ring appears with the first key that moves it

    int Hit(float x, float y) const {
        const SDL_FPoint point{x, y};
        for (std::size_t i = 0; i < buttons.size(); ++i)
            if (SDL_PointInRectFloat(&point, &buttons[i])) return static_cast<int>(i);
        return -1;
    }

    // `pixels` is device pixels per point.
    void DrawIcon(cairo_t* cr, double pixels) {
        if (!icon && !text.icon.rgba.empty()) {
            const auto side = static_cast<int>(std::lround(kIconSize * pixels));
            icon_pixels =
                PremultipliedBgra(text.icon.rgba, text.icon.width, text.icon.height, static_cast<std::size_t>(side));
            icon.reset(
                cairo_image_surface_create_for_data(icon_pixels.data(), CAIRO_FORMAT_ARGB32, side, side, side * 4));
        } else if (!icon) {
            icon.reset(cairo_image_surface_create_from_png(
                (HostExecutableDirectory() / "data/branding/ogplay-cartridge.png").c_str()));
        }
        if (cairo_surface_status(icon.get()) != CAIRO_STATUS_SUCCESS) return;
        // The brand mark has no margin of its own.
        const double inset = text.icon.rgba.empty() ? 0 : kIconInset;
        const double size = kHeader + inset * 2;
        cairo_save(cr);
        cairo_translate(cr, kPadding - inset, kPadding - inset);
        cairo_scale(cr, size / cairo_image_surface_get_width(icon.get()),
                    size / cairo_image_surface_get_height(icon.get()));
        cairo_set_source_surface(cr, icon.get(), 0, 0);
        cairo_paint(cr);
        cairo_restore(cr);
    }

    void DrawCard(cairo_t* cr, double w, double h) {
        for (const auto& step : ShadowSteps()) {
            const double spread = step.spread;
            Rounded(cr, -spread, kShadowOffset - spread, w + spread * 2, h + spread * 2, kCardRadius + spread);
            Color(cr, 0, step.alpha);
            cairo_fill(cr);
        }
        const Pattern night(cairo_pattern_create_linear(0, 0, 0, h));
        Stop(night.get(), 0, kCardTop);
        Stop(night.get(), 1, kCardBottom);
        const double center = kPadding + kHeader / 2;
        const Pattern light(cairo_pattern_create_radial(center, center, 0, center, center, w * kGlowRadius));
        Stop(light.get(), 0, glow, kGlowAlpha);
        Stop(light.get(), .5, glow, kGlowMidAlpha);
        Stop(light.get(), 1, glow, 0);
        Rounded(cr, 0, 0, w, h, kCardRadius);
        cairo_set_source(cr, night.get());
        cairo_fill_preserve(cr);
        cairo_set_source(cr, light.get());
        cairo_fill(cr);
        Rounded(cr, .5, .5, w - 1, h - 1, kCardRadius - .5);
        Color(cr, 0xffffff, kEdgeAlpha);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
    }

    // A launcher pill at x, y: key badge at the left where it fits, label halfway between the pill's centre and
    // that of the room beside the badge.
    void DrawPill(cairo_t* cr, int index, const Label& label, double x, double y, double w, bool keyed) const {
        const bool danger = index == kConfirm, down = pressed == index && hover == index;
        const bool lit = hover == index;
        const auto ink = danger ? (lit ? kDangerInk : kInk) : kYellowInk;
        const auto key = danger ? (lit ? kDangerInk : kKey) : kYellowInk;
        const auto key_ink = danger ? (lit ? kDanger : kKeyInk) : kYellow;
        const double middle = y + kPillHeight / 2;
        Rounded(cr, x, y, w, kPillHeight, kPillHeight / 2);
        if (danger && !lit)
            Color(cr, 0xffffff, kGlassAlpha);
        else
            Color(cr, danger ? kDanger : (lit ? kYellowLit : kYellow));
        cairo_fill_preserve(cr);
        Color(cr, 0, down ? .14 : 0);
        cairo_fill(cr);
        if (ringed && focus == index) {
            const double gap = kFocusGap + 1;
            Rounded(cr, x - gap, y - gap, w + gap * 2, kPillHeight + gap * 2, kPillHeight / 2 + gap);
            Color(cr, kYellow);
            cairo_set_line_width(cr, 2);
            cairo_stroke(cr);
        }
        double edge = x, start = edge + kLabelInset;
        if (keyed) {
            const double wide = danger ? kKeyHeight : kEscKeyWidth;
            const double center = x + kKeyInset + wide / 2;
            Rounded(cr, x + kKeyInset, middle - kKeyHeight / 2, wide, kKeyHeight, kKeyHeight / 2);
            Color(cr, key);
            cairo_fill(cr);
            if (danger) {  // power sign
                cairo_new_sub_path(cr);
                cairo_arc(cr, center, middle + .5, 6, -55 * std::numbers::pi / 180, 235 * std::numbers::pi / 180);
                cairo_move_to(cr, center, middle - 7);
                cairo_line_to(cr, center, middle - .5);
                Color(cr, key_ink);
                cairo_set_line_width(cr, 2.2);
                cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
                cairo_stroke(cr);
            } else {
                const Label esc(type, "esc", kEscSize, PANGO_WEIGHT_ULTRABOLD, kUnbounded);
                esc.Draw(cr, center - esc.width / 2, middle - esc.height / 2 - .5, key_ink);
            }
            edge = x + kKeyInset + wide;
            start = edge + kKeyGap;
        }
        const double center = (x + w / 2 + (edge + x + w) / 2) / 2;
        label.Draw(cr, std::max(start, center - label.width / 2), middle - label.height / 2, ink);
    }

    // Draws the dialog for a window of this size into `picture`; `scale` is window units per point.
    void Paint(SDL_Renderer* renderer, int width, int height, double scale) {
        int pw{}, ph{};
        Check(SDL_GetRenderOutputSize(renderer, &pw, &ph));
        const Surface image(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph));
        const Context context(cairo_create(image.get()));
        auto* cr = context.get();
        Color(cr, kScrim, kScrimAlpha);
        cairo_paint(cr);

        const auto window_width = static_cast<float>(width / scale), window_height = static_cast<float>(height / scale);
        const double w = CardWidth(window_width);
        type.Target(cr);
        const Label message(type, text.message, kMessageSize, PANGO_WEIGHT_SEMIBOLD, w - kPadding * 2, kMessageLine);
        const double h = std::ceil(CardHeight(static_cast<float>(message.height)));
        scale *= CardScale(window_width, window_height, static_cast<float>(w), static_cast<float>(h));
        const double left = (width / scale - w) / 2, top = (height / scale - h) / 2;
        cairo_scale(cr, scale * pw / width, scale * ph / height);
        cairo_translate(cr, left, top);
        type.Target(cr);
        DrawCard(cr, w, h);
        DrawIcon(cr, scale * pw / width);

        const double text_left = kPadding + kHeader + kTextGap, room = w - kPadding - text_left;
        const Label title(type, text.title, kTitleSize, PANGO_WEIGHT_ULTRABOLD, room);
        const Label name(type, text.game_name, kNameSize, PANGO_WEIGHT_BOLD, room);
        const double name_height = text.game_name.empty() ? 0 : name.height + kNameGap;
        const double text_top = kPadding + (kHeader - title.height - name_height) / 2;
        title.Draw(cr, text_left, text_top, kInk);
        if (name_height > 0) name.Draw(cr, text_left, text_top + title.height + kNameGap, kMuted);
        message.Draw(cr, kPadding, kPadding + kHeader + kHeaderGap, kSoft);

        const double pill = (w - kPadding * 2 - kPillGap) / 2, y = h - kPadding - kPillHeight;
        const std::array words{text.cancel_label, text.confirm_label};
        const std::array key_widths{kEscKeyWidth, kKeyHeight};
        bool keyed = true;
        for (std::size_t i = 0; i < words.size(); ++i) {
            const Label label(type, words[i], kLabelSize, PANGO_WEIGHT_ULTRABOLD, kUnbounded);
            keyed = keyed && kKeyInset + key_widths[i] + kKeyGap + label.width + kLabelInset <= pill;
        }
        for (std::size_t i = 0; i < words.size(); ++i) {
            const double x = kPadding + static_cast<double>(i) * (pill + kPillGap);
            const double taken = keyed ? kKeyInset + key_widths[i] + kKeyGap + kLabelInset : kLabelInset * 2;
            const Label label(type, words[i], kLabelSize, PANGO_WEIGHT_ULTRABOLD, pill - taken);
            DrawPill(cr, static_cast<int>(i), label, x, y, pill, keyed);
            buttons[i] = {static_cast<float>((left + x) * scale), static_cast<float>((top + y) * scale),
                          static_cast<float>(pill * scale), static_cast<float>(kPillHeight * scale)};
        }
        if (cairo_status(cr) != CAIRO_STATUS_SUCCESS)
            throw std::runtime_error(cairo_status_to_string(cairo_status(cr)));
        cairo_surface_flush(image.get());
        picture.reset(SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, pw, ph));
        Check(picture && SDL_SetTextureBlendMode(picture.get(), SDL_BLENDMODE_NONE) &&
              SDL_UpdateTexture(picture.get(), nullptr, cairo_image_surface_get_data(image.get()),
                                cairo_image_surface_get_stride(image.get())));
    }

    // The picture is premultiplied, so fading scales its colour and alpha alike.
    void Present(SDL_Renderer* renderer, float opacity) const {
        Check(SDL_SetTextureColorModFloat(picture.get(), opacity, opacity, opacity) &&
              SDL_SetTextureAlphaModFloat(picture.get(), opacity) &&
              SDL_RenderTexture(renderer, picture.get(), nullptr, nullptr) && SDL_RenderPresent(renderer));
    }
};
}  // namespace

bool ShowLinuxCloseDialog(SDL_Window* owner, const CloseConfirmation& text) {
    int width{}, height{};
    Check(SDL_GetWindowSize(owner, &width, &height));

    struct RestorePointer {
        SDL_Window* owner;
        bool relative;
        Cursor hand{SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER)};

        ~RestorePointer() {
            SDL_SetCursor(SDL_GetDefaultCursor());
            if (relative) SDL_SetWindowRelativeMouseMode(owner, true);
        }
    } pointer{owner, SDL_GetWindowRelativeMouseMode(owner)};

    if (pointer.relative) SDL_SetWindowRelativeMouseMode(owner, false);
    // An SDL popup is an X11 override-redirect window or a Wayland xdg_popup.
    // It follows the game without registering another top-level application.
    std::unique_ptr<SDL_Window, Releaser<SDL_DestroyWindow>> popup(SDL_CreatePopupWindow(
        owner, 0, 0, width, height,
        SDL_WINDOW_POPUP_MENU | SDL_WINDOW_TRANSPARENT | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY));
    Check(popup != nullptr);
    std::unique_ptr<SDL_Renderer, Releaser<SDL_DestroyRenderer>> renderer(SDL_CreateRenderer(popup.get(), nullptr));
    Check(renderer && SDL_ShowWindow(popup.get()));
    Dialog dialog{.text = text, .icon_pixels = {}, .icon = {}, .picture = {}};
    const auto id = SDL_GetWindowID(popup.get()), parent = SDL_GetWindowID(owner);
    const auto shown = Clock::SteadyTimestampNs();
    const auto hover = [&](int hit) {
        if (hit == dialog.hover) return;
        dialog.hover = hit;
        SDL_SetCursor(hit != -1 && pointer.hand ? pointer.hand.get() : SDL_GetDefaultCursor());
    };
    bool dirty = true, settled = false;
    for (;;) {
        const double elapsed = static_cast<double>(Clock::SteadyTimestampNs() - shown) / 1e9;
        const bool fading = elapsed < static_cast<double>(kFadeSeconds);
        if (dirty)
            dialog.Paint(renderer.get(), width, height,
                         SDL_GetWindowDisplayScale(owner) / SDL_GetWindowPixelDensity(owner));
        if (dirty || !settled) dialog.Present(renderer.get(), fading ? static_cast<float>(elapsed) / kFadeSeconds : 1);
        dirty = false;
        settled = !fading;  // the first frame after the fade is fully opaque
        SDL_Event event;
        if (fading) {
            if (!SDL_WaitEventTimeout(&event, 10)) continue;
        } else {
            Check(SDL_WaitEvent(&event));
        }
        switch (event.type) {
        case SDL_EVENT_QUIT: return true;
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            if (event.window.windowID == id || event.window.windowID == parent) return false;
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            if (event.window.windowID == id && SDL_GetKeyboardFocus() != popup.get()) return false;
            break;
        case SDL_EVENT_WINDOW_HIDDEN:
        case SDL_EVENT_WINDOW_MINIMIZED:
            if (event.window.windowID == parent) return false;
            break;
        case SDL_EVENT_WINDOW_RESIZED:
            if (event.window.windowID == parent) {
                Check(SDL_GetWindowSize(owner, &width, &height) && SDL_SetWindowSize(popup.get(), width, height));
                dirty = true;
            }
            break;
        case SDL_EVENT_WINDOW_EXPOSED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            if (event.window.windowID == id) {
                dialog.icon.reset();  // the pixel density may have changed
                dirty = true;
            }
            break;
        case SDL_EVENT_KEY_DOWN:
            if (event.key.repeat) break;
            switch (event.key.key) {
            case SDLK_ESCAPE: return false;
            case SDLK_TAB:
            case SDLK_LEFT:
            case SDLK_RIGHT:
                dialog.focus = event.key.key == SDLK_TAB    ? dialog.focus ^ 1
                               : event.key.key == SDLK_LEFT ? kCancel
                                                            : kConfirm;
                dialog.ringed = true;
                dirty = true;
                break;
            case SDLK_RETURN:
            case SDLK_KP_ENTER:
            case SDLK_SPACE: return dialog.focus == kConfirm;
            default: break;
            }
            break;
        case SDL_EVENT_WINDOW_MOUSE_LEAVE:
            if (event.window.windowID == id) {
                hover(-1);
                dirty = true;
            }
            break;
        case SDL_EVENT_MOUSE_MOTION:
            if (event.motion.windowID == id) {
                const int hit = dialog.Hit(event.motion.x, event.motion.y);
                dirty = dirty || hit != dialog.hover;
                hover(hit);
            }
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (event.button.windowID == id && event.button.button == SDL_BUTTON_LEFT) {
                const int hit = dialog.Hit(event.button.x, event.button.y);
                if (event.type == SDL_EVENT_MOUSE_BUTTON_UP && hit != -1 && hit == dialog.pressed)
                    return hit == kConfirm;
                dialog.pressed = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? hit : -1;
                hover(hit);
                dirty = true;
            }
            break;
        }
    }
}
}  // namespace ogplay::hal
