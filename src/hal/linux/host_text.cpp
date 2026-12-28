#include "ogplay/hal/host_text.h"
#include "typesetter.h"

#include <cmath>
#include <cstring>
#include <optional>
#include <stdexcept>

namespace ogplay::hal {

TextMask RasterizeHostText(const std::string_view text, const float size, const TextWeight weight,
                           const std::string_view language) {
    using namespace linux_text;

    // A typesetter reads the installed fonts once.
    struct Prepared {
        std::string language;
        Typesetter type;
    };

    thread_local std::optional<Prepared> prepared;
    if (!prepared || prepared->language != language) prepared.emplace(std::string(language), Typesetter(language));

    const Object<PangoLayout> layout(pango_layout_new(prepared->type.Get()));
    const Font font(pango_font_description_from_string(kFaces));
    pango_font_description_set_absolute_size(font.get(), static_cast<double>(size) * PANGO_SCALE);
    pango_font_description_set_weight(font.get(),
                                      weight == TextWeight::heavy ? PANGO_WEIGHT_ULTRABOLD : PANGO_WEIGHT_SEMIBOLD);
    pango_layout_set_font_description(layout.get(), font.get());
    pango_layout_set_single_paragraph_mode(layout.get(), TRUE);
    pango_layout_set_text(layout.get(), text.data(), static_cast<int>(text.size()));
    PangoRectangle extents;
    pango_layout_get_extents(layout.get(), nullptr, &extents);
    const auto pixels = [](const int units) { return static_cast<double>(units) / PANGO_SCALE; };
    const auto padding = static_cast<std::int32_t>(std::ceil(size * .15F)) + 1;
    TextMask mask;
    mask.origin = padding;
    mask.baseline = static_cast<std::int32_t>(std::lround(pixels(pango_layout_get_baseline(layout.get())))) + padding;
    mask.advance = static_cast<float>(pixels(extents.width));
    mask.width = static_cast<std::uint32_t>(static_cast<std::int32_t>(std::ceil(mask.advance)) + 2 * padding);
    mask.height =
        static_cast<std::uint32_t>(static_cast<std::int32_t>(std::ceil(pixels(extents.height))) + 2 * padding);

    const std::unique_ptr<cairo_surface_t, Releaser<cairo_surface_destroy>> surface(
        cairo_image_surface_create(CAIRO_FORMAT_A8, static_cast<int>(mask.width), static_cast<int>(mask.height)));
    const std::unique_ptr<cairo_t, Releaser<cairo_destroy>> context(cairo_create(surface.get()));
    prepared->type.Target(context.get());
    cairo_move_to(context.get(), padding,
                  static_cast<double>(mask.baseline) - pixels(pango_layout_get_baseline(layout.get())));
    pango_cairo_show_layout(context.get(), layout.get());
    if (const auto status = cairo_status(context.get()); status != CAIRO_STATUS_SUCCESS)
        throw std::runtime_error(std::string("Cairo host text: ") + cairo_status_to_string(status));
    cairo_surface_flush(surface.get());
    const auto* rows = cairo_image_surface_get_data(surface.get());
    const auto stride = static_cast<std::size_t>(cairo_image_surface_get_stride(surface.get()));
    mask.coverage.resize(static_cast<std::size_t>(mask.width) * mask.height);
    for (std::size_t row = 0; row < mask.height; ++row)
        std::memcpy(mask.coverage.data() + row * mask.width, rows + row * stride, mask.width);
    return mask;
}

}  // namespace ogplay::hal
