// Per-installation storage (ADR-0020, docs/design/storage-security.md).
// data/ mirrors /data/data/<package> and sdcard/ mirrors /sdcard, so a user can
// read, back up and delete individual saves by hand; names are percent-escaped
// only where a host would refuse them, and the escape is byte-exact in both
// directions. Host names keep the spelling the directory or file already has.

#include "ogplay/runtime/vfs/sandbox_store.h"
#include "ogplay/hal/fs.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <fstream>
#include <map>
#include <stdexcept>
#include <system_error>

#include "ogplay/runtime/vfs/vfs.h"

namespace ogplay::runtime {
namespace {

constexpr std::int32_t kEnoent = 2;
constexpr std::int32_t kEio = 5;
constexpr std::int32_t kEbusy = 16;
constexpr std::int32_t kEexist = 17;
constexpr std::int32_t kEnotdir = 20;
constexpr std::int32_t kEinval = 22;
constexpr std::int32_t kEnospc = 28;
constexpr std::int32_t kEnotempty = 39;
constexpr std::int32_t kEnametoolong = 36;

constexpr std::string_view kTemporarySuffix = ".__ogplay_tmp__";

[[nodiscard]] std::string FoldGuestPath(const std::string_view path) {
    std::string folded;
    folded.reserve(path.size());
    for (const auto character : path) {
        folded.push_back(character >= 'A' && character <= 'Z' ? static_cast<char>(character - 'A' + 'a') : character);
    }
    return folded;
}

template <typename Integer>
[[nodiscard]] Integer ParseMetaInteger(const std::string& text, const std::string_view key) {
    Integer value{};
    const auto* first = text.data();
    const auto* last = first + text.size();
    const auto parsed = std::from_chars(first, last, value);
    if (parsed.ec != std::errc{} || parsed.ptr != last) {
        throw VfsError(kEinval, "sandbox meta.toml has a malformed " + std::string(key));
    }
    return value;
}

constexpr std::string_view kIdentityName = "identity.toml";
constexpr int kIdentitySchema = 1;
// Host limits vary; this keeps the escaped form comfortably inside the
// shortest of them instead of discovering it at write time.
constexpr std::size_t kMaximumSegmentLength = 200;

[[nodiscard]] bool IsReservedDeviceName(const std::string_view segment) {
    static constexpr std::array<std::string_view, 22> kReserved{
        "con",  "prn",  "aux",  "nul",  "com1", "com2", "com3", "com4", "com5", "com6", "com7",
        "com8", "com9", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
    const auto dot = segment.find('.');
    const auto stem = segment.substr(0, dot);
    std::string folded;
    folded.reserve(stem.size());
    for (const auto character : stem) {
        folded.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
    }
    return std::find(kReserved.begin(), kReserved.end(), folded) != kReserved.end();
}

[[nodiscard]] bool NeedsEscape(const char character) {
    const auto value = static_cast<unsigned char>(character);
    if (value < 0x20 || value == 0x7f) return true;
    switch (character) {
    case '<':
    case '>':
    case ':':
    case '"':
    case '|':
    case '?':
    case '*':
    case '\\':
    case '/':
    // '%' is the escape marker itself, so it must always be escaped for
    // the translation to be reversible.
    case '%': return true;
    default: return false;
    }
}

void AppendEscaped(std::string& out, const char character) {
    static constexpr std::string_view kHex = "0123456789ABCDEF";
    const auto value = static_cast<unsigned char>(character);
    out.push_back('%');
    out.push_back(kHex[value >> 4U]);
    out.push_back(kHex[value & 0x0fU]);
}

[[nodiscard]] int HexValue(const char character) {
    if (character >= '0' && character <= '9') return character - '0';
    if (character >= 'A' && character <= 'F') return character - 'A' + 10;
    if (character >= 'a' && character <= 'f') return character - 'a' + 10;
    return -1;
}

[[nodiscard]] bool IsAndroidId(const std::string_view value) {
    if (value.size() != 16U) return false;
    return std::ranges::all_of(value, [](const char character) {
        return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
    });
}

[[nodiscard]] std::string AndroidIdFromEntropy(const std::span<const std::byte> entropy) {
    if (entropy.size() != 8U) {
        throw VfsError(kEinval, "ANDROID_ID entropy must contain exactly 8 bytes");
    }
    static constexpr std::string_view kHex = "0123456789abcdef";
    std::string value;
    value.reserve(16U);
    for (const auto item : entropy) {
        const auto byte = std::to_integer<std::uint8_t>(item);
        value.push_back(kHex[byte >> 4U]);
        value.push_back(kHex[byte & 0x0fU]);
    }
    return value;
}

[[nodiscard]] std::vector<std::string> SplitGuestPath(const std::string_view path) {
    if (path.empty() || path.front() != '/') {
        throw VfsError(kEnotdir, "sandbox path must be absolute");
    }
    std::vector<std::string> segments;
    std::size_t cursor = 1;
    while (cursor <= path.size()) {
        const auto end = path.find('/', cursor);
        const auto count = (end == std::string_view::npos ? path.size() : end) - cursor;
        const auto segment = path.substr(cursor, count);
        if (segment == "..") {
            throw VfsError(kEinval, "sandbox path traversal is forbidden");
        }
        if (!segment.empty() && segment != ".") {
            segments.emplace_back(segment);
        }
        if (end == std::string_view::npos) break;
        cursor = end + 1;
    }
    if (segments.empty()) {
        throw VfsError(kEinval, "sandbox path has no segments");
    }
    return segments;
}

[[nodiscard]] std::string JoinGuestPath(const std::span<const std::string> segments) {
    std::string path;
    for (const auto& segment : segments) {
        path.push_back('/');
        path.append(segment);
    }
    return path;
}

void RequireNoReservedSuffix(const std::string_view path) {
    if (path.ends_with(kTemporarySuffix)) {
        throw VfsError(kEinval, "sandbox reserved suffix is not a usable guest path");
    }
}

[[nodiscard]] std::uint64_t HostFileSize(const std::filesystem::path& path) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error) throw VfsError(kEio, "cannot size a sandbox file");
    return size;
}

}  // namespace

