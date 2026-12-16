#include "../host_platform.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/hal/window_input.h"

#include <SDL3/SDL.h>
#include <pango/pangocairo.h>

#include <algorithm>
#include <array>
#include <memory>
#include <numbers>
#include <stdexcept>

namespace ogplay::hal {
namespace {

void Check(bool success) {
    if (!success) throw std::runtime_error(std::string("Linux close dialog: ") + SDL_GetError());
}

void Color(cairo_t* cr, unsigned rgb, double alpha = 1) {
    cairo_set_source_rgba(cr, ((rgb >> 16) & 255) / 255., ((rgb >> 8) & 255) / 255., (rgb & 255) / 255., alpha);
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

struct Label {
    std::unique_ptr<PangoLayout, decltype(&g_object_unref)> layout;
    int width{}, height{};

    Label(cairo_t* cr, std::string_view value, int size, bool bold, PangoLanguage* language, int wrap = 0)
        : layout(pango_cairo_create_layout(cr), g_object_unref) {
        pango_context_set_language(pango_layout_get_context(layout.get()), language);
        auto* font = pango_font_description_from_string("Sans");
        pango_font_description_set_absolute_size(font, size * PANGO_SCALE);
        if (bold) pango_font_description_set_weight(font, PANGO_WEIGHT_BOLD);
        pango_layout_set_font_description(layout.get(), font);
        pango_font_description_free(font);
        pango_layout_set_text(layout.get(), value.data(), static_cast<int>(value.size()));
        if (wrap) {
            pango_layout_set_width(layout.get(), wrap * PANGO_SCALE);
            pango_layout_set_wrap(layout.get(), PANGO_WRAP_WORD_CHAR);
        }
        pango_layout_get_pixel_size(layout.get(), &width, &height);
    }

    void Draw(cairo_t* cr, double x, double y, unsigned color) const {
        Color(cr, color);
        cairo_move_to(cr, x, y);
        pango_cairo_show_layout(cr, layout.get());
    }
};

using Surface = std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)>;

struct Dialog {
    const CloseConfirmation& text;
    Surface icon{
        cairo_image_surface_create_from_png((HostExecutableDirectory() / "data/branding/ogplay-cartridge.png").c_str()),
        cairo_surface_destroy};
    std::array<SDL_FRect, 2> buttons{};
    int focus{}, hover{-1}, pressed{-1};

    int Hit(float x, float y) const {
        const SDL_FPoint point{x, y};
        for (std::size_t i = 0; i < buttons.size(); ++i)
            if (SDL_PointInRectFloat(&point, &buttons[i])) return static_cast<int>(i);
        return -1;
    }

    void Paint(SDL_Renderer* renderer, int width, int height, double scale) {
        int pw{}, ph{};
        Check(SDL_GetRenderOutputSize(renderer, &pw, &ph));
        Surface image(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph), cairo_surface_destroy);
        std::unique_ptr<cairo_t, decltype(&cairo_destroy)> context(cairo_create(image.get()), cairo_destroy);
        auto* cr = context.get();
        Color(cr, 0, 140. / 255);
        cairo_paint(cr);
        // Keep the panel inside small portrait windows. Event coordinates are in window units.
        scale = std::min({scale, width / 520., height / 280.});
        cairo_scale(cr, scale * pw / width, scale * ph / height);
        auto* language = pango_language_from_string(std::string(text.language).c_str());
        Label title(cr, text.title, 20, true, language, 360), message(cr, text.message, 15, false, language, 360);
        const int content = std::max(64, title.height + 8 + message.height);
        const int h = 28 + content + 26 + 42 + 26;
        const double left = (width / scale - 500) / 2, top = (height / scale - h) / 2;
        cairo_translate(cr, left, top);
        Rounded(cr, .5, .5, 499, h - 1, 9);
        Color(cr, 0x141a2a);
        cairo_fill_preserve(cr);
        Color(cr, 0x262f45);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
        if (cairo_surface_status(icon.get()) == CAIRO_STATUS_SUCCESS) {
            cairo_save(cr);
            cairo_translate(cr, 28, 28);
            cairo_scale(cr, 64. / cairo_image_surface_get_width(icon.get()),
                        64. / cairo_image_surface_get_height(icon.get()));
            cairo_set_source_surface(cr, icon.get(), 0, 0);
            cairo_paint(cr);
            cairo_restore(cr);
        }
        const double y = 28 + (content - title.height - 8 - message.height) / 2.;
        title.Draw(cr, 112, y, 0xf2f4fa);
        message.Draw(cr, 112, y + title.height + 8, 0xc4cadb);
        int right = 472;
        for (int i : {1, 0}) {
            Label label(cr, i ? text.confirm_label : text.cancel_label, 15, true, language);
            const int w = std::max(112, label.width + 48), x = right - w, by = h - 68;
            buttons[static_cast<std::size_t>(i)] = {static_cast<float>((left + x) * scale),
                                                    static_cast<float>((top + by) * scale),
                                                    static_cast<float>(w * scale), static_cast<float>(42 * scale)};
            Rounded(cr, x, by, w, 42, 21);
            if (focus == i)
                Color(cr, hover == i && pressed != i ? 0xffd04d : 0xffc21a);
            else
                Color(cr, 0xffffff, hover == i ? (pressed == i ? .05 : .14) : .08);
            cairo_fill(cr);
            label.Draw(cr, x + (w - label.width) / 2., by + (42 - label.height) / 2., focus == i ? 0x2a2000 : 0xf2f4fa);
            right = x - 12;
        }
        if (cairo_status(cr) != CAIRO_STATUS_SUCCESS)
            throw std::runtime_error(cairo_status_to_string(cairo_status(cr)));
        cairo_surface_flush(image.get());
        std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)> texture(
            SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, pw, ph),
            SDL_DestroyTexture);
        Check(texture && SDL_SetTextureBlendMode(texture.get(), SDL_BLENDMODE_NONE) &&
              SDL_UpdateTexture(texture.get(), nullptr, cairo_image_surface_get_data(image.get()),
                                cairo_image_surface_get_stride(image.get())) &&
              SDL_RenderTexture(renderer, texture.get(), nullptr, nullptr) && SDL_RenderPresent(renderer));
    }
};
}  // namespace

