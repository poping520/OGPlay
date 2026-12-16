// Per-title persistent sandbox storage (SBX-1, ADR-0020).
// Everything here works in a test-owned temporary directory; no test ever
// touches a real user data directory.

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "ogplay/runtime/vfs/sandbox_store.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/hal/fs.h"

#if defined(_WIN32)
#include <windows.h>
#undef CreateDirectory
#include <thread>
#include "ogplay/hal/clock.h"
#endif

namespace {

using namespace ogplay::runtime;

// Unique per test case so parallel CTest runs cannot collide.
struct TemporaryRoot final {
    std::filesystem::path path;

    explicit TemporaryRoot(const std::string& name)
        : path(std::filesystem::temp_directory_path() / ("ogplay-sandbox-" + name)) {
        std::error_code error;
        std::filesystem::remove_all(path, error);
        std::filesystem::create_directories(path, error);
        REQUIRE_FALSE(error);
    }

    ~TemporaryRoot() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }

    TemporaryRoot(const TemporaryRoot&) = delete;
    TemporaryRoot& operator=(const TemporaryRoot&) = delete;
};

[[nodiscard]] std::vector<std::byte> Bytes(const std::string& text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const auto character : text) {
        out.push_back(static_cast<std::byte>(character));
    }
    return out;
}

[[nodiscard]] std::string Text(const std::vector<std::byte>& bytes) {
    std::string out;
    out.reserve(bytes.size());
    for (const auto value : bytes)
        out.push_back(static_cast<char>(value));
    return out;
}

// Takes an lvalue on purpose: the returned pointer borrows from the caller's
// vector, so a temporary argument would dangle.
[[nodiscard]] const SandboxEntry* Find(const std::vector<SandboxEntry>& entries, const std::string& path) {
    const auto found =
        std::find_if(entries.begin(), entries.end(), [&path](const SandboxEntry& entry) { return entry.path == path; });
    return found == entries.end() ? nullptr : &*found;
}

constexpr const char* kPackage = "com.example.game";

}  // namespace

TEST_CASE("sandbox store round-trips its layout across two openings") {
    const TemporaryRoot root("roundtrip");
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        store->WriteFileAtomic("/data/data/com.example.game/files/save0.dat", Bytes("progress"));
        store->CreateDirectory("/sdcard/game/empty");
        CHECK(store->UsedBytes() == 8);
    }

    // Private data omits the repeated package.
    CHECK(std::filesystem::exists(root.path / kPackage / "data" / "files" / "save0.dat"));

    const auto browser = root.path / kPackage / "WebKitGTK";
    REQUIRE(std::filesystem::create_directory(browser));
    std::ofstream(browser / "cookies.sqlite") << "host-only";
    auto reopened = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    const auto entries = reopened->Entries();
    const auto* save = Find(entries, "/data/data/com.example.game/files/save0.dat");
    REQUIRE(save != nullptr);
    CHECK(save->size == 8);
    CHECK_FALSE(save->is_directory);
    const auto* empty = Find(entries, "/sdcard/game/empty");
    REQUIRE(empty != nullptr);
    CHECK(empty->is_directory);
    CHECK(Text(reopened->ReadFile("/data/data/com.example.game/files/save0.dat")) == "progress");
    CHECK(reopened->UsedBytes() == 8);
    // Entries are ordered, so directory enumeration built on this is stable.
    CHECK(std::is_sorted(entries.begin(), entries.end(),
                         [](const SandboxEntry& left, const SandboxEntry& right) { return left.path < right.path; }));
}

TEST_CASE("sandbox store replaces files atomically and clears crash residue") {
    const TemporaryRoot root("atomic");
    const auto target = root.path / kPackage / "sdcard" / "save.dat";
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        store->WriteFileAtomic("/sdcard/save.dat", Bytes("first"));
        store->WriteFileAtomic("/sdcard/save.dat", Bytes("second-longer"));
        CHECK(Text(store->ReadFile("/sdcard/save.dat")) == "second-longer");
        CHECK(store->UsedBytes() == 13);
        // No temporary survives a completed write.
        CHECK_FALSE(std::filesystem::exists(root.path / kPackage / "sdcard" / "save.dat.__ogplay_tmp__"));
    }
    // Simulate a crash mid-write: the temporary is residue, the committed
    // file is intact.
    {
        std::ofstream residue(root.path / kPackage / "sdcard" / "save.dat.__ogplay_tmp__");
        residue << "half";
    }
    auto reopened = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    CHECK(reopened->TemporaryFilesRemoved() == 1);
    CHECK(Text(reopened->ReadFile("/sdcard/save.dat")) == "second-longer");
    CHECK(std::filesystem::exists(target));
}