class SandboxStore::Impl final {
public:
    std::filesystem::path directory;
    std::string installation_id;
    std::string package;
    std::string folded_package;
    std::array<std::string, 4> semantic_roots;
    std::vector<std::string> recreated_semantic_roots;
    SandboxConfig config;
    std::uint64_t used_bytes{};
    std::uint64_t temporaries_removed{};
    std::string android_id;
    std::string serialno;
    // Folded guest path -> entry (spelled as stored), ordered so enumeration is deterministic.
    std::map<std::string, SandboxEntry, std::less<>> entries;

    [[nodiscard]] bool IsSemanticRoot(const std::string_view folded_path) const {
        return std::ranges::find(semantic_roots, folded_path) != semantic_roots.end();
    }

    // Number of leading segments naming the storage root (data/ or sdcard/).
    [[nodiscard]] std::size_t RootSegments(const std::vector<std::string>& folded) const {
        if (folded.size() >= 3 && folded[0] == "data" && folded[1] == "data" && folded[2] == folded_package) return 3;
        if (!folded.empty() && folded[0] == "sdcard") return 1;
        throw VfsError(kEinval, "sandbox path is outside its storage roots");
    }

    struct Located final {
        std::string folded;
        std::string spelled;
    };

    // Existing directories keep their stored spelling; new names keep the guest's.
    [[nodiscard]] Located Locate(const std::string_view guest_path) const {
        auto segments = SplitGuestPath(guest_path);
        std::vector<std::string> folded;
        folded.reserve(segments.size());
        for (const auto& segment : segments)
            folded.push_back(FoldGuestPath(segment));
        const auto root = RootSegments(folded);
        if (root == 3) {
            segments[0] = "data";
            segments[1] = "data";
            segments[2] = package;
        } else {
            segments[0] = "sdcard";
        }
        std::string prefix;
        for (std::size_t index = 0; index < segments.size(); ++index) {
            prefix.push_back('/');
            prefix.append(folded[index]);
            if (index < root) continue;
            if (const auto found = entries.find(prefix); found != entries.end())
                segments[index] = found->second.path.substr(found->second.path.rfind('/') + 1U);
        }
        return {JoinGuestPath(folded), JoinGuestPath(segments)};
    }

