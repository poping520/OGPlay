#include "ogplay/app/game_data.h"

#include "external_data.h"
#include "game_data.h"
#include "ogplay/hal/fs.h"
#include "ogplay/runtime/vfs/sandbox_store.h"
#include "ogplay/runtime/vfs/vfs.h"

#include <zlib.h>

#include <algorithm>
#include <fstream>
#include <system_error>
#include <utility>

namespace ogplay::app {
namespace {

constexpr std::size_t kChunkBytes = 1U << 18U;
constexpr std::uint64_t kZipLimit = 0xFFFFFFFFULL;
constexpr std::size_t kZipEntries = 0xFFFF;

[[noreturn]] void TooLarge() {
    throw LibraryError(LibraryErrorCode::invalid_argument,
                       "the game data is too large to export (4 GiB, 65535 entries)",
                       UiMessage{"host.error.gameDataExportTooLarge"});
}

// "yyyy-mm-ddThh:mm:ssZ" digits only: yyyymmddhhmmss.
[[nodiscard]] std::string Digits(std::string_view timestamp) {
    std::string digits;
    for (const char character : timestamp)
        if (character >= '0' && character <= '9') digits.push_back(character);
    if (digits.size() < 14) throw LibraryError(LibraryErrorCode::invalid_argument, "invalid export timestamp");
    return digits.substr(0, 14);
}

// A new ZIP file written front to back; sizes and CRC go into data descriptors.
class ZipWriter final {
public:
    ZipWriter(const std::filesystem::path& path, std::string_view timestamp) : path_(path) {
        const auto digits = Digits(timestamp);
        const auto number = [&](std::size_t at, std::size_t count) {
            return static_cast<std::uint32_t>(std::stoul(digits.substr(at, count)));
        };
        date_ = (std::max(number(0, 4), 1980U) - 1980U) << 9U | number(4, 2) << 5U | number(6, 2);
        time_ = number(8, 2) << 11U | number(10, 2) << 5U | number(12, 2) / 2U;
        output_.open(path, std::ios::binary | std::ios::trunc);
        if (!output_) Fail();
    }

    void Directory(const std::string& name) {
        const auto offset = Begin(name + "/", 0, 0);
        Central(name + "/", offset, 0, 0, 0, 0, 0, 0x10);
    }

    void File(const std::string& name, const hal::HostReadFile& file, ImportProgress* progress) {
        constexpr std::uint32_t flags = 0x0008, method = 8;
        const auto offset = Begin(name, flags, method);
        z_stream stream{};
        if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK)
            throw LibraryError(LibraryErrorCode::io_error, "cannot start compression");

        const struct Closer final {
            z_stream& stream;

            ~Closer() { deflateEnd(&stream); }
        } closer{stream};

        std::vector<std::byte> input(kChunkBytes), output(kChunkBytes);
        std::uint64_t size = 0, compressed = 0;
        auto crc = crc32(0, nullptr, 0);
        for (bool last = false; !last;) {
            ThrowIfImportCancelled(progress);
            const auto count = file.ReadAt(size, input);
            last = count == 0;
            crc = crc32(crc, reinterpret_cast<const Bytef*>(input.data()), static_cast<uInt>(count));
            size += count;
            stream.next_in = reinterpret_cast<Bytef*>(input.data());
            stream.avail_in = static_cast<uInt>(count);
            do {
                stream.next_out = reinterpret_cast<Bytef*>(output.data());
                stream.avail_out = static_cast<uInt>(output.size());
                if (deflate(&stream, last ? Z_FINISH : Z_NO_FLUSH) == Z_STREAM_ERROR)
                    throw LibraryError(LibraryErrorCode::io_error, "compression failed");
                const auto written = output.size() - stream.avail_out;
                Write({reinterpret_cast<const char*>(output.data()), written});
                compressed += written;
            } while (stream.avail_out == 0);
            if (progress) progress->copied_bytes.fetch_add(count, std::memory_order_relaxed);
        }
        if (size > kZipLimit || compressed > kZipLimit) TooLarge();
        std::string descriptor;
        Put32(descriptor, 0x08074b50);
        Put32(descriptor, static_cast<std::uint32_t>(crc));
        Put32(descriptor, static_cast<std::uint32_t>(compressed));
        Put32(descriptor, static_cast<std::uint32_t>(size));
        Write(descriptor);
        Central(name, offset, flags, method, static_cast<std::uint32_t>(crc), static_cast<std::uint32_t>(compressed),
                static_cast<std::uint32_t>(size), 0);
    }

