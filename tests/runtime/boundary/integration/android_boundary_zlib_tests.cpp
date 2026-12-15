#include "android_boundary_fixture.h"
#include "runtime/boundary/modules/zlib/zlib_abi.h"
#include "ogplay/runtime/vfs/vfs.h"

#include <algorithm>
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
    const auto edge = path.Add(4096);
    CHECK(Call(f, "gzwrite", {0, 0, 1}) == 0);
    CHECK(Call(f, "gzread", {0, 0, 1}) == UINT32_MAX);
    CHECK(Call(f, "gzwrite", {file, edge.Value(), 0}) == 0);
    CHECK(Call(f, "gzwrite", {file, edge.Value(), UINT32_MAX}) == 0);
    Call(f, "gzclearerr", {file});
    CHECK(Call(f, "gzwrite", {file, input.Value(), 6}) == 6);
    const std::array<char, 4> line{'x', '\0', 'y', '\n'};
    f.memory.Write(input, std::as_bytes(std::span(line)));
    REQUIRE(Call(f, "gzwrite", {file, input.Value(), 4}) == 4);
    CHECK(Call(f, "gzclose", {file}) == 0);
    WriteGuestString(f, mode, "rb");
    const auto reader = Call(f, "gzopen", {path.Value(), mode.Value()});
    REQUIRE(reader != 0);
    CHECK(Call(f, "gzread", {reader, edge.Value(), 0}) == 0);
    CHECK(Call(f, "gzread", {reader, edge.Value(), UINT32_MAX}) == UINT32_MAX);
    Call(f, "gzclearerr", {reader});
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
    CHECK(Call(f, "gzgets", {reader, 0, 16}) == 0);
    REQUIRE(Call(f, "gzseek", {reader, 6, 0}) == 6);
    const auto tail = path.Add(4091);
    f.memory.Write8(tail.Add(4), 42);
    CHECK(Call(f, "gzgets", {reader, tail.Value(), 0x7fffffff}) == tail.Value());
    CHECK(f.memory.Read8(tail) == 'x');
    CHECK(f.memory.Read8(tail.Add(1)) == 0);
    CHECK(f.memory.Read8(tail.Add(2)) == 'y');
    CHECK(f.memory.Read8(tail.Add(3)) == '\n');
    CHECK(f.memory.Read8(tail.Add(4)) == 0);
    CHECK(Call(f, "gzgets", {reader, tail.Value(), 5}) == 0);
    CHECK(f.memory.Read8(tail) == 'x');
    REQUIRE(Call(f, "gzrewind", {reader}) == 0);
    CHECK_THROWS_AS(Call(f, "gzgets", {reader, tail.Value(), 16}), memory::MemoryFault);
    REQUIRE(Call(f, "gzrewind", {reader}) == 0);
    CHECK_THROWS_AS(Call(f, "gzread", {reader, tail.Value(), 16}), memory::MemoryFault);
    REQUIRE(Call(f, "gzrewind", {reader}) == 0);
    CHECK(Call(f, "gzread", {reader, output.Value(), 0x7fffffff}) == 10);
    CHECK(Call(f, "gzclose", {reader}) == 0);
}

namespace {
constexpr auto buffer_error = std::uint32_t(-5);
constexpr auto stream_error = std::uint32_t(-2);
constexpr auto data_error = std::uint32_t(-3);
constexpr auto rw = memory::PageProtection::read | memory::PageProtection::write;
constexpr Address hole(0x32000000);

void Buffers(BoundaryFixture& f, Address stream, Address input, std::uint32_t size, Address output,
             std::uint32_t capacity) {
    Set(f, stream, abi::next_in, input.Value());
    Set(f, stream, abi::avail_in, size);
    Set(f, stream, abi::next_out, output.Value());
    Set(f, stream, abi::avail_out, capacity);
}

void CheckPointers(BoundaryFixture& f, Address stream, Address input, Address output) {
    CHECK(Get(f, stream, abi::next_in) == input.Value());
    CHECK(Get(f, stream, abi::next_out) == output.Value());
}
}  // namespace

