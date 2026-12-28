#pragma once

#include "ogplay/hal/host_environment.h"

#include <fontconfig/fontconfig.h>
#include <pango/pangocairo.h>

#include <memory>
#include <string>
#include <string_view>

// Pango as OGPlay's own pictures use it: the close dialog and the key hints.
namespace ogplay::hal::linux_text {

template <auto Function>
struct Releaser {
    void operator()(auto* object) const { Function(object); }
};

using Font = std::unique_ptr<PangoFontDescription, Releaser<pango_font_description_free>>;
using FontOptions = std::unique_ptr<cairo_font_options_t, Releaser<cairo_font_options_destroy>>;
template <typename T>
using Object = std::unique_ptr<T, Releaser<g_object_unref>>;

inline constexpr const char* kFaces = "SN Pro, Sans";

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

}  // namespace ogplay::hal::linux_text