    [[nodiscard]] std::filesystem::path HostPathFor(const std::string_view spelled_path) const {
        const auto segments = SplitGuestPath(spelled_path);
        std::vector<std::string> folded;
        for (const auto& segment : segments)
            folded.push_back(FoldGuestPath(segment));
        const auto root = RootSegments(folded);
        auto host = directory / (root == 3 ? "data" : "sdcard");
        for (std::size_t index = root; index < segments.size(); ++index) {
            const auto name = SandboxStore::EscapeSegment(segments[index]);
            if (name.size() > kMaximumSegmentLength) {
                throw VfsError(kEnametoolong, "sandbox host name is too long: " + std::string(spelled_path));
            }
            host /= name;
        }
        return host;
    }

    // Records the directories a host write created, so later names below them reuse their spelling.
    void RegisterAncestors(const Located& located) {
        const auto folded = SplitGuestPath(located.folded);
        const auto spelled = SplitGuestPath(located.spelled);
        const auto root = RootSegments(folded);
        for (std::size_t count = root + 1U; count < folded.size(); ++count) {
            auto key = JoinGuestPath(std::span(folded).first(count));
            if (entries.contains(key)) continue;
            SandboxEntry entry;
            entry.path = JoinGuestPath(std::span(spelled).first(count));
            entry.is_directory = true;
            entries.emplace(std::move(key), std::move(entry));
        }
    }

    void RequireQuota(const std::uint64_t added_bytes, const std::uint64_t removed_bytes, const bool adds_entry) const {
        const auto projected = used_bytes - removed_bytes + added_bytes;
        if (projected > config.byte_quota) {
            throw VfsError(kEnospc, "sandbox byte quota exhausted for " + package);
        }
        if (adds_entry && entries.size() >= config.maximum_files) {
            throw VfsError(kEnospc, "sandbox file count limit reached for " + package);
        }
    }

    void LoadRoot(const std::string_view root_name, const std::string_view guest_prefix) {
        const auto root = directory / root_name;
        std::error_code error;
        std::filesystem::recursive_directory_iterator iterator(root, error);
        const std::filesystem::recursive_directory_iterator end;
        if (error) throw VfsError(kEio, "cannot enumerate the sandbox");
        std::vector<std::filesystem::path> temporaries;
        while (iterator != end) {
            const auto host = iterator->path();
            const auto status = iterator->symlink_status(error);
            if (error) throw VfsError(kEio, "cannot inspect a sandbox entry");
            if (std::filesystem::is_symlink(status)) {
                throw VfsError(kEinval, "sandbox contains a symbolic link: " + host.string());
            }
            const auto relative = host.lexically_relative(root);
            if (relative.empty() || relative.is_absolute()) {
                throw VfsError(kEinval, "sandbox entry escaped its root");
            }
            std::vector<std::string> segments;
            for (const auto& part : relative) {
                segments.push_back(part.string());
            }
            if (std::string_view(segments.back()).ends_with(kTemporarySuffix)) {
                temporaries.push_back(host);
                iterator.increment(error);
                if (error) throw VfsError(kEio, "cannot walk the sandbox");
                continue;
            }
            for (auto& segment : segments) {
                segment = SandboxStore::UnescapeSegment(segment);
            }
            const auto guest_path = std::string(guest_prefix) + JoinGuestPath(segments);
            SandboxEntry entry;
            entry.path = guest_path;
            entry.is_directory = std::filesystem::is_directory(status);
            if (!entry.is_directory && !std::filesystem::is_regular_file(status)) {
                throw VfsError(kEinval, "sandbox contains a special file: " + host.string());
            }
            if (!entry.is_directory) {
                entry.size = HostFileSize(host);
                used_bytes += entry.size;
            }
            const auto folded = FoldGuestPath(guest_path);
            if (const auto [existing, inserted] = entries.emplace(folded, entry); !inserted) {
                throw VfsError(kEexist, "sandbox has an ASCII case-folding conflict: " + existing->second.path +
                                            " and " + guest_path);
            }
            iterator.increment(error);
            if (error) throw VfsError(kEio, "cannot walk the sandbox");
        }
        // Temporaries can only be crash residue; the committed files next to
        // them were never damaged.
        for (const auto& path : temporaries) {
            std::filesystem::remove(path, error);
            if (!error) ++temporaries_removed;
        }
    }