TEST_CASE("zlib inflate resumes after each empty 2048 byte refill") {
    auto fixture = Fixture();
    auto& f = *fixture;
    const auto stream = f.output, len = stream.Add(64);
    const auto input = hole, compressed = input.Add(8192), output = compressed.Add(8192);
    f.memory.Map({input, 24576}, rw);
    std::array<std::byte, 6000> data{}, decoded{};
    for (std::size_t i = 0; i < data.size(); ++i)
        data[i] = static_cast<std::byte>(i % 251);
    f.memory.Write(input, data);
    f.memory.Write32(len, 8192);
    REQUIRE(Call(f, "compress2", {compressed.Value(), len.Value(), input.Value(), 6000, 0}) == 0);
    const auto size = f.memory.Read32(len);
    REQUIRE(size > 4096);
    Zero(f, stream);
    REQUIRE(Call(f, "inflateInit_", {stream.Value(), Call(f, "zlibVersion", {}), 56}) == 0);
    Buffers(f, stream, compressed, 0, output, 8192);
    for (std::uint32_t offset = 0; offset < size; offset += 2048) {
        const auto chunk = std::min(2048U, size - offset);
        Set(f, stream, abi::avail_in, chunk);
        const auto result = Call(f, "inflate", {stream.Value(), 0});
        REQUIRE(Get(f, stream, abi::avail_in) == 0);
        if (offset + chunk == size) {
            CHECK(result == 1);
            break;
        }
        REQUIRE(result == 0);
        const auto next = Address(Get(f, stream, abi::next_out));
        CHECK(Call(f, "inflate", {stream.Value(), 0}) == buffer_error);
        CheckPointers(f, stream, compressed.Add(offset + chunk), next);
    }
    CHECK(Get(f, stream, abi::total_out) == data.size());
    f.memory.Read(output, decoded);
    CHECK(decoded == data);
    CHECK(Call(f, "inflateEnd", {stream.Value()}) == 0);
}

TEST_CASE("zlib zero lengths preserve nullness and guest stream pointers") {
    auto fixture = Fixture();
    auto& f = *fixture;
    const auto stream = f.output, input = stream.Add(128), output = stream.Add(256), len = stream.Add(64);
    const auto version = Call(f, "zlibVersion", {});
    CHECK(Call(f, "crc32", {0x1234, hole.Value(), 0}) == 0x1234);
    CHECK(Call(f, "crc32", {0x1234, 0, 0}) == 0);
    CHECK(Call(f, "crc32", {0x1234, 0, 1}) == 0);
    CHECK(Call(f, "adler32", {0x1234, hole.Value(), 0}) == 0x1234);
    CHECK(Call(f, "adler32", {0x1234, 0, 0}) == 1);
    CHECK(Call(f, "adler32", {0x1234, 0, 2}) == 1);
    CHECK_THROWS_AS(Call(f, "adler32", {0x1234, 0, 1}), memory::MemoryFault);
    f.memory.Write32(len, 32);
    REQUIRE(Call(f, "compress", {input.Value(), len.Value(), hole.Value(), 0}) == 0);
    REQUIRE(f.memory.Read32(len) == 8);
    f.memory.Write32(len, 0);
    CHECK(Call(f, "uncompress", {hole.Value(), len.Value(), input.Value(), 8}) == 0);
    CHECK(f.memory.Read32(len) == 0);
    CHECK(Call(f, "compress", {hole.Value(), len.Value(), input.Value(), 8}) == buffer_error);
    f.memory.Write32(len, 32);
    CHECK(Call(f, "uncompress", {output.Value(), len.Value(), hole.Value(), 0}) == data_error);
    REQUIRE(Call(f, "compress", {input.Value(), len.Value(), output.Value(), 5}) == 0);
    const auto size = f.memory.Read32(len);
    f.memory.Write32(len, 0);
    CHECK(Call(f, "uncompress", {hole.Value(), len.Value(), input.Value(), size}) == buffer_error);
    Zero(f, stream);
    REQUIRE(Call(f, "inflateInit_", {stream.Value(), version, 56}) == 0);
    for (auto p : {Address(0), hole}) {
        Buffers(f, stream, p, 0, output, 32);
        CHECK(Call(f, "inflate", {stream.Value(), 0}) == buffer_error);
        CheckPointers(f, stream, p, output);
    }
    REQUIRE(Call(f, "inflateReset", {stream.Value()}) == 0);
    CHECK(Call(f, "inflateSync", {stream.Value()}) == buffer_error);
    CheckPointers(f, stream, hole, output);
    Buffers(f, stream, input, size, Address(0), 0);
    CHECK(Call(f, "inflate", {stream.Value(), 0}) == stream_error);
    CheckPointers(f, stream, input, Address(0));
    Buffers(f, stream, input, size, hole, 0);
    CHECK(Call(f, "inflate", {stream.Value(), 0}) == 0);
    const auto consumed = Get(f, stream, abi::total_in);
    REQUIRE(consumed > 0);
    CheckPointers(f, stream, input.Add(consumed), hole);
    CHECK(Call(f, "inflate", {stream.Value(), 0}) == buffer_error);
    CheckPointers(f, stream, input.Add(consumed), hole);
    REQUIRE(Call(f, "inflateReset2", {stream.Value(), std::uint32_t(-15)}) == 0);
    CHECK(Call(f, "inflateSetDictionary", {stream.Value(), hole.Value(), 0}) == 0);
    CHECK(Call(f, "inflateEnd", {stream.Value()}) == 0);
    Zero(f, stream);
    REQUIRE(Call(f, "deflateInit_", {stream.Value(), 6, version, 56}) == 0);
    CHECK(Call(f, "deflateSetDictionary", {stream.Value(), hole.Value(), 0}) == 0);
    Buffers(f, stream, input, size, hole, 0);
    CHECK(Call(f, "deflate", {stream.Value(), 0}) == buffer_error);
    CheckPointers(f, stream, input, hole);
    CHECK(Call(f, "deflateEnd", {stream.Value()}) == 0);
}

