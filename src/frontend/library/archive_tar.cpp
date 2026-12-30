#include "archive_source.h"
#include "external_data.h"
#include "ogplay/hal/fs.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <optional>
#include <utility>

namespace ogplay::app {
namespace {

constexpr std::size_t kBlock = 512, kInputBytes = 1U << 18U, kChunkBytes = 1U << 20U;
// A long name or pax record; anything larger is not a path.
constexpr std::uint64_t kMaximumRecord = 1U << 20U;

[[noreturn]] void Broken(std::string_view what) {
    throw LibraryError(LibraryErrorCode::invalid_argument, "damaged .tar.gz archive: " + std::string(what),
                       UiMessage{"host.error.archiveBroken", {{"detail", std::string(what)}}});
}

// The decompressed bytes of a gzip file, front to back; members written one after another read as one stream.
class GzipStream final {
public:
    explicit GzipStream(const hal::HostReadFile& file) : file_(file), input_(kInputBytes) {
        // 16: gzip framing only, so zlib checks the CRC and length of every member.
        if (inflateInit2(&stream_, 16 + MAX_WBITS) != Z_OK)
            throw LibraryError(LibraryErrorCode::io_error, "cannot start decompression");
    }

    ~GzipStream() { inflateEnd(&stream_); }

    GzipStream(const GzipStream&) = delete;
    GzipStream& operator=(const GzipStream&) = delete;

    // Fills as much of out as the stream still holds; less only at its end.
    std::size_t Read(std::span<std::byte> out) {
        std::size_t done = 0;
        while (done < out.size() && !finished_) {
            if (stream_.avail_in == 0) {
                const auto count = file_.ReadAt(offset_, input_);
                if (count == 0) {
                    if (!between_members_) Broken("unexpected end of the compressed data");
                    finished_ = true;
                    break;
                }
                offset_ += count;
                stream_.next_in = reinterpret_cast<Bytef*>(input_.data());
                stream_.avail_in = static_cast<uInt>(count);
            }
            if (between_members_) {
                // Zero padding after the last member is common on tapes and SD cards; anything else is a new member.
                if (seen_member_ && *stream_.next_in == 0) {
                    ++stream_.next_in;
                    --stream_.avail_in;
                    continue;
                }
                if (seen_member_ && inflateReset(&stream_) != Z_OK) Broken("cannot continue decompression");
                between_members_ = false;
                seen_member_ = true;
            }
            const auto want = std::min<std::size_t>(out.size() - done, kChunkBytes);
            stream_.next_out = reinterpret_cast<Bytef*>(out.data() + done);
            stream_.avail_out = static_cast<uInt>(want);
            const auto status = inflate(&stream_, Z_NO_FLUSH);
            done += want - stream_.avail_out;
            if (status == Z_STREAM_END)
                between_members_ = true;
            else if (status != Z_OK && status != Z_BUF_ERROR)
                Broken(stream_.msg ? stream_.msg : "invalid compressed data");
        }
        return done;
    }

private:
    const hal::HostReadFile& file_;
    std::vector<std::byte> input_;
    z_stream stream_{};
    std::uint64_t offset_{};
    bool between_members_{true}, seen_member_{}, finished_{};
};

struct Entry final {
    std::string name;
    std::uint64_t size{};
    char type{};
};

[[nodiscard]] std::string Field(std::span<const std::byte> field) {
    const std::string_view text(reinterpret_cast<const char*>(field.data()), field.size());
    return std::string(text.substr(0, text.find('\0')));
}

// Octal text, or GNU base-256 when the top bit is set.
[[nodiscard]] std::uint64_t Numeric(std::span<const std::byte> field) {
    std::uint64_t value = 0;
    if ((std::to_integer<unsigned>(field[0]) & 0x80U) != 0) {
        value = std::to_integer<unsigned>(field[0]) & 0x7FU;
        for (std::size_t index = 1; index < field.size(); ++index) {
            if (value >> 56U) Broken("number out of range");
            value = value << 8U | std::to_integer<unsigned>(field[index]);
        }
        return value;
    }
    std::size_t index = 0;
    while (index < field.size() && std::to_integer<char>(field[index]) == ' ')
        ++index;
    for (; index < field.size(); ++index) {
        const auto digit = std::to_integer<char>(field[index]);
        if (digit == ' ' || digit == '\0') break;
        if (digit < '0' || digit > '7') Broken("invalid number in a header");
        value = value << 3U | static_cast<unsigned>(digit - '0');
    }
    return value;
}

// Walks tar headers over a decompressed stream, applying GNU long names and pax records.
class TarReader final {
public:
    explicit TarReader(const hal::HostReadFile& file) : stream_(file) {}

