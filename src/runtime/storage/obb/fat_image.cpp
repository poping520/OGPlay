#include "fat_image.h"

#include <algorithm>
#include <array>
#include <bit>
#include <set>
#include <stdexcept>
#include <unordered_set>

namespace ogplay::runtime::obb {
namespace {
[[noreturn]] void Bad(std::string_view reason) {
    throw std::runtime_error("FAT image: " + std::string(reason));
}

std::uint32_t U8(std::span<const std::byte> b, std::size_t p) {
    return std::to_integer<std::uint32_t>(b[p]);
}

std::uint32_t U16(std::span<const std::byte> b, std::size_t p) {
    return U8(b, p) | (U8(b, p + 1) << 8);
}

std::uint32_t U32(std::span<const std::byte> b, std::size_t p) {
    return U16(b, p) | (U16(b, p + 2) << 16);
}

char Lower(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

std::string Fold(std::string name) {
    for (auto& c : name)
        c = Lower(c);
    return name;
}

void Utf8(std::string& out, std::uint32_t c) {
    if (c < 0x80)
        out.push_back(static_cast<char>(c));
    else if (c < 0x800) {
        out.push_back(static_cast<char>(0xc0 | (c >> 6)));
        out.push_back(static_cast<char>(0x80 | (c & 63)));
    } else if (c < 0x10000) {
        out.push_back(static_cast<char>(0xe0 | (c >> 12)));
        out.push_back(static_cast<char>(0x80 | ((c >> 6) & 63)));
        out.push_back(static_cast<char>(0x80 | (c & 63)));
    } else {
        out.push_back(static_cast<char>(0xf0 | (c >> 18)));
        out.push_back(static_cast<char>(0x80 | ((c >> 12) & 63)));
        out.push_back(static_cast<char>(0x80 | ((c >> 6) & 63)));
        out.push_back(static_cast<char>(0x80 | (c & 63)));
    }
}

std::string LongName(const std::u16string& units) {
    std::string out;
    std::size_t count = 0;
    for (std::size_t i = 0; i < units.size(); ++i) {
        auto c = static_cast<std::uint32_t>(units[i]);
        // Linux vfat stops at the first NUL and ignores the padding after it.
        if (c == 0) break;
        if (++count > 255 || c == 0xffff) return {};
        if (c >= 0xd800 && c <= 0xdbff) {
            if (i + 1 >= units.size() || units[i + 1] < 0xdc00 || units[i + 1] > 0xdfff) return {};
            c = 0x10000 + ((c - 0xd800) << 10) + (units[++i] - 0xdc00);
            ++count;
        } else if (c >= 0xdc00 && c <= 0xdfff)
            return {};
        Utf8(out, c);
    }
    return out;
}

std::string ShortName(std::span<const std::byte> entry) {
    std::string name;
    for (const auto& [start, length, lower] : {std::array<unsigned, 3>{0, 8, 8}, {8, 3, 16}}) {
        std::string part;
        for (std::size_t i = start; i < start + length; ++i) {
            auto c = U8(entry, i);
            if (i == 0 && c == 5) c = 0xe5;
            if (c == 32) break;
            if (U8(entry, 12) & lower) c = static_cast<unsigned char>(Lower(static_cast<char>(c)));
            // API19 vfat defaults to OEM CP437 when no LFN is valid.
            static constexpr std::u16string_view cp437 = u"ÇüéâäàåçêëèïîìÄÅÉæÆôöòûùÿÖÜ¢£¥₧ƒáíóúñÑªº¿⌐¬½¼¡«»"
                                                         u"░▒▓│┤╡╢╖╕╣║╗╝╜╛┐└┴┬├─┼╞╟╚╔╩╦╠═╬╧╨╤╥╙╘╒╓╫╪┘┌█▄▌▐▀"
                                                         u"αßΓπΣσµτΦΘΩδ∞φε∩≡±≥≤⌠⌡÷≈°∙·√ⁿ²■ ";
            Utf8(part, c < 128 ? c : cp437[c - 128]);
        }
        if (start == 8 && !part.empty()) name += '.';
        name += part;
    }
    return name;
}

std::uint32_t Checksum(std::span<const std::byte> entry) {
    std::uint32_t sum = 0;
    for (std::size_t i = 0; i < 11; ++i)
        sum = (((sum & 1) << 7) + (sum >> 1) + U8(entry, i)) & 255;
    return sum;
}

void CheckName(std::string_view name) {
    if (name.empty() || name == "." || name == ".." || name.size() > 255) Bad("invalid filename");
    for (const auto c : name)
        if (static_cast<unsigned char>(c) < 32 || c == '/' || c == '\\') Bad("invalid filename component");
}
}  // namespace

FatImage::FatImage(Reader reader, std::uint64_t length, Reserve reserve) : reader_(std::move(reader)), length_(length) {
    std::array<std::byte, 512> b{};
    ReadExact(0, b);
    const auto sector = U16(b, 11), spc = U8(b, 13), reserved = U16(b, 14), fats = U8(b, 16), roots = U16(b, 17);
    const auto sectors = U16(b, 19) ? U16(b, 19) : U32(b, 32);
    const auto fat_sectors = U16(b, 22) ? U16(b, 22) : U32(b, 36);
    if (U16(b, 510) != 0xaa55 || sector < 512 || sector > 4096 || !std::has_single_bit(sector) ||
        !std::has_single_bit(spc) || spc > 128 || reserved == 0 || fats == 0 || fats > 2 || fat_sectors == 0 ||
        sectors == 0)
        Bad("invalid BPB");
    const auto root_sectors = (std::uint64_t(roots) * 32 + sector - 1) / sector;
    const auto overhead = reserved + std::uint64_t(fats) * fat_sectors + root_sectors;
    if (overhead >= sectors || std::uint64_t(sectors) * sector > length_) Bad("volume exceeds image bounds");
    cluster_count_ = static_cast<std::uint32_t>((sectors - overhead) / spc);
    type_ = cluster_count_ < 4085 ? 12 : cluster_count_ < 65525 ? 16 : 32;
    if (cluster_count_ == 0 || cluster_count_ >= 0x0ffffff5) Bad("invalid cluster count");
    if ((type_ == 32 && (roots != 0 || U16(b, 22) != 0 || U16(b, 42) != 0)) ||
        (type_ != 32 && (roots == 0 || U16(b, 22) == 0)))
        Bad("inconsistent FAT type and BPB");
    cluster_bytes_ = sector * spc;
    data_offset_ = overhead * sector;
    root_offset_ = (reserved + std::uint64_t(fats) * fat_sectors) * sector;
    root_bytes_ = roots * 32;
    const auto fat_bytes = std::uint64_t(fat_sectors) * sector;
    const auto required = ((std::uint64_t(cluster_count_) + 2) * type_ + 7) / 8;
    if (required > fat_bytes) Bad("FAT too short for data clusters");
    auto active = 0U;
    if (type_ == 32 && (U16(b, 40) & 0x80)) {
        active = U16(b, 40) & 15;
        if (active >= fats) Bad("invalid active FAT");
    }
    // Reserve before either FAT or the directory-cycle bitmap is allocated.
    reservation_ = reserve(fat_bytes + (std::uint64_t(cluster_count_) + 7) / 8 + 16);
    fat_.resize(static_cast<std::size_t>(fat_bytes));
    ReadExact((reserved + std::uint64_t(active) * fat_sectors) * sector, fat_);
    directory_clusters_.resize(std::size_t(cluster_count_) + 2);
    Directory({}, type_ == 32 ? U32(b, 44) & 0x0fffffff : 0, 0, type_ != 32);
}

void FatImage::ReadExact(std::uint64_t offset, std::span<std::byte> output, std::stop_token stop) const {
    if (offset > length_ || output.size() > length_ - offset) Bad("read outside image");
    if (reader_(offset, output, stop) != output.size()) Bad("short image read");
}

std::vector<std::uint32_t> FatImage::Chain(std::uint32_t c) const {
    std::vector<std::uint32_t> chain;
    std::unordered_set<std::uint32_t> seen;
    const auto eoc = type_ == 12 ? 0xff8U : type_ == 16 ? 0xfff8U : 0x0ffffff8U;
    const auto reserved = type_ == 12 ? 0xff0U : type_ == 16 ? 0xfff0U : 0x0ffffff0U;
    for (;;) {
        if (c < 2 || c >= cluster_count_ + 2 || c >= reserved) Bad("cluster number out of range or reserved");
        if (!seen.insert(c).second) Bad("cluster chain cycle");
        chain.push_back(c);
        if (type_ == 12) {
            const auto v = U16(fat_, c + c / 2);
            c = (c & 1) ? v >> 4 : v & 0xfff;
        } else
            c = type_ == 16 ? U16(fat_, std::size_t(c) * 2) : U32(fat_, std::size_t(c) * 4) & 0x0fffffff;
        if (c >= eoc) break;
    }
    return chain;
}

std::vector<FatImage::Extent> FatImage::Extents(const std::vector<std::uint32_t>& chain) const {
    std::vector<Extent> runs;
    std::uint64_t logical = 0;
    for (const auto c : chain) {
        const auto physical = data_offset_ + std::uint64_t(c - 2) * cluster_bytes_;
        if (!runs.empty() && runs.back().physical + runs.back().length == physical)
            runs.back().length += cluster_bytes_;
        else
            runs.push_back({logical, physical, cluster_bytes_});
        logical += cluster_bytes_;
    }
    return runs;
}

void FatImage::Directory(std::string path, std::uint32_t cluster, std::size_t depth, bool fixed_root) {
    if (depth > kMaximumDepth) Bad("directory depth limit exceeded");
    std::vector<Extent> runs;
    if (fixed_root)
        runs.push_back({0, root_offset_, root_bytes_});
    else {
        const auto chain = Chain(cluster);
        for (const auto c : chain) {
            if (directory_clusters_[c]) Bad("directory cycle or shared directory cluster");
            directory_clusters_[c] = true;
        }
        runs = Extents(chain);
    }

    struct Child {
        std::string path;
        std::uint32_t cluster;
    };

    std::vector<Child> children;
    std::set<std::string> names;
    std::u16string lfn;
    std::uint32_t expected = 0, checksum = 0;
    bool end = false;
    // One cluster-sized buffer also bounds reads of fixed FAT12/16 roots.
    std::vector<std::byte> block(cluster_bytes_);
    for (const auto& run : runs) {
        for (std::uint64_t pos = 0; pos < run.length && !end; pos += block.size()) {
            auto bytes = std::span(block).first(
                static_cast<std::size_t>(std::min<std::uint64_t>(block.size(), run.length - pos)));
            ReadExact(run.physical + pos, bytes);
            for (std::size_t i = 0; i < bytes.size(); i += 32) {
                if (++directory_slots_ > kMaximumEntries) Bad("directory entry limit exceeded");
                const auto e = bytes.subspan(i, 32);
                const auto first = U8(e, 0), attr = U8(e, 11);
                if (first == 0) {
                    end = true;
                    break;
                }
                if (first == 0xe5) {
                    expected = 0;
                    lfn.clear();
                    continue;
                }
                if (attr == 15) {
                    const auto ordinal = first & 31;
                    if (first & 0x40) {
                        expected = ordinal;
                        checksum = U8(e, 13);
                        lfn.assign(ordinal <= 20 ? ordinal * 13 : 0, u'\xffff');
                    }
                    if (ordinal == 0 || ordinal > 20 || (first & 0xa0) || expected != ordinal ||
                        checksum != U8(e, 13) || U8(e, 12) != 0 || U16(e, 26) != 0) {
                        expected = 0;
                        lfn.clear();
                        continue;
                    }
                    constexpr std::array<unsigned, 13> offsets{1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
                    for (std::size_t j = 0; j < 13; ++j)
                        lfn[(ordinal - 1) * 13 + j] = static_cast<char16_t>(U16(e, offsets[j]));
                    --expected;
                    continue;
                }
                std::string name;
                if (expected == 0 && !lfn.empty() && checksum == Checksum(e)) name = LongName(lfn);
                lfn.clear();
                expected = 0;
                if (attr & 8) continue;
                if (name.empty()) name = ShortName(e);
                if (name == "." || name == "..") continue;
                CheckName(name);
                if (!names.insert(Fold(name)).second) Bad("case-folded duplicate name");
                const auto child = path.empty() ? name : path + "/" + name;
                const auto start = U16(e, 26) | (type_ == 32 ? (U16(e, 20) & 0xfff) << 16 : 0);
                if (attr & 16) {
                    entries_.push_back({child, true, 0, {}});
                    children.push_back({child, start});
                } else {
                    const auto size = U32(e, 28);
                    const auto chain = start == 0 && size == 0 ? std::vector<std::uint32_t>{} : Chain(start);
                    // Linux vfat reads only up to i_size; only a chain too short for
                    // the recorded size is unreadable.
                    if (chain.size() < (std::uint64_t(size) + cluster_bytes_ - 1) / cluster_bytes_)
                        Bad("file cluster chain shorter than its size");
                    entries_.push_back({child, false, size, Extents(chain)});
                }
            }
        }
        if (end) break;
    }
    for (const auto& child : children)
        Directory(child.path, child.cluster, depth + 1);
}

std::size_t FatImage::ReadAt(std::size_t entry, std::uint64_t offset, std::span<std::byte> output,
                             std::stop_token stop) const {
    const auto& file = entries_.at(entry);
    if (file.directory) Bad("file read requested for directory");
    if (offset >= file.size) return 0;
    output = output.first(static_cast<std::size_t>(std::min<std::uint64_t>(output.size(), file.size - offset)));
    const auto count = output.size();
    auto it = std::upper_bound(file.extents.begin(), file.extents.end(), offset,
                               [](auto at, const Extent& run) { return at < run.logical; });
    if (it == file.extents.begin()) Bad("missing file extent");
    --it;
    while (!output.empty()) {
        if (it == file.extents.end() || offset < it->logical || offset >= it->logical + it->length)
            Bad("file extent gap");
        const auto within = offset - it->logical;
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(output.size(), it->length - within));
        ReadExact(it->physical + within, output.first(n), stop);
        output = output.subspan(n);
        offset += n;
        ++it;
    }
    return count;
}
}  // namespace ogplay::runtime::obb