TEST_CASE("sandbox store escapes host-hostile names without losing bytes") {
    // Windows-illegal characters, the escape marker itself, a trailing dot
    // and a reserved device name all have to survive a round trip.
    const std::vector<std::string> segments{
        "plain.dat",  "a:b",       "q?mark",    "star*", "pipe|",   "quote\"", "less<greater>", "back\\slash",
        "percent%20", "trailing.", "trailing ", "con",   "con.txt", "nul",     "COM1",          "tab\tchar"};
    for (const auto& segment : segments) {
        const auto escaped = SandboxStore::EscapeSegment(segment);
        CAPTURE(segment);
        CAPTURE(escaped);
        CHECK(SandboxStore::UnescapeSegment(escaped) == segment);
        // Nothing a host filesystem refuses may survive into the host name.
        CHECK(escaped.find('/') == std::string::npos);
        CHECK(escaped.find('\\') == std::string::npos);
        CHECK(escaped.find(':') == std::string::npos);
        CHECK(escaped.back() != '.');
        CHECK(escaped.back() != ' ');
    }
    // A reserved device name never reaches the host verbatim.
    CHECK(SandboxStore::EscapeSegment("con") != "con");
    CHECK(SandboxStore::EscapeSegment("console.dat") == "console.dat");
}

TEST_CASE("sandbox store persists escaped names across openings") {
    const TemporaryRoot root("escape");
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        store->WriteFileAtomic("/sdcard/weird/a:b?c*/con", Bytes("x"));
    }
    auto reopened = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    const auto entries = reopened->Entries();
    REQUIRE(Find(entries, "/sdcard/weird/a:b?c*/con") != nullptr);
    CHECK(Text(reopened->ReadFile("/sdcard/weird/a:b?c*/con")) == "x");
}

TEST_CASE("sandbox store refuses to escape its own root") {
    const TemporaryRoot root("traversal");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    CHECK_THROWS_AS(store->WriteFileAtomic("/sdcard/../../escape", Bytes("x")), VfsError);
    CHECK_THROWS_AS(store->WriteFileAtomic("relative/path", Bytes("x")), VfsError);
    // The temporary suffix is an implementation name, not a guest path.
    CHECK_THROWS_AS(store->WriteFileAtomic("/sdcard/x.__ogplay_tmp__", Bytes("x")), VfsError);
}

TEST_CASE("sandbox store enforces byte and file quotas with -ENOSPC") {
    const TemporaryRoot root("quota");
    SandboxConfig config;
    config.byte_quota = 16;
    config.maximum_files = 3;
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage, config);

    store->WriteFileAtomic("/sdcard/a", Bytes("0123456789"));
    // Rewriting the same path only counts its new size, not both.
    store->WriteFileAtomic("/sdcard/a", Bytes("0123456789ab"));
    CHECK(store->UsedBytes() == 12);
    try {
        store->WriteFileAtomic("/sdcard/b", Bytes("12345"));
        FAIL("quota overrun must not be accepted");
    } catch (const VfsError& error) {
        CHECK(error.ErrorNumber() == 28);  // -ENOSPC, like a full sdcard
    }
    CHECK(store->UsedBytes() == 12);

    store->WriteFileAtomic("/sdcard/b", Bytes("1234"));
    store->WriteFileAtomic("/sdcard/c", Bytes(""));
    try {
        store->WriteFileAtomic("/sdcard/d", Bytes(""));
        FAIL("file count overrun must not be accepted");
    } catch (const VfsError& error) {
        CHECK(error.ErrorNumber() == 28);
    }
}

