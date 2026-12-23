#include "runtime/integration/guest_kernel_config.h"

#include <stdexcept>

#include "zlib.h"

namespace ogplay::runtime {

std::vector<std::byte> CompressKernelConfig(const std::span<const std::string> options) {
    std::string text = "#\n# Automatically generated file; DO NOT EDIT.\n# Linux/arm Kernel Configuration\n#\n";
    for (const auto& option : options)
        text.append(option).push_back('\n');
    z_stream stream{};
    constexpr int gzip_window_bits = 15 + 16;
    if (deflateInit2(&stream, Z_BEST_COMPRESSION, Z_DEFLATED, gzip_window_bits, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        throw std::runtime_error("kernel config compression is unavailable");
    std::vector<std::byte> result(deflateBound(&stream, static_cast<uLong>(text.size())));
    stream.next_in = reinterpret_cast<Bytef*>(text.data());
    stream.avail_in = static_cast<uInt>(text.size());
    stream.next_out = reinterpret_cast<Bytef*>(result.data());
    stream.avail_out = static_cast<uInt>(result.size());
    const auto status = deflate(&stream, Z_FINISH);
    result.resize(stream.total_out);
    deflateEnd(&stream);
    if (status != Z_STREAM_END) throw std::runtime_error("kernel config compression failed");
    return result;
}

}  // namespace ogplay::runtime
