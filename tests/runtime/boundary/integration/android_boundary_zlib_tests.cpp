#include "android_boundary_fixture.h"
#include "runtime/boundary/modules/zlib/zlib_abi.h"
#include "ogplay/runtime/vfs/vfs.h"

#include <bit>
#include <cstring>
#include <memory>
#include <doctest/doctest.h>

namespace {
using namespace ogplay;
using namespace ogplay::test::android_boundary;
namespace abi = runtime::zlib_boundary;
using Address = memory::GuestAddress;
using Words = std::array<std::uint32_t, 14>;

std::uint32_t Call(BoundaryFixture& f, const char* name, std::initializer_list<std::uint32_t> args) {
    const auto target = f.boundary.Symbols().Lookup("libz.so", name);
    REQUIRE(target.has_value());
    return BoundaryCallAddress(f, target->Value(), {args.begin(), args.size()});
}

void Set(BoundaryFixture& f, Address p, abi::StreamField field, std::uint32_t value) {
    f.memory.Write32(p.Add(static_cast<std::uint32_t>(abi::stream_layout.offsets[field])), value);
}

std::uint32_t Get(BoundaryFixture& f, Address p, abi::StreamField field) {
    return f.memory.Read32(p.Add(static_cast<std::uint32_t>(abi::stream_layout.offsets[field])));
}

void Zero(BoundaryFixture& f, Address p) {
    const std::array<std::byte, abi::stream_layout.size> bytes{};
    f.memory.Write(p, bytes);
}

std::unique_ptr<BoundaryFixture> Fixture(runtime::ZlibBoundaryHooks hooks = {}) {
    return std::make_unique<BoundaryFixture>(1, nullptr, runtime::BionicDynamicLinkHooks{}, true,
                                             runtime::AndroidLooperHooks{}, false, gles::CompressedTextureFamily::all,
                                             0, "", "", std::move(hooks));
}
}  // namespace

TEST_CASE("zlib ABI stream fields default allocator thunks and version validation") {
    auto fixture = Fixture();
    auto& f = *fixture;
    const auto stream = f.output;
    const auto input = stream.Add(128), output = stream.Add(256);
    const auto version = Call(f, "zlibVersion", {});
    Zero(f, stream);
    CHECK(Call(f, "inflateInit_", {stream.Value(), version, 55}) == std::uint32_t(-6));
    CHECK(Get(f, stream, abi::state) == 0);
    WriteGuestString(f, input, "2.0");
    CHECK(Call(f, "inflateInit_", {stream.Value(), input.Value(), 56}) == std::uint32_t(-6));
    REQUIRE(Call(f, "inflateInit_", {stream.Value(), version, 56}) == 0);
    const auto token = Get(f, stream, abi::state);
    CHECK(runtime::kBoundaryZlibTokens.Contains(Address(token)));
    CHECK_THROWS_AS(f.memory.Read8(Address(token)), memory::MemoryFault);
    CHECK(Get(f, stream, abi::zalloc) == f.boundary.Symbols().Lookup("libz.so", "zcalloc")->Value());
    CHECK(Get(f, stream, abi::zfree) == f.boundary.Symbols().Lookup("libz.so", "zcfree")->Value());
    // A fixed input fixture exercises marshaling only; the engine algorithm is
    // covered by the existing Java ZIP equivalence tests.
    constexpr std::array<unsigned char, 13> compressed{0x78, 0x9c, 0xcb, 0x48, 0xcd, 0xc9, 0xc9,
                                                       0x07, 0x00, 0x06, 0x2c, 0x02, 0x15};
    f.memory.Write(input, std::as_bytes(std::span(compressed)));
    Set(f, stream, abi::next_in, input.Value());
    Set(f, stream, abi::avail_in, static_cast<std::uint32_t>(compressed.size()));
    Set(f, stream, abi::next_out, output.Value());
    Set(f, stream, abi::avail_out, 16);
    CHECK(Call(f, "inflate", {stream.Value(), 0}) == 1);
    CHECK(Get(f, stream, abi::avail_in) == 0);
    CHECK(Get(f, stream, abi::total_in) == compressed.size());
    CHECK(Get(f, stream, abi::avail_out) == 11);
    CHECK(Get(f, stream, abi::total_out) == 5);
    CHECK(Get(f, stream, abi::adler) == 0x062c0215U);
    CHECK(Get(f, stream, abi::state) == token);
    CHECK(Get(f, stream, abi::msg) == 0);
    CHECK(Call(f, "inflateReset", {stream.Value()}) == 0);
    f.memory.Write32(input, 0);
    Set(f, stream, abi::next_in, input.Value());
    Set(f, stream, abi::avail_in, 4);
    Set(f, stream, abi::next_out, output.Value());
    Set(f, stream, abi::avail_out, 16);
    CHECK(Call(f, "inflate", {stream.Value(), 0}) == std::uint32_t(-3));
    const auto message = Address(Get(f, stream, abi::msg));
    CHECK(runtime::kBoundaryZlibData.Contains(message));
    CHECK_THROWS_AS(f.memory.Write8(message, 0), memory::MemoryFault);
    CHECK(Call(f, "inflateEnd", {stream.Value()}) == 0);
    CHECK(Get(f, stream, abi::state) == 0);
}