TEST_CASE("sandbox store removes only empty directories") {
    const TemporaryRoot root("remove");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    store->CreateDirectory("/sdcard/dir");
    store->WriteFileAtomic("/sdcard/dir/file", Bytes("body"));
    CHECK(store->UsedBytes() == 4);
    try {
        store->Remove("/sdcard/dir");
        FAIL("a non-empty directory must not be removed");
    } catch (const VfsError& error) {
        CHECK(error.ErrorNumber() == 39);  // -ENOTEMPTY
    }
    store->Remove("/sdcard/dir/file");
    // The file is gone for good: no bytes, no host name, nothing to read back.
    CHECK(store->UsedBytes() == 0);
    CHECK_FALSE(std::filesystem::exists(root.path / kPackage / "sdcard" / "dir" / "file"));
    CHECK_THROWS_AS(static_cast<void>(store->ReadFile("/sdcard/dir/file")), VfsError);
    store->Remove("/sdcard/dir");
    CHECK(store->Entries().empty());
    CHECK_FALSE(std::filesystem::exists(root.path / kPackage / "sdcard" / "dir"));
    // Removing an absent path is already done.
    CHECK_NOTHROW(store->Remove("/sdcard/dir"));
}

TEST_CASE("sandbox store rejects an identity.toml it did not write") {
    const TemporaryRoot root("meta");
    const auto directory = root.path / kPackage;
    {
        const auto store = SandboxStore::Open(directory, kPackage, kPackage);
    }
    const auto meta = directory / "identity.toml";
    for (const std::string text : {"schema = 99\npackage = \"" + std::string(kPackage) + "\"\n",
                                   std::string("schema = 1\npackage = \"other.package\"\n"),
                                   "schema = 1\npackage = \"" + std::string(kPackage) + "\"\nfuture_key = 1\n",
                                   "schema = not-a-number\npackage = \"" + std::string(kPackage) + "\"\n",
                                   "schema = 1\npackage = \"" + std::string(kPackage) + "\"\nandroid_id = \"ABC\"\n"}) {
        CAPTURE(text);
        std::ofstream(meta, std::ios::trunc) << text;
        CHECK_THROWS_AS(static_cast<void>(SandboxStore::Open(directory, kPackage, kPackage)), VfsError);
    }
    std::filesystem::remove(meta);
    CHECK_THROWS_AS(static_cast<void>(SandboxStore::Open(directory, kPackage, kPackage)), VfsError);
}

TEST_CASE("sandbox store rejects ASCII case-folding conflicts on attach") {
    const TemporaryRoot root("case-conflict");
    {
        const auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    }
    const auto directory = root.path / kPackage / "sdcard";
    // %53 decodes to uppercase S, so these host names are distinct even on
    // Windows but collapse to one guest path under the VFS ASCII rule.
    std::ofstream(directory / "%53ave.dat") << "upper";
    std::ofstream(directory / "save.dat") << "lower";
    CHECK_THROWS_AS(static_cast<void>(SandboxStore::Open(root.path / kPackage, kPackage, kPackage)), VfsError);
}

TEST_CASE("sandbox store mirrors data/data and sdcard and keeps existing spellings") {
    const TemporaryRoot root("semantic-roots");
    const auto directory = root.path / kPackage;
    auto store = SandboxStore::Open(directory, kPackage, kPackage);
    store->WriteFileAtomic("/data/data/com.example.game/files/internal.dat", Bytes("i"));
    store->WriteFileAtomic("/sdcard/Android/data/com.example.game/files/external.dat", Bytes("e"));
    store->WriteFileAtomic("/sdcard/android/obb/com.example.game/main.obb", Bytes("o"));
    store->WriteFileAtomic("/sdcard/shared.dat", Bytes("s"));

    CHECK(std::filesystem::exists(directory / "data" / "files" / "internal.dat"));
    CHECK(std::filesystem::exists(directory / "sdcard" / "Android" / "data" / kPackage / "files" / "external.dat"));
    CHECK(std::filesystem::exists(directory / "sdcard" / "shared.dat"));
    // A later name below an existing directory reuses that directory, whatever the guest's case.
    std::vector<std::string> android;
    for (const auto& item : std::filesystem::directory_iterator(directory / "sdcard"))
        android.push_back(item.path().filename().string());
    CHECK(std::ranges::count(android, std::string("Android")) == 1);
    CHECK(std::ranges::count(android, std::string("android")) == 0);
    CHECK(std::filesystem::exists(directory / "sdcard" / "Android" / "obb" / kPackage / "main.obb"));
    CHECK(store->HostPath("/SDCARD/shared.dat") == directory / "sdcard" / "shared.dat");

    auto reopened = SandboxStore::Open(directory, kPackage, kPackage);
    const auto entries = reopened->Entries();
    CHECK(Find(entries, "/data/data/com.example.game/files/internal.dat") != nullptr);
    CHECK(Find(entries, "/sdcard/Android/data/com.example.game/files/external.dat") != nullptr);
    CHECK(Find(entries, "/sdcard/Android/obb/com.example.game/main.obb") != nullptr);
    CHECK(Find(entries, "/sdcard/shared.dat") != nullptr);
    CHECK(reopened->InstallationId() == kPackage);
    CHECK_THROWS_AS(store->WriteFileAtomic("/data/data/other.package/x", Bytes("x")), VfsError);
}