TEST_CASE("zlib oversized capacities preserve remaining counts and fault only on exhaustion") {
    auto fixture = Fixture();
    auto& f = *fixture;
    const auto stream = f.output, len = stream.Add(64), input = stream.Add(128), compressed = stream.Add(256);
    const auto output = hole.Add(4096 - 5);
    f.memory.Map({hole, 4096}, rw);
    WriteGuestString(f, input, "hello");
    const auto version = Call(f, "zlibVersion", {});
    f.memory.Write32(len, UINT32_MAX);
    REQUIRE(Call(f, "compress", {compressed.Value(), len.Value(), input.Value(), 5}) == 0);
    const auto size = f.memory.Read32(len);
    Zero(f, stream);
    REQUIRE(Call(f, "inflateInit_", {stream.Value(), version, 56}) == 0);
    for (auto n : {0x7fffffffU, UINT32_MAX}) {
        Buffers(f, stream, compressed, n, output, n);
        CHECK(Call(f, "inflate", {stream.Value(), 0}) == 1);
        CheckPointers(f, stream, compressed.Add(size), output.Add(5));
        CHECK(Get(f, stream, abi::avail_out) == n - 5);
        CHECK(Get(f, stream, abi::avail_in) == n - size);
        CHECK(f.memory.Read8(output.Add(4)) == 'o');
        REQUIRE(Call(f, "inflateReset", {stream.Value()}) == 0);
        f.memory.Write32(len, n);
        CHECK(Call(f, "uncompress", {output.Value(), len.Value(), compressed.Value(), n}) == 0);
        CHECK(f.memory.Read32(len) == 5);
    }
    Buffers(f, stream, compressed, size, output.Add(1), UINT32_MAX);
    REQUIRE(Call(f, "inflate", {stream.Value(), 0}) == 0);
    CHECK(Get(f, stream, abi::avail_out) == UINT32_MAX - 4);
    CHECK_THROWS_AS(Call(f, "inflate", {stream.Value(), 0}), memory::MemoryFault);
    CHECK(Call(f, "inflateEnd", {stream.Value()}) == 0);
    f.memory.Write32(len, UINT32_MAX);
    CHECK_THROWS_AS(Call(f, "uncompress", {output.Add(1).Value(), len.Value(), compressed.Value(), size}),
                    memory::MemoryFault);
    CHECK(f.memory.Read32(len) == UINT32_MAX);
    CHECK_THROWS_AS(Call(f, "compress2", {output.Value(), len.Value(), input.Value(), 5, 6}), memory::MemoryFault);
    CHECK(f.memory.Read32(len) == UINT32_MAX);
    CHECK(Call(f, "uncompress", {output.Value(), len.Value(), input.Value(), 2}) == data_error);
    CHECK(f.memory.Read32(len) == UINT32_MAX);
    Zero(f, stream);
    REQUIRE(Call(f, "deflateInit_", {stream.Value(), 6, version, 56}) == 0);
    Buffers(f, stream, output, 6, compressed, UINT32_MAX);
    CHECK_THROWS_AS(Call(f, "deflate", {stream.Value(), 4}), memory::MemoryFault);
    Set(f, stream, abi::avail_in, 5);
    CHECK(Call(f, "deflate", {stream.Value(), 4}) == 1);
    CHECK(Get(f, stream, abi::avail_out) == UINT32_MAX - Get(f, stream, abi::total_out));
    CHECK(Call(f, "deflateEnd", {stream.Value()}) == 0);
}