TEST_CASE("zlib ABI custom allocator receives original ARM32 state sizes and allocation failure") {
    std::vector<std::array<std::uint32_t, 3>> calls;
    runtime::ZlibBoundaryHooks hooks;
    hooks.invoke = [&](std::uint64_t, Address function, std::span<const std::uint32_t> args) {
        CHECK(function == Address(0x1235));
        REQUIRE(args.size() == 3);
        calls.push_back({args[0], args[1], args[2]});
        return 0U;
    };
    auto fixture = Fixture(hooks);
    auto& f = *fixture;
    const auto stream = f.output;
    const auto version = Call(f, "zlibVersion", {});
    const auto prepare = [&] {
        Zero(f, stream);
        Set(f, stream, abi::zalloc, 0x1235);
        Set(f, stream, abi::zfree, 0x2345);
        Set(f, stream, abi::opaque, 0x3456);
    };
    prepare();
    CHECK(Call(f, "inflateInit2_", {stream.Value(), 15, version, 56}) == std::uint32_t(-4));
    REQUIRE(calls.size() == 1);
    CHECK(calls[0] == std::array<std::uint32_t, 3>{0x3456, 1, 7116});
    CHECK(Get(f, stream, abi::state) == 0);
    prepare();
    CHECK(Call(f, "deflateInit2_", {stream.Value(), 6, 8, 15, 8, 0, version, 56}) == std::uint32_t(-4));
    REQUIRE(calls.size() == 2);
    CHECK(calls[1] == std::array<std::uint32_t, 3>{0x3456, 1, 5828});
    CHECK(Get(f, stream, abi::state) == 0);
}

TEST_CASE("zlib ABI gzFile header and guest VFS write read seek round trip") {
    runtime::VirtualFileSystem fs;
    fs.PutFile("/data/fixture.gz", {}, true);
    fs.SetWorkingDirectory("/data");
    runtime::ZlibBoundaryHooks hooks;
    hooks.open = [&](std::string_view path, std::uint32_t flags, std::uint32_t) {
        return fs.Open(path, {.read = (flags & 3) != 1,
                              .write = (flags & 3) != 0,
                              .create = (flags & 0100) != 0,
                              .truncate = (flags & 01000) != 0,
                              .append = (flags & 02000) != 0,
                              .exclusive = (flags & 0200) != 0});
    };
    hooks.read = [&](std::int32_t fd, std::span<std::byte> b) { return fs.Read(fd, b); };
    hooks.write = [&](std::int32_t fd, std::span<const std::byte> b) { return fs.Write(fd, b); };
    hooks.seek = [&](std::int32_t fd, std::int64_t n, int whence) {
        return static_cast<std::int64_t>(fs.Seek(fd, n, static_cast<runtime::VfsSeekWhence>(whence)));
    };
    hooks.close = [&](std::int32_t fd) { fs.Close(fd); };
    auto fixture = Fixture(hooks);
    auto& f = *fixture;
    const auto path = f.output, mode = path.Add(128), input = path.Add(256), output = path.Add(512);
    WriteGuestString(f, path, "fixture.gz");
    WriteGuestString(f, mode, "wb");
    WriteGuestString(f, input, "abcdef");
    const auto file = Call(f, "gzopen", {path.Value(), mode.Value()});
    REQUIRE(file != 0);
    CHECK(f.memory.Read32(Address(file).Add(static_cast<std::uint32_t>(abi::file_layout.offsets[abi::have]))) == 0);
    CHECK(Call(f, "gzwrite", {file, input.Value(), 6}) == 6);
    CHECK(Call(f, "gzclose", {file}) == 0);
    WriteGuestString(f, mode, "rb");
    const auto reader = Call(f, "gzopen", {path.Value(), mode.Value()});
    REQUIRE(reader != 0);
    CHECK(Call(f, "gzread", {reader, output.Value(), 3}) == 3);
    CHECK(f.memory.Read8(output) == 'a');
    CHECK(Call(f, "gzseek", {reader, 1, 0}) == 1);
    CHECK(Call(f, "gztell", {reader}) == 1);
    CHECK(Call(f, "gzread", {reader, output.Value(), 4}) == 4);
    std::array<std::byte, 4> read{};
    f.memory.Read(output, read);
    const std::string value(reinterpret_cast<const char*>(read.data()), read.size());
    CHECK(value == "bcde");
    CHECK(f.memory.Read32(Address(reader)) == 0);
    CHECK(Call(f, "gzclose", {reader}) == 0);
}