TEST_CASE("sandbox store semantic roots survive mkdir and reject deletion with EBUSY") {
    const TemporaryRoot root("semantic-root-lifetime");
    const auto directory = root.path / kPackage;
    auto store = SandboxStore::Open(directory, kPackage, kPackage, {.maximum_files = 1});
    const std::array paths{"/DATA/data/COM.EXAMPLE.GAME/.", "/sdcard/Android/data/com.example.game/",
                           "/sdcard/Android/obb/com.example.game", "/SDCARD/"};
    const std::array host_paths{"data", "sdcard/Android/data/com.example.game", "sdcard/Android/obb/com.example.game",
                                "sdcard"};
    const auto rejects_busy = [](const auto& action) {
        try {
            action();
            FAIL("semantic root deletion succeeded");
        } catch (const VfsError& error) {
            CHECK(error.ErrorNumber() == 16);
        }
    };
    for (std::size_t i = 0; i < paths.size(); ++i) {
        CAPTURE(paths[i]);
        // Roots never count against the quota, even when it is full.
        store->CreateDirectory(paths[i]);
        store->CreateDirectory(paths[i]);
        rejects_busy([&] { store->Remove(paths[i]); });
        CHECK(std::filesystem::is_directory(directory / host_paths[i]));
        store.reset();
        store = SandboxStore::Open(directory, kPackage, kPackage, {.maximum_files = 1});
        CHECK(store->RecreatedSemanticRoots().empty());
    }
}

TEST_CASE("sandbox store recreates missing roots without changing surviving data") {
    for (const auto* missing : {"data", "sdcard"}) {
        CAPTURE(missing);
        const TemporaryRoot root(std::string("recover-") + missing);
        const auto directory = root.path / kPackage;
        const auto survivor = std::string(missing) == "data" ? "/sdcard/save" : "/data/data/com.example.game/save";
        {
            auto store = SandboxStore::Open(directory, kPackage, kPackage);
            store->WriteFileAtomic(survivor, Bytes("progress"));
        }
        std::ifstream before(directory / "identity.toml");
        const std::string identity{std::istreambuf_iterator<char>(before), {}};
        REQUIRE(std::filesystem::remove(directory / missing));
        auto reopened = SandboxStore::Open(directory, kPackage, kPackage);
        CHECK(std::filesystem::is_directory(directory / missing));
        REQUIRE(reopened->RecreatedSemanticRoots().size() == 1);
        CHECK(reopened->RecreatedSemanticRoots().front() == missing);
        CHECK(Text(reopened->ReadFile(survivor)) == "progress");
        std::ifstream after(directory / "identity.toml");
        CHECK(std::string(std::istreambuf_iterator<char>(after), {}) == identity);
        reopened.reset();
        CHECK(SandboxStore::Open(directory, kPackage, kPackage)->RecreatedSemanticRoots().empty());
    }
}