    void Text(const std::string& name, const std::string& text) {
        const auto crc = static_cast<std::uint32_t>(
            crc32(0, reinterpret_cast<const Bytef*>(text.data()), static_cast<uInt>(text.size())));
        const auto size = static_cast<std::uint32_t>(text.size());
        const auto offset = Begin(name, 0, 0, crc, size);
        Write(text);
        Central(name, offset, 0, 0, crc, size, size, 0);
    }

    void Finish() {
        const auto offset = Offset();
        if (offset + central_.size() > kZipLimit || count_ >= kZipEntries) TooLarge();
        std::string end;
        Put32(end, 0x06054b50);
        Put32(end, 0);
        Put16(end, static_cast<std::uint32_t>(count_));
        Put16(end, static_cast<std::uint32_t>(count_));
        Put32(end, static_cast<std::uint32_t>(central_.size()));
        Put32(end, offset);
        Put16(end, 0);
        Write(central_);
        Write(end);
        output_.close();
        if (!output_) Fail();
    }

private:
    static void Put16(std::string& out, std::uint32_t value) {
        out.push_back(static_cast<char>(value & 0xFFU));
        out.push_back(static_cast<char>(value >> 8U & 0xFFU));
    }

    static void Put32(std::string& out, std::uint32_t value) {
        Put16(out, value & 0xFFFFU);
        Put16(out, value >> 16U);
    }

    [[noreturn]] void Fail() const {
        throw LibraryError(LibraryErrorCode::io_error, "cannot write the exported file",
                           UiMessage{"host.error.gameDataWrite"}, path_);
    }

    void Write(std::string_view bytes) {
        output_.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!output_) Fail();
        written_ += bytes.size();
    }

    [[nodiscard]] std::uint32_t Offset() const {
        if (written_ > kZipLimit) TooLarge();
        return static_cast<std::uint32_t>(written_);
    }

    // 0x0800: names are UTF-8.
    std::uint32_t Begin(const std::string& name, std::uint32_t flags, std::uint32_t method, std::uint32_t crc = 0,
                        std::uint32_t size = 0) {
        const auto offset = Offset();
        std::string header;
        Put32(header, 0x04034b50);
        Put16(header, 20);
        Put16(header, flags | 0x0800U);
        Put16(header, method);
        Put16(header, time_);
        Put16(header, date_);
        Put32(header, crc);
        Put32(header, size);
        Put32(header, size);
        Put16(header, static_cast<std::uint32_t>(name.size()));
        Put16(header, 0);
        Write(header + name);
        return offset;
    }

    void Central(const std::string& name, std::uint32_t offset, std::uint32_t flags, std::uint32_t method,
                 std::uint32_t crc, std::uint32_t compressed, std::uint32_t size, std::uint32_t attributes) {
        ++count_;
        Put32(central_, 0x02014b50);
        Put16(central_, 20);
        Put16(central_, 20);
        Put16(central_, flags | 0x0800U);
        Put16(central_, method);
        Put16(central_, time_);
        Put16(central_, date_);
        Put32(central_, crc);
        Put32(central_, compressed);
        Put32(central_, size);
        Put16(central_, static_cast<std::uint32_t>(name.size()));
        Put16(central_, 0);
        Put16(central_, 0);
        Put16(central_, 0);
        Put16(central_, 0);
        Put32(central_, attributes);
        Put32(central_, offset);
        central_ += name;
    }

    std::filesystem::path path_;
    std::ofstream output_;
    std::string central_;
    std::uint64_t written_{};
    std::size_t count_{};
    std::uint32_t date_{}, time_{};
};

