#pragma once

#include <cstdint>
#include <vector>

#include "ogplay/hal/window_input.h"

namespace ogplay::frontend {

// SDL's Cocoa menu handles Control-Command-F directly. Only F11 needs event dispatch.
enum class FullscreenShortcut : std::uint8_t { none, f11, control_command_f };
[[nodiscard]] FullscreenShortcut GameFullscreenShortcut() noexcept;

enum class HostShortcut : std::uint8_t { none, toggle_hints, open_key_editor, toggle_fullscreen };

struct HostKeyDecision final {
    bool consumed{};
    HostShortcut shortcut{HostShortcut::none};
};

// Keys reserved for the host: F1, F2, Windows/Linux F11, Cmd/Win and any key pressed while Ctrl or
// Cmd/Win is held. A reserved press keeps its repeats and release on the host even when the
// modifier is let go first; keys that reached the guest keep their release there.
class HostShortcutFilter final {
public:
    [[nodiscard]] HostKeyDecision Filter(const hal::InputEvent& event);
    // Focus loss and input resets drop held host keys; the host never sees their release.
    void Reset() noexcept;

private:
    std::vector<std::int32_t> held_;
};

enum class HostTextKey : std::uint8_t { pass, consumed, enter };

// While the guest has host text input on, the host keyboard stands in for the soft keyboard: a key
// that produced host text reaches the guest only as that text, and Return or keypad Enter without
// Ctrl/Alt/Meta outside an IME composition is the soft keyboard's Enter. Such a key keeps its repeats
// and release on the host, even after text input ends. Other keys pass on to the guest.
class HostTextKeyFilter final {
public:
    // `text_follows`: the next event of the same host batch is text. SDL delivers the raw key that
    // generated host text right before the text, and drops keys an IME takes into a composition.
    [[nodiscard]] HostTextKey Filter(const hal::InputEvent& event, bool text_input, bool text_follows);
    void Reset() noexcept;

private:
    std::vector<std::int32_t> held_;
    bool text_input_{}, composing_{};
};

}  // namespace ogplay::frontend