TEST_CASE("zlib gzip header lifetime follows each copied stream and reset") {
    auto fixture = Fixture();
    auto& f = *fixture;
    const auto stream = f.output, copy = stream.Add(64), input = stream.Add(128), compressed = stream.Add(256),
               output = stream.Add(512);
    const auto version = Call(f, "zlibVersion", {});
    f.memory.Map({hole, 4096}, rw);
    const auto field = [](abi::HeaderField h) {
        return hole.Add(static_cast<std::uint32_t>(abi::header_layout.offsets[h]));
    };
    const auto inaccessible = hole.Add(4096);
    WriteGuestString(f, input, "hello");
    f.memory.Write32(field(abi::extra), inaccessible.Value());
    f.memory.Write32(field(abi::name), input.Value());
    f.memory.Write32(field(abi::comment), input.Value());
    f.memory.Write32(field(abi::time), 1234);
    Zero(f, stream);
    REQUIRE(Call(f, "deflateInit2_", {stream.Value(), 6, 8, 31, 8, 0, version, 56}) == 0);
    REQUIRE(Call(f, "deflateSetHeader", {stream.Value(), hole.Value()}) == 0);
    Buffers(f, stream, input, 5, compressed, 128);
    REQUIRE(Call(f, "deflate", {stream.Value(), 4}) == 1);
    const auto size = Get(f, stream, abi::total_out);
    REQUIRE(size < 128);
    REQUIRE(Call(f, "deflateReset", {stream.Value()}) == 0);
    Buffers(f, stream, input, 5, output, 128);
    REQUIRE(Call(f, "deflate", {stream.Value(), 4}) == 1);
    CHECK(Get(f, stream, abi::total_out) == size);
    std::vector<std::byte> first(size), second(size);
    f.memory.Read(compressed, first);
    f.memory.Read(output, second);
    CHECK(first == second);
    CHECK(Call(f, "deflateEnd", {stream.Value()}) == 0);

    Zero(f, stream);
    Zero(f, hole);
    for (auto h : {abi::extra, abi::name, abi::comment})
        f.memory.Write32(field(h), inaccessible.Value());
    REQUIRE(Call(f, "inflateInit2_", {stream.Value(), 31, version, 56}) == 0);
    REQUIRE(Call(f, "inflateGetHeader", {stream.Value(), hole.Value()}) == 0);
    Buffers(f, stream, compressed, size, output, 1);
    REQUIRE(Call(f, "inflateCopy", {copy.Value(), stream.Value()}) == 0);
    REQUIRE(Call(f, "inflate", {stream.Value(), 0}) == 0);
    CHECK(f.memory.Read32(field(abi::done)) == 1);
    CHECK(f.memory.Read32(field(abi::time)) == 1234);
    f.memory.Write32(field(abi::time), 0);
    REQUIRE(Call(f, "inflate", {copy.Value(), 0}) == 0);
    CHECK(f.memory.Read32(field(abi::time)) == 1234);
    CHECK(Call(f, "inflateEnd", {copy.Value()}) == 0);
    f.memory.Write32(field(abi::done), 42);
    f.memory.Protect({hole, 4096}, memory::PageProtection::read);
    Set(f, stream, abi::avail_out, 4);
    CHECK(Call(f, "inflate", {stream.Value(), 0}) == 1);
    CHECK(f.memory.Read32(field(abi::done)) == 42);
    REQUIRE(Call(f, "inflateReset", {stream.Value()}) == 0);
    f.memory.Unmap({hole, 4096});
    Buffers(f, stream, compressed, size, output, 5);
    CHECK(Call(f, "inflate", {stream.Value(), 0}) == 1);
    CHECK(Call(f, "inflateEnd", {stream.Value()}) == 0);
}
