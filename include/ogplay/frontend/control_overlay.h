#pragma once
#include "ogplay/gles/window_presenter.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/input/control_mapper.h"

namespace ogplay::frontend {

// The wording of the key hints; the caller picks it in the UI language, whose BCP 47 tag chooses the glyph forms.
struct HintWords final {
    std::string_view language;
    std::string_view hide, key_settings, fullscreen, lock_mouse, free_mouse, no_lock_key, mode;
    std::string_view space, mouse, mouse_left, mouse_right, mouse_middle, mouse_side, wheel;
};

// What a key badge says: "J", "Space", arrows; Apple hosts show ⇧ ⌃ ⌥ where others say Shift, Ctrl, Alt.
[[nodiscard]] std::string HintLabel(const input::InputSource& source, const HintWords& words);

// The mouse lock line of a crosshair setup: its keys (none bound: empty) and whether they free or lock the mouse now.
struct PointerHint final {
    std::vector<std::string> keys;
    bool locked{};
};

// Empty without an active look.
[[nodiscard]] std::optional<PointerHint> PointerHintFor(const input::ControlMapper& mapper, const HintWords& words);

enum class ScreenCorner : std::uint8_t { top_left, top_right, bottom_left, bottom_right };

// A rectangle of frame pixels; empty when nothing fits.
struct OverlayArea final {
    std::uint32_t x{}, y{}, width{}, height{};
    bool operator==(const OverlayArea&) const = default;
};
// "60 FPS" for a measured rate (rounded), "-- FPS" before the first measurement.
[[nodiscard]] std::string FrameRateText(std::optional<double> fps);
// Where the frame-rate counter for `text` goes: a dark plate in `corner`, inset from the edges so phone corners
// and cutouts leave it readable, sized from the frame's short side like the key hints. Empty if the frame is too
// small to hold it.
[[nodiscard]] OverlayArea FrameRateArea(std::uint32_t width, std::uint32_t height, std::string_view text,
                                        ScreenCorner corner);
// Draws the counter into FrameRateArea and changes no pixel outside it.
gles::PresentationOverlay FrameRateTexture(std::uint32_t width, std::uint32_t height, std::string_view text,
                                           ScreenCorner corner, std::uint64_t generation);
void DrawFrameRate(std::span<std::uint8_t> rgba8, std::uint32_t width, std::uint32_t height, std::string_view text,
                   ScreenCorner corner);

// The F1 key hints (ADR-0134) as a transparent picture of width x height for a whole guest frame: zones, their keys,
// the host shortcuts, any non-default mode and the mouse lock line. Hints are in guest frame pixels; the picture has
// the size the frame is shown at, so text stays sharp over a small guest frame. The guest frame and MCP captures never
// carry it. The banner leaves room for a frame-rate counter in `counter`. Throws where the host cannot set text.
gles::PresentationOverlay ControlHintsTexture(std::uint32_t frame_width, std::uint32_t frame_height,
                                              std::uint32_t width, std::uint32_t height,
                                              std::span<const input::ControlHint> hints, const HintWords& words,
                                              std::string_view mode, const std::optional<PointerHint>& pointer,
                                              std::optional<ScreenCorner> counter);
// Adds the frame-rate counter to that picture.
void AddFrameRate(gles::PresentationOverlay& hints, std::string_view text, ScreenCorner corner);

// The pixels of one area kept aside, for drawing on a frame in place and putting the frame back afterwards
// (a whole-frame copy per present costs far more than the few rows the counter covers).
class SavedArea final {
public:
    void Save(std::span<const std::uint8_t> rgba8, std::uint32_t width, OverlayArea area);
    void Restore(std::span<std::uint8_t> rgba8, std::uint32_t width) const;

private:
    OverlayArea area_{};
    std::vector<std::uint8_t> pixels_;
};

}  // namespace ogplay::frontend