    void Load() {
        LoadRoot("data", "/data/data/" + package);
        LoadRoot("sdcard", "/sdcard");
    }

    void LoadIdentity() {
        const auto path = directory / kIdentityName;
        std::error_code error;
        if (!std::filesystem::exists(path, error)) throw VfsError(kEinval, "existing storage has no identity.toml");
        std::ifstream input(path);
        if (!input) throw VfsError(kEio, "cannot read the storage identity.toml");
        std::string line;
        std::uint32_t schema = 0;
        std::string stored_package;
        while (std::getline(input, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
                line.pop_back();
            }
            if (line.empty() || line.front() == '#') continue;
            const auto equals = line.find('=');
            if (equals == std::string::npos) {
                throw VfsError(kEinval, "storage identity.toml is malformed");
            }
            auto key = line.substr(0, equals);
            auto value = line.substr(equals + 1);
            const auto trim = [](std::string& text) {
                while (!text.empty() && text.front() == ' ')
                    text.erase(0, 1);
                while (!text.empty() && text.back() == ' ')
                    text.pop_back();
            };
            trim(key);
            trim(value);
            const auto unquote = [](std::string text) {
                if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
                    return text.substr(1, text.size() - 2);
                }
                return text;
            };
            if (key == "schema") {
                schema = ParseMetaInteger<std::uint32_t>(value, key);
            } else if (key == "package") {
                stored_package = unquote(value);
            } else if (key == "android_id") {
                android_id = unquote(value);
            } else if (key == "serialno") {
                serialno = unquote(value);
            } else {
                // No guessing at migrations: an unknown key means this
                // directory was written by something else.
                throw VfsError(kEinval, "storage identity.toml has an unknown key: " + key);
            }
        }
        if (schema != kIdentitySchema) {
            throw VfsError(kEinval,
                           "storage identity.toml schema is not supported; back up and clear " + directory.string());
        }
        if (stored_package != package) {
            throw VfsError(kEinval, "storage identity.toml belongs to " + stored_package + ", not " + package);
        }
        if (!android_id.empty() && !IsAndroidId(android_id)) {
            throw VfsError(kEinval, "storage identity.toml has a malformed android_id");
        }
        if (!serialno.empty() && !IsAndroidId(serialno)) {
            throw VfsError(kEinval, "storage identity.toml has a malformed serialno");
        }
    }

    void WriteIdentity() const {
        std::string text = "schema = " + std::to_string(kIdentitySchema) + "\npackage = \"" + package + "\"\n";
        if (!android_id.empty()) text.append("android_id = \"").append(android_id).append("\"\n");
        if (!serialno.empty()) text.append("serialno = \"").append(serialno).append("\"\n");
        const auto target = directory / kIdentityName;
        auto temporary = target;
        temporary += std::string(kTemporarySuffix);
        {
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            if (!output) {
                throw VfsError(kEio, "cannot write the storage identity.toml");
            }
            output.write(text.data(), static_cast<std::streamsize>(text.size()));
            if (!output) {
                throw VfsError(kEio, "cannot write the storage identity.toml");
            }
        }
        std::error_code error;
        std::filesystem::rename(temporary, target, error);
        if (error) {
            std::filesystem::remove(temporary, error);
            throw VfsError(kEio, "cannot replace the storage identity.toml");
        }
    }
};