TEST_CASE("sandbox store does not repair unknown layouts or replace a root file") {
    const TemporaryRoot root("invalid-recovery");
    const auto directory = root.path / kPackage;
    {
        auto store = SandboxStore::Open(directory, kPackage, kPackage);
    }
    const auto data = directory / "data";
    REQUIRE(std::filesystem::remove(data));
    for (const auto* unknown : {"fs", "internal", "meta.toml"}) {
        CAPTURE(unknown);
        std::filesystem::create_directory(directory / unknown);
        CHECK_THROWS_AS(static_cast<void>(SandboxStore::Open(directory, kPackage, kPackage)), VfsError);
        CHECK_FALSE(std::filesystem::exists(data));
        std::filesystem::remove(directory / unknown);
    }
    std::ofstream(directory / "WebKitGTK") << "not a profile";
    CHECK_THROWS_AS(static_cast<void>(SandboxStore::Open(directory, kPackage, kPackage)), VfsError);
    REQUIRE(std::filesystem::remove(directory / "WebKitGTK"));
    // Hidden files a host file manager leaves behind are not layout.
    std::ofstream(directory / ".DS_Store") << "finder";
    CHECK_NOTHROW(static_cast<void>(SandboxStore::Open(directory, kPackage, kPackage)));
    REQUIRE(std::filesystem::remove(data));
    std::ofstream(data) << "keep";
    CHECK_THROWS_AS(static_cast<void>(SandboxStore::Open(directory, kPackage, kPackage)), VfsError);
    CHECK(std::filesystem::is_regular_file(data));
}

TEST_CASE("same-package installation instances isolate saves and ANDROID_ID") {
    const TemporaryRoot root("instance-isolation");
    constexpr std::array<std::byte, 8> first_id{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4},
                                                std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};
    constexpr std::array<std::byte, 8> second_id{std::byte{8}, std::byte{7}, std::byte{6}, std::byte{5},
                                                 std::byte{4}, std::byte{3}, std::byte{2}, std::byte{1}};
    {
        auto first = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        auto second = SandboxStore::Open(root.path / "com.example.game-2", "com.example.game-2", kPackage);
        first->WriteFileAtomic("/data/data/com.example.game/files/save.dat", Bytes("one"));
        second->WriteFileAtomic("/data/data/com.example.game/files/save.dat", Bytes("two"));
        CHECK(first->EnsureAndroidId(first_id) != second->EnsureAndroidId(second_id));
    }
    auto first = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    auto second = SandboxStore::Open(root.path / "com.example.game-2", "com.example.game-2", kPackage);
    CHECK(first->ReadFile("/data/data/com.example.game/files/save.dat") == Bytes("one"));
    CHECK(second->ReadFile("/data/data/com.example.game/files/save.dat") == Bytes("two"));
    CHECK(first->AndroidId() != second->AndroidId());
    CHECK_THROWS_AS(static_cast<void>(SandboxStore::Open(root.path / kPackage, "com.example.game-2", "other.package")),
                    VfsError);
    CHECK_THROWS_AS(static_cast<void>(SandboxStore::Create(root.path / kPackage, kPackage, kPackage)), VfsError);
}

TEST_CASE("sandbox store creates and preserves one API 19 ANDROID_ID") {
    const TemporaryRoot root("android-id");
    constexpr std::array<std::byte, 8> first{std::byte{0x01}, std::byte{0x23}, std::byte{0x45}, std::byte{0x67},
                                             std::byte{0x89}, std::byte{0xab}, std::byte{0xcd}, std::byte{0xef}};
    constexpr std::array<std::byte, 8> ignored{std::byte{0xff}, std::byte{0xee}, std::byte{0xdd}, std::byte{0xcc},
                                               std::byte{0xbb}, std::byte{0xaa}, std::byte{0x99}, std::byte{0x88}};

    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        CHECK(store->EnsureAndroidId(first) == "0123456789abcdef");
        CHECK(store->EnsureAndroidId(ignored) == "0123456789abcdef");
    }
    auto reopened = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    CHECK(reopened->EnsureAndroidId(ignored) == "0123456789abcdef");

    std::ifstream input(root.path / kPackage / "identity.toml");
    const std::string meta{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    CHECK(meta.find("schema = 1") != std::string::npos);
    CHECK(meta.find("android_id = \"0123456789abcdef\"") != std::string::npos);
    const TemporaryRoot invalid_root("android-id-invalid");
    auto invalid = SandboxStore::Open(invalid_root.path / kPackage, kPackage, kPackage);
    CHECK_THROWS_AS(static_cast<void>(invalid->EnsureAndroidId(std::span{first}.first(7))), VfsError);
}

