#include <doctest/doctest.h>

#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/app/game_data.h"
#include "zip_fixture.h"

namespace {
using namespace ogplay::app;
namespace fs = std::filesystem;
using ogplay::test::WriteZip;

constexpr std::string_view kPackage = "org.example.game";
constexpr std::string_view kExportedAt = "2026-12-30T04:05:06Z";

void Write(const fs::path& path, std::string_view text) {
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    REQUIRE(output.good());
}

std::string Read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

// A library with one game whose data holds an old save.
struct Fixture final {
    fs::path root = fs::temp_directory_path() /
                    ("ogplay-game-data-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                     "-" + std::to_string(Next()));
    LibraryStore store{root / "library-root"};
    std::string id;

    explicit Fixture(std::string_view package = kPackage) {
        Write(root / "source.apk", "apk");
        LibraryImport request;
        request.source_apk = root / "source.apk";
        request.metadata = {.package = std::string(package),
                            .display_name = "Game",
                            .version_code = 42,
                            .version_name = "1.2",
                            .imported_at = "2026-08-13T12:00:00Z"};
        id = store.Import(request);
        Write(Data() / "files/old.sav", "old");
        SetIdentity("1111111111111111", "2222222222222222");
    }

    ~Fixture() {
        std::error_code error;
        fs::remove_all(root, error);
    }

    static std::uint64_t Next() {
        static std::atomic<std::uint64_t> sequence{};
        return sequence.fetch_add(1);
    }

    fs::path Entry() const { return store.EntriesRoot() / id; }

    fs::path Data() const { return LibraryStoragePath(Entry()) / "data"; }

    std::string Identity() const { return Read(LibraryStoragePath(Entry()) / "identity.toml"); }

    bool HasIdentity(std::string_view value) const { return Identity().find(value) != std::string::npos; }

    void SetIdentity(std::string_view android_id, std::string_view serial) const {
        Write(LibraryStoragePath(Entry()) / "identity.toml",
              "schema = 1\npackage = \"" + store.LoadEntries().front().metadata->package + "\"\nandroid_id = \"" +
                  std::string(android_id) + "\"\nserialno = \"" + std::string(serial) + "\"\n");
    }

    bool Import(GameDataSource& source, const GameDataCandidate& candidate, bool other = false, bool identity = true) {
        return ImportGameData(store, id, StagedGameData(store.Root(), kPackage, source, candidate, other, nullptr),
                              identity);
    }

    bool Import(const fs::path& path) {
        const auto source = GameDataSource::Open(path, kPackage, store.Root());
        REQUIRE_FALSE(source->Candidates().empty());
        return Import(*source, source->Candidates().front());
    }
};

struct TarMember final {
    std::string name;
    std::string content;
    char type{'0'};
};

std::string TarHeader(const std::string& name, std::size_t size, char type) {
    std::string header(512, '\0');
    header.replace(0, std::min<std::size_t>(name.size(), 100), name.substr(0, 100));
    char number[12]{};
    std::snprintf(number, sizeof number, "%011o", static_cast<unsigned>(size));
    header.replace(124, 11, number);
    header[156] = type;
    header.replace(257, 6, std::string("ustar\0", 6));
    header.replace(148, 8, "        ");
    unsigned sum = 0;
    for (const char byte : header)
        sum += static_cast<unsigned char>(byte);
    char checksum[8]{};
    std::snprintf(checksum, sizeof checksum, "%06o", sum);
    header.replace(148, 7, std::string(checksum, 7));
    return header;
}

std::string Tar(const std::vector<TarMember>& members) {
    std::string tar;
    for (const auto& member : members) {
        tar += TarHeader(member.name, member.content.size(), member.type) + member.content;
        tar.resize((tar.size() + 511) / 512 * 512);
    }
    return tar + std::string(1024, '\0');
}

void WriteGzip(const fs::path& path, const std::string& bytes) {
    std::string packed(compressBound(static_cast<uLong>(bytes.size())) + 64, '\0');
    z_stream stream{};
    REQUIRE(deflateInit2(&stream, 6, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    auto input = bytes;
    stream.next_in = reinterpret_cast<Bytef*>(input.data());
    stream.avail_in = static_cast<uInt>(input.size());
    stream.next_out = reinterpret_cast<Bytef*>(packed.data());
    stream.avail_out = static_cast<uInt>(packed.size());
    REQUIRE(deflate(&stream, Z_FINISH) == Z_STREAM_END);
    packed.resize(stream.total_out);
    deflateEnd(&stream);
    Write(path, packed);
}

std::vector<TarMember> TitaniumMembers(const std::string& save) {
    const std::string base = "data/data/org.example.game/./";
    return {{base, "", '5'},
            {base + "files/", "", '5'},
            {base + "databases/", "", '5'},
            {base + "databases/game.db", save},
            {base + "lib", "", '2'}};
}
}  // namespace

TEST_CASE("game data comes out of a Titanium Backup, empty folders included, and can be undone") {
    Fixture fixture;
    const auto backup = fixture.root / "org.example.game-20121230-161552.tar.gz";
    WriteGzip(backup, Tar(TitaniumMembers("new")));
    const auto source = GameDataSource::Open(backup, kPackage, fixture.store.Root());
    REQUIRE(source->Candidates().size() == 1);
    const auto candidate = source->Candidates().front();
    CHECK(candidate.root == "data/data/org.example.game");
    CHECK(candidate.package == kPackage);
    CHECK(candidate.files == 1);
    CHECK(source->Skipped() == 1);
    CHECK(fixture.Import(*source, candidate));
    CHECK(Read(fixture.Data() / "databases/game.db") == "new");
    CHECK(fs::is_directory(fixture.Data() / "files"));
    CHECK_FALSE(fs::exists(fixture.Data() / "files/old.sav"));
    CHECK(CanUndoGameDataImport(fixture.Entry()));
    // The backup says nothing about the device, so the instance keeps its own identity.
    CHECK(fixture.HasIdentity("1111111111111111"));

    UndoGameDataImport(fixture.store, fixture.id);
    CHECK(Read(fixture.Data() / "files/old.sav") == "old");
    CHECK_FALSE(fs::exists(fixture.Data() / "databases"));
    CHECK_FALSE(CanUndoGameDataImport(fixture.Entry()));
    CHECK_THROWS_AS(UndoGameDataImport(fixture.store, fixture.id), LibraryError);
}

TEST_CASE("tar.gz reading: long names, damage and paths that leave the archive") {
    Fixture fixture;
    const auto path = fixture.root / "data.tar.gz";
    const std::string base = "data/data/org.example.game/files/";
    const std::string deep = base + std::string(90, 'd') + "/" + std::string(80, 'f');
    SUBCASE("GNU long name and pax path, with names Android allows and hosts do not") {
        const std::string pax_path = base + std::string(120, 'p') + "/a:b\\c";
        std::string record = " path=" + pax_path + "\n";
        record = std::to_string(record.size() + 3) + record;
        WriteGzip(path, Tar({{"././@LongLink", deep + std::string(1, '\0'), 'L'},
                             {deep.substr(0, 100), "long"},
                             {"PaxHeader", record, 'x'},
                             {"short", "pax"}}));
        fixture.Import(path);
        CHECK(Read(fixture.Data() / "files" / std::string(90, 'd') / std::string(80, 'f')) == "long");
        CHECK(Read(fixture.Data() / "files" / std::string(120, 'p') / "a%3Ab%5Cc") == "pax");
    }
    SUBCASE("cut short") {
        WriteGzip(path, Tar(TitaniumMembers(std::string(4000, 'x'))));
        const auto whole = Read(path);
        Write(path, whole.substr(0, whole.size() - 12));
        CHECK_THROWS_AS(static_cast<void>(GameDataSource::Open(path, kPackage, fixture.store.Root())), LibraryError);
    }
    SUBCASE("a flipped byte") {
        WriteGzip(path, Tar(TitaniumMembers("new")));
        auto bytes = Read(path);
        bytes[bytes.size() - 6] = static_cast<char>(bytes[bytes.size() - 6] ^ 1);
        Write(path, bytes);
        CHECK_THROWS_AS(static_cast<void>(GameDataSource::Open(path, kPackage, fixture.store.Root())), LibraryError);
    }
    SUBCASE("parent directory") {
        WriteGzip(path, Tar({{base + "../../../../evil", "x"}}));
        CHECK_THROWS_AS(static_cast<void>(GameDataSource::Open(path, kPackage, fixture.store.Root())), LibraryError);
    }
    SUBCASE("other formats are named as unsupported") {
        Write(path, "BZh91AY&SY");
        CHECK_THROWS_WITH_AS(static_cast<void>(GameDataSource::Open(path, kPackage, fixture.store.Root())),
                             doctest::Contains("unsupported game data format"), LibraryError);
        Write(path, "TB_ARMOR_V1\nAAAA");
        CHECK_THROWS_WITH_AS(static_cast<void>(GameDataSource::Open(path, kPackage, fixture.store.Root())),
                             doctest::Contains("encrypted"), LibraryError);
    }
    CHECK(fixture.store.LoadEntries().size() == 1);
}

TEST_CASE("the game data root is recognized, and left to the user when it is not certain") {
    Fixture fixture;
    const auto zip = fixture.root / "data.zip";
    const auto open = [&](const std::vector<std::string>& names) {
        std::vector<ogplay::test::ZipMember> members;
        for (const auto& name : names)
            members.push_back({name, "x"});
        WriteZip(zip, members);
        return GameDataSource::Open(zip, kPackage, fixture.store.Root());
    };
    SUBCASE("data/user/0 of a newer Android, below a wrapper") {
        const auto source = open({"backup/data/user/0/org.example.game/files/a"});
        REQUIRE(source->Candidates().size() == 1);
        CHECK(source->Candidates().front().root == "backup/data/user/0/org.example.game");
    }
    SUBCASE("a package directory with private directories") {
        const auto source = open({"org.example.game/shared_prefs/a.xml", "org.example.game/files/b", "readme.txt"});
        REQUIRE(source->Candidates().size() == 1);
        CHECK(source->Candidates().front().root == "org.example.game");
        CHECK(source->Candidates().front().files == 2);
    }
    SUBCASE("the directories themselves, with a macOS archive's own additions") {
        const auto source = open({"save/shared_prefs/a.xml", "save/.DS_Store", "__MACOSX/save/._a"});
        REQUIRE(source->Candidates().size() == 1);
        CHECK(source->Candidates().front().root == "save");
        CHECK(source->Candidates().front().package.empty());
        CHECK(source->Candidates().front().files == 1);
    }
    SUBCASE("a data pack directory named like the package") {
        CHECK(open({"org.example.game/files/data/a.pak"})->Candidates().empty());
        CHECK(open({"Android/data/org.example.game/databases/a"})->Candidates().empty());
        const auto source = open({"org.example.game/files/data/a.pak"});
        const auto listed = source->List("org.example.game");
        REQUIRE(listed);
        CHECK(listed->front().name == "files");
        CHECK(listed->front().directory);
        CHECK_FALSE(source->List("missing"));
        CHECK(source->At("org.example.game").files == 1);
        CHECK_THROWS_AS(static_cast<void>(source->At("missing")), LibraryError);
    }
    SUBCASE("another app's data needs an explicit yes, and hides beside the game's own") {
        auto source = open({"data/data/org.other.app/files/a"});
        REQUIRE(source->Candidates().size() == 1);
        const auto other = source->Candidates().front();
        CHECK_THROWS_AS(fixture.Import(*source, other), LibraryError);
        CHECK(Read(fixture.Data() / "files/old.sav") == "old");
        CHECK(fixture.Import(*source, other, true));
        source = open({"data/data/org.other.app/files/a", "data/data/org.example.game/files/b"});
        REQUIRE(source->Candidates().size() == 1);
        CHECK(source->Candidates().front().package == kPackage);
    }
    SUBCASE("names that differ only in case cannot both be stored") {
        auto source = open({"data/data/org.example.game/files/a", "data/data/org.example.game/Files/b"});
        CHECK_THROWS_WITH_AS(fixture.Import(*source, source->Candidates().front()),
                             doctest::Contains("differ only in letter case"), LibraryError);
    }
}

TEST_CASE("backups lying beside a game are found, the newest first, and kept out of its data pack") {
    Fixture fixture;
    const auto folder = fixture.root / "pack";
    WriteGzip(folder / "TitaniumBackup/org.example.game-20120101-000000.tar.gz", Tar(TitaniumMembers("older")));
    WriteGzip(folder / "TitaniumBackup/org.example.game-20121230-161552.tar.gz", Tar(TitaniumMembers("newer")));
    WriteGzip(folder / "TitaniumBackup/org.other.app-20130101-000000.tar.gz", Tar(TitaniumMembers("other")));
    Write(folder / "TitaniumBackup/org.example.game-20121230-161552.properties", "sys_ro.serialno=X");
    Write(folder / "org.example.game/files/a.pak", "pack");
    std::shared_ptr<ImportSource> files = OpenDataDirectory(folder, fixture.store.Root(), true);
    const auto attached = GameDataSource::FindAttached(files, kPackage, fixture.store.Root());
    REQUIRE(attached);
    REQUIRE(attached->Candidates().size() == 2);
    CHECK(attached->Candidates().front().archive == "TitaniumBackup/org.example.game-20121230-161552.tar.gz");
    auto plan = PlanArchive(files->Files(), kPackage);
    ExcludeGameData(plan, files->Files(), *attached);
    CHECK(plan.data.size() == 1);
    REQUIRE(plan.extras.size() == 1);
    CHECK(plan.extras.front().members.size() == 1);  // the other app's backup is still just a file
    CHECK(fixture.Import(*attached, attached->Candidates().front()));
    CHECK(Read(fixture.Data() / "databases/game.db") == "newer");

    CHECK_FALSE(GameDataSource::FindAttached(OpenDataDirectory(folder / "org.example.game", fixture.store.Root()),
                                             kPackage, fixture.store.Root()));
}

TEST_CASE("an export imports back unchanged with the device identity") {
    Fixture fixture;
    Write(fixture.Data() / "files/a%3Ab%25.dat", std::string(700000, 'z') + "end");
    Write(fixture.Data() / "files/空.txt", "");
    fs::create_directories(fixture.Data() / "app_empty/inner");
    Write(fixture.Data() / "cache/junk", "junk");
    CHECK(GameDataExportName(kPackage, kExportedAt) == "org.example.game-20261230-040506.zip");
    const auto zip = fixture.root / "export.zip";
    const auto exported = ExportGameData(fixture.store, fixture.id, zip, kExportedAt);
    CHECK(exported.files == 3);
    CHECK_THROWS_AS(static_cast<void>(ExportGameData(fixture.store, fixture.id, zip, kExportedAt)), LibraryError);

    Fixture target;
    target.SetIdentity("3333333333333333", "4444444444444444");
    const auto source = GameDataSource::Open(zip, kPackage, target.store.Root());
    REQUIRE(source->Candidates().size() == 1);
    CHECK(source->Candidates().front().version_code == 42);
    SUBCASE("taking over the identity") {
        CHECK(target.Import(*source, source->Candidates().front()));
        CHECK(target.HasIdentity("1111111111111111"));
        CHECK(target.HasIdentity("2222222222222222"));
        UndoGameDataImport(target.store, target.id);
        CHECK(target.HasIdentity("3333333333333333"));
        CHECK(target.Import(*source, source->Candidates().front()));
    }
    SUBCASE("keeping the instance's own identity") {
        CHECK(target.Import(*source, source->Candidates().front(), false, false));
        CHECK(target.HasIdentity("3333333333333333"));
    }
    CHECK(Read(target.Data() / "files/a%3Ab%25.dat") == std::string(700000, 'z') + "end");
    CHECK(fs::exists(target.Data() / "files/空.txt"));
    CHECK(fs::is_directory(target.Data() / "app_empty/inner"));
    CHECK_FALSE(fs::exists(target.Data() / "cache"));
}

TEST_CASE("an interrupted import or undo is settled before the next launch") {
    Fixture fixture;
    const auto entry = fixture.Entry();
    const auto launch = [&] { const RunningLease lease(fixture.store.Root(), fixture.id); };
    SUBCASE("import stopped with the old data set aside") {
        Write(entry / "data-backup.pending/identity.toml", fixture.Identity());
        fs::rename(fixture.Data(), entry / "data-backup.pending/data");
        launch();
    }
    SUBCASE("import stopped with the new data in place") {
        Write(entry / "data-backup.pending/identity.toml", fixture.Identity());
        fs::rename(fixture.Data(), entry / "data-backup.pending/data");
        Write(fixture.Data() / "files/new.sav", "new");
        fixture.SetIdentity("5555555555555555", "6666666666666666");
        launch();
    }
    SUBCASE("undo stopped with the imported data taken away") {
        fs::create_directories(entry / "data-backup");
        fs::rename(fixture.Data(), entry / "data-backup/data");
        launch();
    }
    CHECK(Read(fixture.Data() / "files/old.sav") == "old");
    CHECK_FALSE(fs::exists(fixture.Data() / "files/new.sav"));
    CHECK(fixture.HasIdentity("1111111111111111"));
    CHECK_FALSE(fs::exists(entry / "data-backup.pending"));
    CHECK_FALSE(CanUndoGameDataImport(entry));
}

TEST_CASE("game data is not touched while the game runs, and clearing it also drops the undo copy") {
    Fixture fixture;
    const auto zip = fixture.root / "data.zip";
    WriteZip(zip, {{"data/data/org.example.game/files/new.sav", "new"}});
    {
        const RunningLease lease(fixture.store.Root(), fixture.id);
        CHECK_THROWS_AS(fixture.Import(zip), LibraryError);
        CHECK_THROWS_AS(
            static_cast<void>(ExportGameData(fixture.store, fixture.id, fixture.root / "x.zip", kExportedAt)),
            LibraryError);
    }
    CHECK(Read(fixture.Data() / "files/old.sav") == "old");
    CHECK(fixture.Import(zip));
    CHECK(CanUndoGameDataImport(fixture.Entry()));
    fixture.store.ClearSaves(fixture.id);
    CHECK_FALSE(CanUndoGameDataImport(fixture.Entry()));
    // With nothing there before, there is nothing to go back to.
    CHECK_FALSE(fixture.Import(zip));
    CHECK_FALSE(CanUndoGameDataImport(fixture.Entry()));
    CHECK_FALSE(fs::exists(fixture.Entry() / "data-backup.pending"));
}