SandboxStore::SandboxStore(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

SandboxStore::~SandboxStore() = default;

std::unique_ptr<SandboxStore> SandboxStore::Open(const std::filesystem::path& directory,
                                                 const std::string_view installation_id, const std::string_view package,
                                                 const SandboxConfig config) {
    return OpenInternal(directory, installation_id, package, config, false);
}

std::unique_ptr<SandboxStore> SandboxStore::Create(const std::filesystem::path& directory,
                                                   const std::string_view installation_id,
                                                   const std::string_view package, const SandboxConfig config) {
    return OpenInternal(directory, installation_id, package, config, true);
}

std::unique_ptr<SandboxStore> SandboxStore::OpenInternal(const std::filesystem::path& directory,
                                                         const std::string_view installation_id,
                                                         const std::string_view package, const SandboxConfig config,
                                                         const bool require_new) {
    if (package.empty()) {
        throw VfsError(kEinval, "sandbox package name is empty");
    }
    for (const auto character : package) {
        const auto value = static_cast<unsigned char>(character);
        const bool allowed = (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
                             (value >= '0' && value <= '9') || character == '.' || character == '_';
        if (!allowed) {
            throw VfsError(kEinval, "sandbox package name has an unusable character");
        }
    }
    if (package.front() == '.' || package.ends_with('.')) {
        throw VfsError(kEinval, "sandbox package name is malformed");
    }
    const auto valid_id = installation_id == package ||
                          (installation_id.starts_with(package) && installation_id.size() > package.size() + 1U &&
                           installation_id[package.size()] == '-' && installation_id[package.size() + 1U] >= '2' &&
                           installation_id[package.size() + 1U] <= '9' &&
                           std::ranges::all_of(installation_id.substr(package.size() + 1U),
                                               [](const char value) { return value >= '0' && value <= '9'; }));
    if (!valid_id) {
        throw VfsError(kEinval, "sandbox installation id does not match package");
    }
    if (config.byte_quota == 0 || config.maximum_files == 0) {
        throw VfsError(kEinval, "sandbox quota must be positive");
    }
    auto impl = std::make_unique<Impl>();
    impl->directory = directory;
    impl->installation_id = std::string(installation_id);
    impl->package = std::string(package);
    impl->folded_package = FoldGuestPath(package);
    impl->semantic_roots = {"/data/data/" + impl->folded_package, "/sdcard",
                            "/sdcard/android/data/" + impl->folded_package,
                            "/sdcard/android/obb/" + impl->folded_package};
    impl->config = config;
    std::error_code error;
    const auto existed = std::filesystem::exists(impl->directory, error);
    if (error) throw VfsError(kEio, "cannot inspect storage directory");
    if (existed && require_new) {
        throw VfsError(kEexist, "storage directory already exists");
    }
    bool created{};
    if (!existed) {
        if (const auto parent = impl->directory.parent_path(); !parent.empty()) {
            std::filesystem::create_directories(parent, error);
            if (error) throw VfsError(kEio, "cannot create storage parent directory");
        }
        created = std::filesystem::create_directory(impl->directory, error);
        if (error) throw VfsError(kEio, "cannot create storage directory");
        if (!created && require_new) {
            throw VfsError(kEexist, "storage directory already exists");
        }
    }
    if (created) {
        try {
            for (const auto root_name : {"data", "sdcard"}) {
                std::filesystem::create_directory(impl->directory / root_name, error);
                if (error) throw VfsError(kEio, "cannot create storage root");
            }
            impl->WriteIdentity();
        } catch (...) {
            std::error_code cleanup_error;
            std::filesystem::remove_all(impl->directory, cleanup_error);
            throw;
        }
    } else {
        static constexpr std::array<std::string_view, 3> kAllowed{"identity.toml", "data", "sdcard"};
        std::vector<std::filesystem::path> residue;
        for (std::filesystem::directory_iterator it(impl->directory, error), end; !error && it != end;
             it.increment(error)) {
            const auto name = it->path().filename().string();
            if (name.ends_with(kTemporarySuffix)) {
                residue.push_back(it->path());
                continue;
            }
            // Host file managers leave hidden files (.DS_Store) in any folder they show.
            if (name.starts_with('.')) continue;
            // A Linux WebView profile is host-owned. Never enumerate it as guest storage.
            if (name == "WebKitGTK" && std::filesystem::is_directory(it->symlink_status(error))) continue;
            if (std::find(kAllowed.begin(), kAllowed.end(), name) == kAllowed.end()) {
                throw VfsError(kEinval, "storage contains an unknown entry: " + name);
            }
        }
        if (error) throw VfsError(kEio, "cannot validate storage roots");
        impl->LoadIdentity();
        for (const auto& path : residue) {
            std::filesystem::remove(path, error);
            if (!error) ++impl->temporaries_removed;
        }
        std::vector<std::string> missing_roots;
        for (const auto root_name : {"data", "sdcard"}) {
            const auto status = std::filesystem::symlink_status(impl->directory / root_name, error);
            if (error && error != std::errc::no_such_file_or_directory)
                throw VfsError(kEio, "cannot inspect storage root");
            if (status.type() == std::filesystem::file_type::not_found) {
                missing_roots.emplace_back(root_name);
            } else if (!std::filesystem::is_directory(status)) {
                throw VfsError(kEinval, "storage root is not a directory");
            }
        }
        // Validate identity, layout and all existing roots before repairing any.
        for (const auto& root_name : missing_roots) {
            std::filesystem::create_directory(impl->directory / root_name, error);
            if (error) throw VfsError(kEio, "cannot recreate storage root");
            impl->recreated_semantic_roots.push_back(root_name);
        }
    }
    impl->Load();
    return std::unique_ptr<SandboxStore>(new SandboxStore(std::move(impl)));
}

std::string SandboxStore::EscapeSegment(const std::string_view segment) {
    std::string escaped;
    escaped.reserve(segment.size());
    const bool reserved = IsReservedDeviceName(segment);
    for (std::size_t index = 0; index < segment.size(); ++index) {
        const auto character = segment[index];
        const bool trailing = index + 1 == segment.size();
        const bool trailing_problem = trailing && (character == '.' || character == ' ');
        if (NeedsEscape(character) || trailing_problem || (reserved && index == 0)) {
            AppendEscaped(escaped, character);
        } else {
            escaped.push_back(character);
        }
    }
    return escaped;
}

std::string SandboxStore::UnescapeSegment(const std::string_view segment) {
    std::string decoded;
    decoded.reserve(segment.size());
    for (std::size_t index = 0; index < segment.size(); ++index) {
        if (segment[index] != '%') {
            decoded.push_back(segment[index]);
            continue;
        }
        if (index + 2 >= segment.size()) {
            throw VfsError(kEinval, "sandbox name has a truncated escape");
        }
        const auto high = HexValue(segment[index + 1]);
        const auto low = HexValue(segment[index + 2]);
        if (high < 0 || low < 0) {
            throw VfsError(kEinval, "sandbox name has an invalid escape");
        }
        decoded.push_back(static_cast<char>((high << 4) | low));
        index += 2;
    }
    return decoded;
}

std::vector<SandboxEntry> SandboxStore::Entries() const {
    std::vector<SandboxEntry> snapshot;
    snapshot.reserve(impl_->entries.size());
    for (const auto& [_, entry] : impl_->entries)
        snapshot.push_back(entry);
    return snapshot;
}

std::filesystem::path SandboxStore::HostPath(const std::string_view guest_path) const {
    const auto located = impl_->Locate(guest_path);
    const auto found = impl_->entries.find(located.folded);
    if (found == impl_->entries.end() || found->second.is_directory) {
        throw VfsError(kEnoent, "sandbox file not found");
    }
    return impl_->HostPathFor(found->second.path);
}

std::vector<std::byte> SandboxStore::ReadFile(const std::string_view guest_path) const {
    const auto host = HostPath(guest_path);
    const auto size = impl_->entries.find(impl_->Locate(guest_path).folded)->second.size;
    std::ifstream input(host, std::ios::binary);
    if (!input) throw VfsError(kEio, "cannot open a sandbox file");
    std::vector<std::byte> contents(static_cast<std::size_t>(size));
    if (!contents.empty()) {
        input.read(reinterpret_cast<char*>(contents.data()), static_cast<std::streamsize>(contents.size()));
    }
    if (!input) throw VfsError(kEio, "a sandbox file was truncated");
    return contents;
}

void SandboxStore::WriteFileAtomic(const std::string_view guest_path, const std::span<const std::byte> contents) {
    const auto located = impl_->Locate(guest_path);
    RequireNoReservedSuffix(located.folded);
    const auto existing = impl_->entries.find(located.folded);
    if (existing != impl_->entries.end() && existing->second.is_directory) {
        throw VfsError(kEinval, "sandbox path is a directory");
    }
    const auto removed = existing == impl_->entries.end() ? 0 : existing->second.size;
    impl_->RequireQuota(contents.size(), removed, existing == impl_->entries.end());

    const auto target = impl_->HostPathFor(located.spelled);
    std::error_code error;
    std::filesystem::create_directories(target.parent_path(), error);
    if (error) throw VfsError(kEio, "cannot create a sandbox directory");
    auto temporary = target;
    temporary += std::string(kTemporarySuffix);
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) throw VfsError(kEio, "cannot write a sandbox file");
        if (!contents.empty()) {
            output.write(reinterpret_cast<const char*>(contents.data()), static_cast<std::streamsize>(contents.size()));
        }
        if (!output) throw VfsError(kEio, "cannot write a sandbox file");
    }
    error = hal::ReplaceHostFileAtomic(temporary, target);
    if (error) {
        const auto detail = std::string("cannot replace a sandbox file: guest=") + std::string(guest_path) +
                            " host=" + target.string() + " error=" + std::to_string(error.value()) +
                            " category=" + error.category().name() + " message=" + error.message();
        std::filesystem::remove(temporary, error);
        throw VfsError(kEio, detail);
    }
    impl_->RegisterAncestors(located);
    impl_->used_bytes -= removed;
    impl_->used_bytes += contents.size();
    SandboxEntry entry;
    entry.path = located.spelled;
    entry.size = contents.size();
    impl_->entries.insert_or_assign(located.folded, std::move(entry));
}