TEST_CASE("sandbox store creates and preserves one serial number apart from ANDROID_ID") {
    const TemporaryRoot root("serialno");
    constexpr std::array<std::byte, 8> android{std::byte{0x01}, std::byte{0x23}, std::byte{0x45}, std::byte{0x67},
                                               std::byte{0x89}, std::byte{0xab}, std::byte{0xcd}, std::byte{0xef}};
    constexpr std::array<std::byte, 8> serial{std::byte{0x4d}, std::byte{0xf1}, std::byte{0x2a}, std::byte{0x00},
                                              std::byte{0x9c}, std::byte{0x3e}, std::byte{0x71}, std::byte{0x05}};
    constexpr std::array<std::byte, 8> ignored{std::byte{0xff}, std::byte{0xee}, std::byte{0xdd}, std::byte{0xcc},
                                               std::byte{0xbb}, std::byte{0xaa}, std::byte{0x99}, std::byte{0x88}};
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        CHECK_FALSE(store->SerialNumber().has_value());
        CHECK(store->EnsureAndroidId(android) == "0123456789abcdef");
        CHECK(store->EnsureSerialNumber(serial) == "4df12a009c3e7105");
        CHECK(store->EnsureSerialNumber(ignored) == "4df12a009c3e7105");
    }
    auto reopened = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    CHECK(reopened->SerialNumber() == "4df12a009c3e7105");
    CHECK(reopened->AndroidId() == "0123456789abcdef");
    std::ifstream input(root.path / kPackage / "identity.toml");
    const std::string meta{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    CHECK(meta.find("serialno = \"4df12a009c3e7105\"") != std::string::npos);
    input.close();
    std::ofstream(root.path / kPackage / "identity.toml", std::ios::trunc)
        << "schema = 1\npackage = \"" << kPackage << "\"\nserialno = \"NOT-HEX\"\n";
    CHECK_THROWS_AS(static_cast<void>(SandboxStore::Open(root.path / kPackage, kPackage, kPackage)), VfsError);
}

TEST_CASE("sandbox store clears app data like Android and keeps shared storage and its identity") {
    const TemporaryRoot root("clear");
    const auto directory = root.path / kPackage;
    constexpr std::array<std::byte, 8> entropy{std::byte{0x01}, std::byte{0x23}, std::byte{0x45}, std::byte{0x67},
                                               std::byte{0x89}, std::byte{0xab}, std::byte{0xcd}, std::byte{0xef}};
    {
        auto store = SandboxStore::Open(directory, kPackage, kPackage);
        static_cast<void>(store->EnsureAndroidId(entropy));
        store->WriteFileAtomic("/data/data/com.example.game/shared_prefs/progress.xml", Bytes("level=9"));
        store->WriteFileAtomic("/sdcard/Android/data/com.example.game/files/cache.bin", Bytes("cache"));
        store->WriteFileAtomic("/sdcard/Android/data/com.example.game/pack/level.bin", Bytes("level"));
        store->WriteFileAtomic("/sdcard/Android/obb/com.example.game/main.obb", Bytes("obb"));
        store->WriteFileAtomic("/sdcard/vendor/profile.sav", Bytes("profile"));
        const std::array keep{std::string("/sdcard/android/data/com.example.game/pack")};
        store->Clear(keep);
        for (const auto* gone : {"/data/data/com.example.game/shared_prefs/progress.xml",
                                 "/sdcard/Android/data/com.example.game/files/cache.bin"})
            CHECK_THROWS_AS(static_cast<void>(store->ReadFile(gone)), VfsError);
        CHECK(Text(store->ReadFile("/sdcard/Android/data/com.example.game/pack/level.bin")) == "level");
        CHECK(Text(store->ReadFile("/sdcard/Android/obb/com.example.game/main.obb")) == "obb");
        CHECK(Text(store->ReadFile("/sdcard/vendor/profile.sav")) == "profile");
        CHECK(store->UsedBytes() == 5 + 3 + 7);
        // Still a working store after clearing.
        store->WriteFileAtomic("/data/data/com.example.game/files/new.sav", Bytes("fresh"));
        store->Clear();
        CHECK_THROWS_AS(static_cast<void>(store->ReadFile("/sdcard/Android/data/com.example.game/pack/level.bin")),
                        VfsError);
    }
    CHECK(std::filesystem::is_empty(directory / "data"));
    CHECK(std::filesystem::is_empty(directory / "sdcard" / "Android" / "data" / kPackage));
    auto reopened = SandboxStore::Open(directory, kPackage, kPackage);
    CHECK(reopened->AndroidId() == std::optional<std::string>{"0123456789abcdef"});
    CHECK(Text(reopened->ReadFile("/sdcard/vendor/profile.sav")) == "profile");
    CHECK(reopened->RecreatedSemanticRoots().empty());
}

