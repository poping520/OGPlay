#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace ogplay::runtime {

// The bytes of /proc/config.gz: a gzip stream of the .config text, one option per line.
[[nodiscard]] std::vector<std::byte> CompressKernelConfig(std::span<const std::string> options);

}  // namespace ogplay::runtime