void SandboxStore::CreateDirectory(const std::string_view guest_path) {
    const auto located = impl_->Locate(guest_path);
    const bool root = impl_->IsSemanticRoot(located.folded);
    if (!root) RequireNoReservedSuffix(located.folded);
    const auto existing = impl_->entries.find(located.folded);
    if (existing != impl_->entries.end()) {
        if (existing->second.is_directory) return;
        throw VfsError(kEexist, "sandbox path already holds a file");
    }
    // The storage roots and the package's Android/data and Android/obb exist on every device.
    const bool top_level = located.folded == impl_->semantic_roots[0] || located.folded == impl_->semantic_roots[1];
    if (!root) impl_->RequireQuota(0, 0, true);
    std::error_code error;
    std::filesystem::create_directories(impl_->HostPathFor(located.spelled), error);
    if (error) throw VfsError(kEio, "cannot create a sandbox directory");
    if (top_level) return;
    impl_->RegisterAncestors(located);
    SandboxEntry entry;
    entry.path = located.spelled;
    entry.is_directory = true;
    impl_->entries.insert_or_assign(located.folded, std::move(entry));
}

void SandboxStore::Remove(const std::string_view guest_path) {
    const auto located = impl_->Locate(guest_path);
    if (impl_->IsSemanticRoot(located.folded)) throw VfsError(kEbusy, "sandbox semantic root cannot be removed");
    const auto found = impl_->entries.find(located.folded);
    if (found == impl_->entries.end()) return;
    if (found->second.is_directory) {
        const auto prefix = located.folded + "/";
        const auto child = impl_->entries.upper_bound(located.folded);
        if (child != impl_->entries.end() && child->first.starts_with(prefix)) {
            throw VfsError(kEnotempty, "sandbox directory is not empty");
        }
    }
    std::error_code error;
    std::filesystem::remove(impl_->HostPathFor(found->second.path), error);
    if (error) throw VfsError(kEio, "cannot remove a sandbox path");
    impl_->used_bytes -= found->second.size;
    impl_->entries.erase(found);
}