TEST_CASE("sandbox store rejects an unusable package key") {
    const TemporaryRoot root("package");
    CHECK_THROWS_AS(static_cast<void>(SandboxStore::Open(root.path / "x", "", "")), VfsError);
    CHECK_THROWS_AS(static_cast<void>(SandboxStore::Open(root.path / "x", "../escape", "../escape")), VfsError);
    CHECK_THROWS_AS(static_cast<void>(SandboxStore::Open(root.path / "x", "with/slash", "with/slash")), VfsError);
    CHECK_THROWS_AS(static_cast<void>(SandboxStore::Open(root.path / "x", ".leading", ".leading")), VfsError);
}

#if defined(_WIN32)
TEST_CASE("sandbox store Windows atomic replacement retains open readers and rejects nonsharing handles") {
    const TemporaryRoot root("windows-replace");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    const std::string guest = "/data/data/com.example.game/save.dat";
    store->WriteFileAtomic(guest, Bytes("original"));
    const auto target = store->HostPath(guest);
    auto reader = ogplay::hal::OpenHostReadFile(target);
    auto mapping = reader->Map();
    REQUIRE(mapping.bytes.size() == 8);
    store->WriteFileAtomic(guest, Bytes("committed"));
    CHECK(Text(store->ReadFile(guest)) == "committed");
    CHECK(store->UsedBytes() == 9);
    std::array<std::byte, 8> old{};
    REQUIRE(reader->ReadAt(0, old) == old.size());
    CHECK(Text({old.begin(), old.end()}) == "original");
    CHECK(std::string(reinterpret_cast<const char*>(mapping.bytes.data()), mapping.bytes.size()) == "original");

    const auto blocked = CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(blocked != INVALID_HANDLE_VALUE);
    try {
        store->WriteFileAtomic(guest, Bytes("must not commit"));
        FAIL_CHECK("a handle without FILE_SHARE_DELETE must prevent replacement");
    } catch (const VfsError& error) {
        CHECK(error.ErrorNumber() == 5);
        CHECK(std::string(error.what()).find("error=32") != std::string::npos);
    }
    CHECK(Text(store->ReadFile(guest)) == "committed");
    CHECK(store->UsedBytes() == 9);
    CHECK_FALSE(std::filesystem::exists(target.string() + ".__ogplay_tmp__"));
    REQUIRE(CloseHandle(blocked));
    store->WriteFileAtomic(guest, Bytes("after release"));
    CHECK(Text(store->ReadFile(guest)) == "after release");
}

TEST_CASE("sandbox store Windows atomic replacement retries temporary sharing contention") {
    const TemporaryRoot root("windows-replace-retry");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    const std::string guest = "/sdcard/save.dat";
    store->WriteFileAtomic(guest, Bytes("old"));
    const auto target = store->HostPath(guest);
    const auto blocked = CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(blocked != INVALID_HANDLE_VALUE);
    std::jthread release([blocked] {
        ogplay::hal::SleepPreciseNs(35'000'000);
        CloseHandle(blocked);
    });
    store->WriteFileAtomic(guest, Bytes("new"));
    CHECK(Text(store->ReadFile(guest)) == "new");
    CHECK(store->UsedBytes() == 3);
}
#endif
