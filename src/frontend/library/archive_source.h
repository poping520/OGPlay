#pragma once

#include "ogplay/app/archive_import.h"

#include <filesystem>
#include <memory>

namespace ogplay::app {

// True when the ZIP has a root AndroidManifest.xml, i.e. it is an APK rather than a game archive.
[[nodiscard]] bool ZipHasRootManifest(const std::filesystem::path& path);

// A gzip-compressed tar (Titanium Backup). Only game data is read from one; it is not a game archive, so
// DetectImportSource does not name it. Listing decompresses the whole file and checks it.
[[nodiscard]] std::unique_ptr<ImportSource> OpenTarGzip(const std::filesystem::path& path,
                                                        const ImportProgress* progress = nullptr);

}  // namespace ogplay::app