// Recreated by the system or the app whenever they are missing.
[[nodiscard]] bool Exported(std::string_view below) {
    const auto top = below.substr(0, below.find('/'));
    return top != "cache" && top != "code_cache" && top != "lib";
}

}  // namespace

std::string GameDataExportName(std::string_view package, std::string_view exported_at) {
    const auto digits = Digits(exported_at);
    return std::string(package) + "-" + digits.substr(0, 8) + "-" + digits.substr(8) + ".zip";
}

GameDataExport ExportGameData(LibraryStore& store, std::string_view key, const std::filesystem::path& destination,
                              std::string_view exported_at, ImportProgress* progress) {
    const auto entries = store.LoadEntries();
    const auto entry = std::ranges::find(entries, key, &LibraryEntry::key);
    if (entry == entries.end()) throw LibraryError(LibraryErrorCode::not_found, "library entry does not exist");
    if (entry->Damaged() || !entry->metadata)
        throw LibraryError(LibraryErrorCode::corrupt_config, "damaged library entry cannot export its game data",
                           entry->directory);
    // Held to the end: the game cannot start and write while its data is read.
    const RunningLease lease(store.Root(), key);
    const auto& package = entry->metadata->package;
    std::error_code error;
    if (std::filesystem::exists(destination, error))
        throw LibraryError(LibraryErrorCode::invalid_argument, "the export file already exists", destination);
    GameDataExport result;
    bool created = false;
    try {
        const auto storage = runtime::SandboxStore::Open(LibraryStoragePath(entry->directory), key, package);
        const auto root = "/data/data/" + package + "/";
        std::vector<runtime::SandboxEntry> chosen;
        for (auto& item : storage->Entries())
            if (item.path.starts_with(root) && Exported(std::string_view(item.path).substr(root.size()))) {
                if (!item.is_directory) {
                    ++result.files;
                    result.bytes += item.size;
                }
                chosen.push_back(std::move(item));
            }
        if (result.files == 0)
            throw LibraryError(LibraryErrorCode::invalid_argument, "this game has no data to export yet",
                               UiMessage{"host.error.gameDataNothing"}, entry->directory);
        if (progress) progress->total_bytes.store(result.bytes, std::memory_order_relaxed);
        ZipWriter zip(destination, exported_at);
        created = true;
        std::string manifest =
            "# OGPlay game data. data/ mirrors /data/data; names are storage host names.\nschema = 1\npackage = \"" +
            package + "\"\nversion_code = " + std::to_string(entry->metadata->version_code) + "\nexported_at = \"" +
            std::string(exported_at) + "\"\n";
        if (const auto id = storage->AndroidId()) manifest += "android_id = \"" + *id + "\"\n";
        if (const auto serial = storage->SerialNumber()) manifest += "serialno = \"" + *serial + "\"\n";
        zip.Text(std::string(kGameDataManifest), manifest);
        for (const auto& item : chosen) {
            std::string name = "data/data/" + package;
            std::string_view rest = std::string_view(item.path).substr(root.size());
            while (!rest.empty()) {
                const auto end = std::min(rest.find('/'), rest.size());
                name.append("/").append(runtime::SandboxStore::EscapeSegment(rest.substr(0, end)));
                rest.remove_prefix(std::min(end + 1, rest.size()));
            }
            if (name.size() > 0xFFFF) TooLarge();
            if (item.is_directory)
                zip.Directory(name);
            else
                zip.File(name, *hal::OpenHostReadFile(storage->HostPath(item.path)), progress);
        }
        zip.Finish();
    } catch (const std::exception& exception) {
        if (created) static_cast<void>(std::filesystem::remove(destination, error));
        if (dynamic_cast<const LibraryError*>(&exception) != nullptr) throw;
        throw LibraryError(LibraryErrorCode::io_error, std::string("cannot export game data: ") + exception.what(),
                           destination);
    }
    return result;
}

}  // namespace ogplay::app