bool ShowLinuxCloseDialog(SDL_Window* owner, const CloseConfirmation& text) {
    int width{}, height{};
    Check(SDL_GetWindowSize(owner, &width, &height));

    struct RestorePointer {
        SDL_Window* owner;
        bool relative;

        ~RestorePointer() {
            if (relative) SDL_SetWindowRelativeMouseMode(owner, true);
        }
    } pointer{owner, SDL_GetWindowRelativeMouseMode(owner)};

    if (pointer.relative) SDL_SetWindowRelativeMouseMode(owner, false);
    // An SDL popup is an X11 override-redirect window or a Wayland xdg_popup.
    // It follows the game without registering another top-level application.
    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> popup(
        SDL_CreatePopupWindow(owner, 0, 0, width, height,
                              SDL_WINDOW_POPUP_MENU | SDL_WINDOW_TRANSPARENT | SDL_WINDOW_HIDDEN |
                                  SDL_WINDOW_HIGH_PIXEL_DENSITY),
        SDL_DestroyWindow);
    Check(popup != nullptr);
    std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)> renderer(SDL_CreateRenderer(popup.get(), nullptr),
                                                                           SDL_DestroyRenderer);
    Check(renderer && SDL_ShowWindow(popup.get()));
    Dialog dialog{text};
    const auto id = SDL_GetWindowID(popup.get()), parent = SDL_GetWindowID(owner);
    bool dirty = true;
    for (;;) {
        if (dirty) {
            dialog.Paint(renderer.get(), width, height,
                         SDL_GetWindowDisplayScale(owner) / SDL_GetWindowPixelDensity(owner));
            dirty = false;
        }
        SDL_Event event;
        Check(SDL_WaitEvent(&event));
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
            if (event.window.windowID == id) dirty = true;
            break;
        case SDL_EVENT_KEY_DOWN:
            if (event.key.repeat) break;
            switch (event.key.key) {
            case SDLK_ESCAPE: return false;
            case SDLK_TAB:
            case SDLK_LEFT:
            case SDLK_RIGHT:
                dialog.focus ^= 1;
                dirty = true;
                break;
            case SDLK_RETURN:
            case SDLK_KP_ENTER:
            case SDLK_SPACE: return dialog.focus == 1;
            default: break;
            }
            break;
        case SDL_EVENT_WINDOW_MOUSE_LEAVE:
            if (event.window.windowID == id) {
                dialog.hover = -1;
                dirty = true;
            }
            break;
        case SDL_EVENT_MOUSE_MOTION:
            if (event.motion.windowID == id) {
                const int hit = dialog.Hit(event.motion.x, event.motion.y);
                if (hit != dialog.hover) {
                    dialog.hover = hit;
                    dirty = true;
                }
            }
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (event.button.windowID == id && event.button.button == SDL_BUTTON_LEFT) {
                const int hit = dialog.Hit(event.button.x, event.button.y);
                if (event.type == SDL_EVENT_MOUSE_BUTTON_UP && hit != -1 && hit == dialog.pressed) return hit == 1;
                dialog.pressed = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? hit : -1;
                dialog.hover = hit;
                dirty = true;
            }
            break;
        }
    }
}
}  // namespace ogplay::hal