    // The next member that is not a name record, positioned at its content; nullopt at the end of the archive.
    std::optional<Entry> Next(const ImportProgress* progress) {
        std::optional<std::string> name;
        std::optional<std::uint64_t> size;
        for (;;) {
            ThrowIfImportCancelled(progress);
            SkipContent(progress);
            std::array<std::byte, kBlock> header{};
            const auto count = stream_.Read(header);
            // Some writers leave out the closing zero blocks.
            if (count == 0 && any_) return std::nullopt;
            if (count != kBlock) Broken("unexpected end of the archive");
            if (std::ranges::all_of(header, [](std::byte byte) { return byte == std::byte{}; })) {
                if (!any_) Broken("not a tar archive");
                // Reading on to the end lets zlib check the whole file.
                std::vector<std::byte> rest(kChunkBytes);
                while (stream_.Read(rest) != 0)
                    ThrowIfImportCancelled(progress);
                return std::nullopt;
            }
            const std::span<const std::byte> bytes(header);
            unsigned sum = 0;
            for (std::size_t index = 0; index < kBlock; ++index)
                sum += index >= 148 && index < 156 ? 32U : std::to_integer<unsigned>(header[index]);
            if (Numeric(bytes.subspan(148, 8)) != sum) Broken(any_ ? "header checksum mismatch" : "not a tar archive");
            any_ = true;
            Entry entry{Field(bytes.first(100)), Numeric(bytes.subspan(124, 12)), std::to_integer<char>(header[156])};
            const std::string_view magic(reinterpret_cast<const char*>(header.data()) + 257, 6);
            if (magic == std::string_view("ustar\0", 6))
                if (const auto prefix = Field(bytes.subspan(345, 155)); !prefix.empty())
                    entry.name = prefix + "/" + entry.name;
            // Only regular files and the records below are followed by their size in content.
            const bool link = entry.type >= '1' && entry.type <= '6';
            Begin(link ? 0 : entry.size);
            if (entry.type == 'L') {
                name = Record();
                name->resize(std::min(name->find('\0'), name->size()));
            } else if (entry.type == 'x') {
                Pax(Record(), name, size);
            } else if (entry.type != 'K' && entry.type != 'g') {
                if (name) entry.name = std::move(*name);
                if (size && !link) {
                    entry.size = *size;
                    Begin(*size);
                }
                if (entry.type == 'S') Broken("sparse files are not supported");
                return entry;
            }
        }
    }

    // Content of the current member.
    std::size_t Read(std::span<std::byte> out) {
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), content_));
        if (want == 0) return 0;
        if (stream_.Read(out.first(want)) != want) Broken("unexpected end of the archive");
        content_ -= want;
        return want;
    }

private:
    void Begin(std::uint64_t size) {
        content_ = size;
        padding_ = static_cast<std::size_t>((kBlock - size % kBlock) % kBlock);
    }

    void SkipContent(const ImportProgress* progress) {
        std::vector<std::byte> buffer(static_cast<std::size_t>(std::min<std::uint64_t>(content_, kChunkBytes)));
        while (content_ != 0) {
            ThrowIfImportCancelled(progress);
            static_cast<void>(Read(buffer));
        }
        std::array<std::byte, kBlock> padding{};
        if (stream_.Read(std::span(padding).first(padding_)) != padding_) Broken("unexpected end of the archive");
        padding_ = 0;
    }

    std::string Record() {
        if (content_ > kMaximumRecord) Broken("name record too large");
        std::string text(static_cast<std::size_t>(content_), '\0');
        static_cast<void>(Read(std::as_writable_bytes(std::span(text))));
        return text;
    }

    // "<length> <key>=<value>\n" records; the length counts the whole record.
    static void Pax(std::string_view text, std::optional<std::string>& name, std::optional<std::uint64_t>& size) {
        while (!text.empty() && text.front() != '\0') {
            const auto decimal = [](std::string_view digits) {
                std::uint64_t value = 0;
                if (digits.empty() || digits.size() > 19) Broken("invalid pax record");
                for (const char digit : digits) {
                    if (digit < '0' || digit > '9') Broken("invalid pax record");
                    value = value * 10 + static_cast<unsigned>(digit - '0');
                }
                return value;
            };
            const auto space = text.find(' ');
            if (space == std::string_view::npos) Broken("invalid pax record");
            const auto length = decimal(text.substr(0, space));
            if (length > text.size() || length < space + 3 || text[length - 1] != '\n') Broken("invalid pax record");
            const auto record = text.substr(space + 1, length - space - 2);
            const auto equals = record.find('=');
            if (equals == std::string_view::npos) Broken("invalid pax record");
            if (record.substr(0, equals) == "path") name = std::string(record.substr(equals + 1));
            if (record.substr(0, equals) == "size") size = decimal(record.substr(equals + 1));
            text.remove_prefix(length);
        }
    }

    GzipStream stream_;
    std::uint64_t content_{};
    std::size_t padding_{};
    bool any_{};
};

