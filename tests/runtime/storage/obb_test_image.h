#pragma once

#include "ogplay/runtime/vfs/vfs.h"
#include <algorithm>
#include <array>
#include <memory>
#include <string_view>
#include <vector>

namespace ogplay::test::obb {
struct Image {
    unsigned type, clusters, fat_sectors;
    std::size_t root, data;
    std::shared_ptr<std::vector<std::byte>> bytes;

    void Put(std::size_t at, std::uint32_t value, unsigned width = 4) {
        for (unsigned i = 0; i < width; ++i)
            (*bytes)[at + i] = std::byte((value >> (8 * i)) & 255);
    }

    std::size_t Cluster(unsigned c) const { return data + (c - 2) * 512; }

    void Fat(unsigned c, unsigned value) {
        const auto at = 512 + (type == 12 ? c + c / 2 : c * (type / 8));
        if (type == 12) {
            const auto old =
                std::to_integer<unsigned>((*bytes)[at]) | (std::to_integer<unsigned>((*bytes)[at + 1]) << 8);
            Put(at, c & 1 ? ((old & 15) | (value << 4)) : ((old & 0xf000) | (value & 0xfff)), 2);
        } else
            Put(at, value, type / 8);
    }

    unsigned Eoc() const { return type == 12 ? 0xfff : type == 16 ? 0xffff : 0x0fffffff; }

    void Entry(std::size_t at, std::string_view name, unsigned attr, unsigned cluster, unsigned size = 0,
               unsigned nt = 0) {
        for (std::size_t i = 0; i < 11; ++i)
            (*bytes)[at + i] = std::byte(static_cast<unsigned char>(name[i]));
        Put(at + 11, attr, 1);
        Put(at + 12, nt, 1);
        Put(at + 26, cluster & 65535, 2);
        Put(at + 20, cluster >> 16, 2);
        Put(at + 28, size);
    }

    explicit Image(unsigned bits = 12)
        : type(bits), clusters(bits == 12   ? 100
                               : bits == 16 ? 4096
                                            : 65525),
          fat_sectors(((clusters + 2) * bits + 4095) / 4096), root((1 + fat_sectors) * 512),
          data(root + (bits == 32 ? 0 : 1024)), bytes(std::make_shared<std::vector<std::byte>>(data + clusters * 512)) {
        Put(11, 512, 2);
        Put(13, 1, 1);
        Put(14, 1, 2);
        Put(16, 1, 1);
        Put(17, bits == 32 ? 0 : 32, 2);
        const auto sectors = static_cast<unsigned>(bytes->size() / 512);
        if (sectors < 65536)
            Put(19, sectors, 2);
        else
            Put(32, sectors);
        if (bits == 32) {
            Put(36, fat_sectors);
            Put(44, 2);
        } else
            Put(22, fat_sectors, 2);
        Put(510, 0xaa55, 2);
        Fat(0, Eoc());
        Fat(1, Eoc());
        Fat(2, Eoc());
        Fat(4, 6);
        Fat(6, Eoc());
        Fat(7, Eoc());
        Fat(8, Eoc());
        Fat(9, Eoc());
        Fat(10, Eoc());
        // Two LFN slots, with a surrogate pair, followed by a deliberately unrelated alias.
        constexpr std::u16string_view long_name = u"地图 Fragmented 😀.bin";
        constexpr std::string_view alias = "RANDOM~1BIN";
        unsigned checksum = 0;
        for (const auto c : alias)
            checksum = (((checksum & 1) << 7) + (checksum >> 1) + static_cast<unsigned char>(c)) & 255;
        constexpr std::array<unsigned, 13> positions{1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
        for (unsigned slot = 0; slot < 2; ++slot) {
            const auto order = 2 - slot;
            const auto at = root + slot * 32;
            Put(at, order | (slot == 0 ? 0x40 : 0), 1);
            Put(at + 11, 15, 1);
            Put(at + 13, checksum, 1);
            for (unsigned j = 0; j < 13; ++j) {
                const auto index = (order - 1) * 13 + j;
                Put(at + positions[j],
                    index < long_name.size()    ? long_name[index]
                    : index == long_name.size() ? 0
                                                : 0xffff,
                    2);
            }
        }
        Entry(root + 64, alias, 32, 4, 700);
        Entry(root + 96, "LOWER   TXT", 32, 7, 3, 24);
        Entry(root + 128, "SUBDIR     ", 16, 8);
        Entry(root + 160, "EMPTY      ", 16, 9);
        Entry(Cluster(8), ".          ", 16, 8);
        Entry(Cluster(8) + 32, "..         ", 16, bits == 32 ? 2 : 0);
        Entry(Cluster(8) + 64, "CHILD   TXT", 32, 10, 5);
        for (unsigned i = 0; i < 512; ++i)
            (*bytes)[Cluster(4) + i] = std::byte('A');
        for (unsigned i = 0; i < 512; ++i)
            (*bytes)[Cluster(6) + i] = std::byte('B');
        for (unsigned i = 0; i < 3; ++i)
            (*bytes)[Cluster(7) + i] = std::byte('x');
        for (unsigned i = 0; i < 5; ++i)
            (*bytes)[Cluster(10) + i] = std::byte('y');
    }

    std::size_t Read(std::uint64_t at, std::span<std::byte> out) const {
        if (at >= bytes->size()) return 0;
        const auto count = std::min<std::size_t>(out.size(), bytes->size() - static_cast<std::size_t>(at));
        std::copy_n(bytes->begin() + static_cast<std::ptrdiff_t>(at), count, out.begin());
        return count;
    }

    void Footer(std::string_view package = "org.example.obb") {
        const auto at = bytes->size();
        bytes->resize(at + 24 + package.size() + 8);
        Put(at, 1);
        Put(at + 4, 24);
        Put(at + 20, static_cast<unsigned>(package.size()));
        for (std::size_t i = 0; i < package.size(); ++i)
            (*bytes)[at + 24 + i] = std::byte(static_cast<unsigned char>(package[i]));
        Put(bytes->size() - 8, static_cast<unsigned>(24 + package.size()));
        Put(bytes->size() - 4, 0x01059983);
    }

    void Publish(runtime::VirtualFileSystem& vfs, std::string_view path = "/main.obb") const {
        vfs.PutReadOnlyFile(path, bytes->size(), [image = *this](std::uint64_t at, std::span<std::byte> out) {
            return image.Read(at, out);
        });
    }
};

inline constexpr std::string_view kLongName = "地图 Fragmented 😀.bin";
}  // namespace ogplay::test::obb