void SandboxStore::Clear(const std::span<const std::string> keep) {
    std::vector<std::string> kept;
    for (const auto& path : keep)
        kept.push_back(impl_->Locate(path).folded);
    const auto under = [](const std::string& path, const std::string& root) {
        return path == root || (path.starts_with(root) && path.size() > root.size() && path[root.size()] == '/');
    };
    const std::array cleared{impl_->semantic_roots[0], impl_->semantic_roots[2]};
    // Deepest first, so a directory is visited after everything below it.
    for (auto it = impl_->entries.end(); it != impl_->entries.begin();) {
        --it;
        const auto& [folded, entry] = *it;
        if (impl_->IsSemanticRoot(folded) ||
            std::ranges::none_of(cleared, [&](const auto& root) { return under(folded, root); }) ||
            std::ranges::any_of(kept, [&](const auto& root) { return under(folded, root) || under(root, folded); }))
            continue;
        std::error_code error;
        std::filesystem::remove(impl_->HostPathFor(entry.path), error);
        if (error) {
            if (entry.is_directory && error == std::errc::directory_not_empty) continue;
            throw VfsError(kEio, "cannot clear a sandbox path");
        }
        impl_->used_bytes -= entry.size;
        it = impl_->entries.erase(it);
    }
}

std::uint64_t SandboxStore::UsedBytes() const {
    return impl_->used_bytes;
}

