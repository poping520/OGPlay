#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace ogplay::runtime::obb {

// Format-only reader: neither paths nor allocation policy depend on the VFS.
class FatImage final {
public:
    using Reader = std::function<std::size_t(std::uint64_t, std::span<std::byte>, std::stop_token)>;
    using Reserve = std::function<std::shared_ptr<const void>(std::uint64_t)>;
    static constexpr std::size_t kMaximumDepth = 64;
    static constexpr std::size_t kMaximumEntries = 1'000'000;

    struct Extent {
        std::uint64_t logical{}, physical{}, length{};
    };

    struct Entry {
        std::string path;
        bool directory{};
        std::uint64_t size{};
        std::vector<Extent> extents;
    };

    FatImage(Reader reader, std::uint64_t length, Reserve reserve);

    [[nodiscard]] const std::vector<Entry>& Entries() const { return entries_; }

    [[nodiscard]] std::uint64_t Capacity() const { return std::uint64_t(cluster_count_) * cluster_bytes_; }

    [[nodiscard]] std::uint32_t ClusterBytes() const { return cluster_bytes_; }

    [[nodiscard]] std::size_t ReadAt(std::size_t entry, std::uint64_t offset, std::span<std::byte> output,
                                     std::stop_token stop = {}) const;

private:
    void ReadExact(std::uint64_t offset, std::span<std::byte> output, std::stop_token stop = {}) const;
    std::vector<std::uint32_t> Chain(std::uint32_t cluster) const;
    std::vector<Extent> Extents(const std::vector<std::uint32_t>& chain) const;
    void Directory(std::string path, std::uint32_t cluster, std::size_t depth, bool fixed_root = false);
    Reader reader_;
    std::uint64_t length_{}, data_offset_{}, root_offset_{};
    std::uint32_t cluster_count_{}, cluster_bytes_{}, root_bytes_{}, type_{};
    std::shared_ptr<const void> reservation_;
    std::vector<std::byte> fat_;
    std::vector<Entry> entries_;
    std::vector<bool> directory_clusters_;
    std::size_t directory_slots_{};
};
}  // namespace ogplay::runtime::obb