// A member name as an import path. Unlike NormalizeArchivePath nothing but '/' and NUL is special: these are names
// Android wrote, where ':' and '\' are ordinary characters. Nullopt when it would leave the archive root.
[[nodiscard]] std::optional<std::string> TarPath(std::string_view name) {
    const auto text = DecodeArchiveName(name);
    std::string result;
    for (std::size_t start = 0; start <= text.size();) {
        const auto end = std::min(text.find('/', start), text.size());
        const auto part = std::string_view(text).substr(start, end - start);
        start = end + 1;
        if (part.empty() || part == ".") continue;
        if (part == "..") return std::nullopt;
        if (!result.empty()) result += '/';
        result += part;
    }
    return result;
}

class TarGzipSource final : public ImportSource {
public:
    TarGzipSource(const std::filesystem::path& path, const ImportProgress* progress) {
        try {
            file_ = hal::OpenHostReadFile(path);
        } catch (const std::exception&) {
            throw LibraryError(LibraryErrorCode::not_found, "cannot open the chosen file",
                               UiMessage{"host.error.openFile"}, path);
        }
        TarReader reader(*file_);
        for (std::size_t member = 0; const auto entry = reader.Next(progress); ++member) {
            const auto name = TarPath(entry->name);
            if (!name) {
                const auto shown = DecodeArchiveName(entry->name);
                throw LibraryError(LibraryErrorCode::invalid_argument, "unsafe archive path: " + shown,
                                   UiMessage{"host.error.archiveUnsafePath", {{"path", shown}}});
            }
            const bool regular = entry->type == '0' || entry->type == '\0' || entry->type == '7';
            if (entry->type == '5' || (regular && entry->name.ends_with('/'))) {
                if (!name->empty()) directories_.push_back(*name);
            } else if (!regular || name->empty()) {
                ++skipped_;
            } else {
                files_.push_back({*name, entry->size});
                members_.push_back(member);
            }
        }
    }

    [[nodiscard]] const std::vector<ImportFile>& Files() const override { return files_; }

    [[nodiscard]] const std::vector<std::string>& Directories() const override { return directories_; }

    [[nodiscard]] std::size_t Skipped() const override { return skipped_; }

    void Extract(std::span<const ImportExtraction> files, ImportProgress* progress) override {
        std::map<std::size_t, const ImportExtraction*> wanted;
        for (const auto& item : files)
            if (!wanted.emplace(members_.at(item.index), &item).second)
                throw LibraryError(LibraryErrorCode::invalid_argument, "duplicate file in the archive",
                                   UiMessage{"host.error.archiveDuplicate"}, item.destination);
        TarReader reader(*file_);
        for (std::size_t member = 0; !wanted.empty(); ++member) {
            const auto entry = reader.Next(progress);
            if (!entry) Broken("the archive changed while it was read");
            const auto found = wanted.find(member);
            if (found == wanted.end()) continue;
            WriteImportFile(
                found->second->destination, entry->size, [&](std::span<std::byte> out) { return reader.Read(out); },
                progress);
            wanted.erase(found);
        }
    }

private:
    std::shared_ptr<const hal::HostReadFile> file_;
    std::vector<ImportFile> files_;
    std::vector<std::size_t> members_;  // member position of each file
    std::vector<std::string> directories_;
    std::size_t skipped_{};
};

}  // namespace

std::unique_ptr<ImportSource> OpenTarGzip(const std::filesystem::path& path, const ImportProgress* progress) {
    return std::make_unique<TarGzipSource>(path, progress);
}

}  // namespace ogplay::app