std::span<const std::string> SandboxStore::SemanticRoots() const {
    return impl_->semantic_roots;
}

std::span<const std::string> SandboxStore::RecreatedSemanticRoots() const {
    return impl_->recreated_semantic_roots;
}

std::uint64_t SandboxStore::FileCount() const {
    return static_cast<std::uint64_t>(impl_->entries.size());
}

std::uint64_t SandboxStore::QuotaBytes() const {
    return impl_->config.byte_quota;
}

std::uint64_t SandboxStore::EntryQuota() const {
    return impl_->config.maximum_files;
}

std::uint64_t SandboxStore::MaximumEncodedNameBytes() {
    return kMaximumSegmentLength;
}

const std::string& SandboxStore::Package() const {
    return impl_->package;
}

const std::string& SandboxStore::InstallationId() const {
    return impl_->installation_id;
}

const std::filesystem::path& SandboxStore::Directory() const {
    return impl_->directory;
}

std::uint64_t SandboxStore::TemporaryFilesRemoved() const {
    return impl_->temporaries_removed;
}

std::string SandboxStore::EnsureAndroidId(const std::span<const std::byte> entropy) {
    if (!impl_->android_id.empty()) return impl_->android_id;
    impl_->android_id = AndroidIdFromEntropy(entropy);
    impl_->WriteIdentity();
    return impl_->android_id;
}

std::optional<std::string> SandboxStore::AndroidId() const {
    if (impl_->android_id.empty()) return std::nullopt;
    return impl_->android_id;
}

std::string SandboxStore::EnsureSerialNumber(const std::span<const std::byte> entropy) {
    if (!impl_->serialno.empty()) return impl_->serialno;
    impl_->serialno = AndroidIdFromEntropy(entropy);  // same 16-hex shape
    impl_->WriteIdentity();
    return impl_->serialno;
}

void SandboxStore::SetIdentity(const std::optional<std::string>& android_id,
                               const std::optional<std::string>& serialno) {
    if ((android_id && !IsAndroidId(*android_id)) || (serialno && !IsAndroidId(*serialno)))
        throw VfsError(kEinval, "device identity must be 16 lowercase hex digits");
    if (android_id) impl_->android_id = *android_id;
    if (serialno) impl_->serialno = *serialno;
    impl_->WriteIdentity();
}

std::optional<std::string> SandboxStore::SerialNumber() const {
    if (impl_->serialno.empty()) return std::nullopt;
    return impl_->serialno;
}

}  // namespace ogplay::runtime
