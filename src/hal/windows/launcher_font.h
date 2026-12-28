#pragma once

#include <string>
#include <string_view>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dwrite_3.h>
#include <wrl/client.h>

// DirectWrite as OGPlay's own pictures use it: the close dialog and the key hints.
namespace ogplay::hal::windows {

inline constexpr const wchar_t* kLauncherFace = L"SN Pro";

// The launcher's Latin face, staged with the runtime data. Older systems that cannot load a variable font from a
// file, and a missing file, leave the collection empty: Segoe UI then stands in.
[[nodiscard]] Microsoft::WRL::ComPtr<IDWriteFontCollection1> LoadLauncherFace(IDWriteFactory* write_factory);

// Throws std::invalid_argument for text that is not UTF-8.
[[nodiscard]] std::wstring WideText(std::string_view text);

}  // namespace ogplay::hal::windows
