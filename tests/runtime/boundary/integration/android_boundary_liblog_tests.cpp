#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include "ogplay/hal/clock.h"
#include <future>
#include "ogplay/runtime/vfs/vfs.h"
#include <unordered_map>
#include <utility>
#include <vector>

#include "ogplay/cpu/interpreter.h"
#include "ogplay/cpu/dynarmic.h"
#include "ogplay/base/logger.h"
#include "ogplay/base/json.h"
#include "ogplay/gles/egl_lifecycle.h"
#include "ogplay/gles/gles_dispatch.h"
#include "ogplay/gles/gles_transfer_state.h"
#include "ogplay/memory/bus.h"
#include "ogplay/loader/link_namespace.h"
#include "ogplay/runtime/boundary/android_boundary_hle.h"
#include "runtime/boundary/core/a32_call_frame.h"
#include "runtime/boundary/modules/log/log_module.h"
#include "runtime/boundary/modules/gles1/gles1_dispatch.h"
#include "runtime/boundary/modules/gles1/gles1_draw.h"
#include "runtime/boundary/modules/gles1/gles1_query.h"
#include "runtime/boundary/modules/gles1/gles1_support.h"
#include "runtime/boundary/core/boundary_symbols.h"
#include "runtime/boundary/services/graphics_dispatch.h"
#include "runtime/boundary/modules/opensles/opensles_abi.h"

#include "android_boundary_fixture.h"

using namespace ogplay::test::android_boundary;

TEST_CASE("Android 4.4 liblog publishes its complete target export surface") {
    BoundaryFixture fixture;
    static constexpr std::array<std::string_view, 23> exports{
        "__android_log_dev_available", "__android_log_write",
        "__android_log_buf_write", "__android_log_vprint", "__android_log_print",
        "__android_log_buf_print", "__android_log_assert", "__android_log_bwrite",
        "__android_log_btwrite", "android_log_format_new",
        "android_log_format_free", "android_log_setPrintFormat",
        "android_log_formatFromString", "android_log_addFilterRule",
        "android_log_addFilterString", "android_log_shouldPrintLine",
        "android_log_processLogBuffer", "android_log_processBinaryLogBuffer",
        "android_log_formatLogLine", "android_log_printLogLine",
        "android_openEventTagMap", "android_closeEventTagMap",
        "android_lookupEventTag"};
    for (const auto symbol : exports) {
        CAPTURE(symbol);
        CHECK(fixture.boundary.Symbols().Lookup("liblog.so", symbol).has_value());
    }
}

TEST_CASE("Android liblog text and A32 variadic calls enter structured guest logs") {
    BoundaryFixture fixture;
    const auto tag = fixture.output;
    const auto message = fixture.output.Add(64U);
    const auto format = fixture.output.Add(128U);
    const auto text = fixture.output.Add(192U);
    WriteGuestString(fixture, tag, "PVZ");
    WriteGuestString(fixture, message, "loaded");
    WriteGuestString(fixture, format, "score=%d name=%s");
    WriteGuestString(fixture, text, "pea");

    CHECK(FastBoundaryCall(fixture, "liblog.so", "__android_log_write",
              {4U, tag.Value(), message.Value(), 0U}) > 0U);
    CHECK(FastBoundaryCall(fixture, "liblog.so", "__android_log_print",
              {3U, tag.Value(), format.Value(), 42U}) > 0U);
    auto records = fixture.logger.Snapshot(std::nullopt, "guest.liblog");
    REQUIRE(records.size() == 2U);
    CHECK(records[0].level == ogplay::base::LogLevel::info);
    CHECK(records[0].message == "[guest] PVZ: loaded");
    CHECK(records[1].level == ogplay::base::LogLevel::debug);
    CHECK(records[1].message == "[guest] PVZ: score=42 name=(null)");

    const auto arguments = fixture.output.Add(256U);
    fixture.bus.Write32(arguments, 7U, 1U);
    fixture.bus.Write32(arguments.Add(4U), text.Value(), 1U);
    CHECK(FastBoundaryCall(fixture, "liblog.so", "__android_log_vprint",
              {5U, tag.Value(), format.Value(), arguments.Value()}) > 0U);
    records = fixture.logger.Snapshot(std::nullopt, "guest.liblog");
    REQUIRE(records.size() == 3U);
    CHECK(records.back().message == "[guest] PVZ: score=7 name=pea");
}

TEST_CASE("Android liblog reads extended A32 varargs and aligns wide values") {
    BoundaryFixture fixture;
    const auto tag = fixture.output;
    const auto format = fixture.output.Add(64U);
    WriteGuestString(fixture, tag, "threaded_app");
    const auto write_stack = [&](std::span<const std::uint32_t> words) {
        for (std::size_t index = 0; index < words.size(); ++index) {
            fixture.bus.Write32(fixture.stack.Add(index * sizeof(std::uint32_t)), words[index], 1U);
        }
    };

    WriteGuestString(fixture, format,
                     "Config: mcc=%d mnc=%d lang=%c%c cnt=%c%c orien=%d touch=%d dens=%d keys=%d "
                     "nav=%d keysHid=%d navHid=%d sdk=%d size=%d long=%d modetype=%d modenight=%d");
    write_stack(
        std::array<std::uint32_t, 17>{0U, 'z', 'h', 'C', 'N', 2U, 3U, 320U, 1U, 1U, 3U, 1U, 19U, 3U, 2U, 1U, 1U});
    CHECK(FastBoundaryCall(fixture, "liblog.so", "__android_log_print", {2U, tag.Value(), format.Value(), 0U}) > 0U);

    // A first %lld skips r3. The double later skips an odd stack word.
    WriteGuestString(fixture, format, "wide=%lld tail=%*.*d real=%g last=%d");
    const auto wide = std::bit_cast<std::uint64_t>(std::int64_t{-4294967297LL});
    const auto real = std::bit_cast<std::uint64_t>(1.5);
    write_stack(std::array{static_cast<std::uint32_t>(wide), static_cast<std::uint32_t>(wide >> 32U), 12U, 4U, 73U,
                           0xdeadbeefU, static_cast<std::uint32_t>(real), static_cast<std::uint32_t>(real >> 32U),
                           99U});
    CHECK(FastBoundaryCall(fixture, "liblog.so", "__android_log_print",
                           {4U, tag.Value(), format.Value(), 0xfeedfaceU}) > 0U);

    WriteGuestString(fixture, format, "buffer=%d %d %d %d %d %d");
    write_stack(std::array{1U, 2U, 3U, 4U, 5U, 6U});
    CHECK(FastBoundaryCall(fixture, "liblog.so", "__android_log_buf_print", {1U, 4U, tag.Value(), format.Value()}) >
          0U);

    const auto records = fixture.logger.Snapshot(std::nullopt, "guest.liblog");
    REQUIRE(records.size() == 3U);
    CHECK(records[0].message == "[guest] threaded_app: Config: mcc=0 mnc=0 lang=zh cnt=CN orien=2 touch=3 dens=320 "
                                "keys=1 nav=1 keysHid=3 navHid=1 sdk=19 size=3 long=2 modetype=1 modenight=1");
    CHECK(records[1].message == "[guest] threaded_app: wide=-4294967297 tail=        0073 real=1.5 last=99");
    CHECK(records[2].message == "[guest] threaded_app: buffer=1 2 3 4 5 6");
}

TEST_CASE("Android liblog preserves byte counts and renders non UTF-8 tag and message bytes safely") {
    struct Sample {
        std::string tag;
        std::string message;
        std::string rendered;
    };

    const std::array samples{Sample{"Tag", "text\xff", "[guest] Tag: <hex:74657874ff>"},
                             Sample{"tag\xff", "text", "[guest] <hex:746167ff>: text"},
                             Sample{"Tag", "\xe4\xb8", "[guest] Tag: <hex:e4b8>"},
                             Sample{"Tag", "\xc0\x80", "[guest] Tag: <hex:c080>"},
                             Sample{"标记", "读取存档 \xf0\x9f\x8e\xae", "[guest] 标记: 读取存档 \xf0\x9f\x8e\xae"}};
    for (const auto& sample : samples) {
        CAPTURE(sample.rendered);
        BoundaryFixture fixture;
        const auto tag = fixture.output;
        const auto message = fixture.output.Add(64U);
        WriteGuestString(fixture, tag, sample.tag);
        WriteGuestString(fixture, message, sample.message);
        CHECK(FastBoundaryCall(fixture, "liblog.so", "__android_log_write", {4U, tag.Value(), message.Value(), 0U}) ==
              sample.tag.size() + sample.message.size() + 3U);
        const auto records = fixture.logger.Snapshot(std::nullopt, "guest.liblog");
        REQUIRE(records.size() == 1U);
        CHECK(records.front().message == sample.rendered);
        ogplay::base::JsonParseError error;
        CHECK(ogplay::base::JsonDocument::ParseStrict(fixture.logger.RenderJson(records.front()), error));
    }
}

TEST_CASE("Android liblog format handles apply AOSP-style priority filters") {
    BoundaryFixture fixture;
    const auto rule = fixture.output;
    const auto tag = fixture.output.Add(64U);
    WriteGuestString(fixture, rule, "*:w");
    WriteGuestString(fixture, tag, "Guest");
    const auto format = fixture.Call("liblog.so", "android_log_format_new");
    REQUIRE(format != 0U);
    CHECK(fixture.Call("liblog.so", "android_log_addFilterRule",
              {format, rule.Value(), 0U, 0U}) == 0U);
    CHECK(fixture.Call("liblog.so", "android_log_shouldPrintLine",
              {format, tag.Value(), 4U, 0U}) == 0U);
    CHECK(fixture.Call("liblog.so", "android_log_shouldPrintLine",
              {format, tag.Value(), 5U, 0U}) == 1U);
    CHECK(fixture.Call("liblog.so", "android_log_format_free",
              {format, 0U, 0U, 0U}) == 0U);
}

TEST_CASE("Android liblog event tag maps use the injected guest filesystem") {
    BoundaryFixture fixture;
    const std::string map_text{"42 guest_answer (value|1)\n77 guest_state\n"};
    std::vector<std::byte> map_bytes(map_text.size());
    for (std::size_t index = 0; index < map_text.size(); ++index) {
        map_bytes[index] = static_cast<std::byte>(
            static_cast<unsigned char>(map_text[index]));
    }
    fixture.guest_files.emplace("/system/etc/event-log-tags", std::move(map_bytes));
    WriteGuestString(fixture, fixture.output, "/system/etc/event-log-tags");
    const auto map = fixture.Call("liblog.so", "android_openEventTagMap",
                                  {fixture.output.Value(), 0U, 0U, 0U});
    REQUIRE(map != 0U);
    const auto tag = fixture.Call("liblog.so", "android_lookupEventTag",
                                  {map, 42U, 0U, 0U});
    REQUIRE(tag != 0U);
    const auto tag_address = ogplay::memory::GuestAddress{tag};
    const auto length = fixture.memory.CStringLength(tag_address, 64U, 1U);
    std::vector<std::byte> encoded(length);
    fixture.memory.Read(tag_address, encoded, 1U);
    std::string decoded(length, '\0');
    for (std::size_t index = 0; index < length; ++index) {
        decoded[index] = static_cast<char>(std::to_integer<unsigned char>(encoded[index]));
    }
    CHECK(decoded == "guest_answer");
    fixture.Call("liblog.so", "android_closeEventTagMap", {map, 0U, 0U, 0U});
    CHECK(fixture.Call("liblog.so", "android_lookupEventTag",
                      {map, 42U, 0U, 0U}) == 0U);
}

TEST_CASE("Android liblog decodes KitKat binary event wire buffers") {
    BoundaryFixture fixture;
    const auto source = fixture.output.Add(512U);
    const auto entry = fixture.output.Add(640U);
    const auto message = fixture.output.Add(768U);
    fixture.bus.Write16(source, 9U, 1U);
    fixture.bus.Write32(source.Add(4U), 101U, 1U);
    fixture.bus.Write32(source.Add(8U), 202U, 1U);
    fixture.bus.Write32(source.Add(12U), 303U, 1U);
    fixture.bus.Write32(source.Add(16U), 404U, 1U);
    fixture.bus.Write32(source.Add(20U), 42U, 1U);
    fixture.memory.Write8(source.Add(24U), 0U, 1U);
    fixture.bus.Write32(source.Add(25U), 123U, 1U);
    fixture.bus.Write32(fixture.stack, 128U, 1U);
    CHECK(fixture.Call("liblog.so", "android_log_processBinaryLogBuffer",
              {source.Value(), entry.Value(), 0U, message.Value()}) == 0U);
    CHECK(fixture.bus.Read32(entry.Add(8U), 1U) == 4U);
    const auto tag = ogplay::memory::GuestAddress{
        fixture.bus.Read32(entry.Add(20U), 1U)};
    const auto text = ogplay::memory::GuestAddress{
        fixture.bus.Read32(entry.Add(28U), 1U)};
    CHECK(fixture.memory.CStringLength(tag, 16U, 1U) == 4U);
    CHECK(fixture.memory.CStringLength(text, 16U, 1U) == 3U);
}

TEST_CASE("Android liblog processes and formats KitKat text wire buffers") {
    BoundaryFixture fixture;
    const auto source = fixture.output.Add(512U);
    const auto entry = fixture.output.Add(640U);
    const auto line = fixture.output.Add(768U);
    const auto out_length = fixture.output.Add(1000U);
    const std::string payload{"\x04Guest\0hello\0", 13U};
    fixture.bus.Write16(source, static_cast<std::uint16_t>(payload.size()), 1U);
    fixture.bus.Write32(source.Add(4U), 11U, 1U);
    fixture.bus.Write32(source.Add(8U), 12U, 1U);
    fixture.bus.Write32(source.Add(12U), 13U, 1U);
    fixture.bus.Write32(source.Add(16U), 14U, 1U);
    std::vector<std::byte> encoded(payload.size());
    for (std::size_t index = 0; index < payload.size(); ++index) {
        encoded[index] = static_cast<std::byte>(
            static_cast<unsigned char>(payload[index]));
    }
    fixture.memory.Write(source.Add(20U), encoded, 1U);
    CHECK(fixture.Call("liblog.so", "android_log_processLogBuffer",
              {source.Value(), entry.Value(), 0U, 0U}) == 0U);
    CHECK(fixture.bus.Read32(entry.Add(8U), 1U) == 4U);
    CHECK(fixture.bus.Read32(entry.Add(24U), 1U) == 5U);

    const auto format = fixture.Call("liblog.so", "android_log_format_new");
    fixture.bus.Write32(fixture.stack, out_length.Value(), 1U);
    CHECK(fixture.Call("liblog.so", "android_log_formatLogLine",
              {format, line.Value(), 128U, entry.Value()}) == line.Value());
    CHECK(fixture.bus.Read32(out_length, 1U) > 5U);
    const auto line_length = fixture.memory.CStringLength(line, 128U, 1U);
    std::vector<std::byte> line_bytes(line_length);
    fixture.memory.Read(line, line_bytes, 1U);
    std::string rendered(line_length, '\0');
    for (std::size_t index = 0; index < line_length; ++index) {
        rendered[index] = static_cast<char>(
            std::to_integer<unsigned char>(line_bytes[index]));
    }
    CHECK(rendered.find("Guest") != std::string::npos);
    CHECK(rendered.find("hello") != std::string::npos);
}

TEST_CASE("Android liblog bounds formatted and raw payloads by API 19 byte counts") {
    BoundaryFixture f;
    const auto tag = f.output;
    const auto format = tag.Add(32U);
    const ogplay::memory::GuestAddress data{0x53000000U};
    f.memory.Map({data, 2U * f.memory.PageSize()},
                 ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    WriteGuestString(f, tag, "DOTENGINE");
    WriteGuestString(f, format, "Atlas=%s");
    const std::string atlas(5886U, 'x');
    WriteGuestString(f, data, atlas);
    f.bus.Write32(f.stack, data.Value(), 1U);
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_print", {3U, tag.Value(), format.Value(), data.Value()}) ==
          1035U);
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_vprint",
                           {3U, tag.Value(), format.Value(), f.stack.Value()}) == 1035U);
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_buf_print", {0U, 3U, tag.Value(), format.Value()}) == 1035U);
    const auto records = f.logger.Snapshot(std::nullopt, "guest.liblog");
    const std::string prefix = "[guest] DOTENGINE: ";
    const auto expected = prefix + "Atlas=" + atlas.substr(0, 1017U);
    // The logger coalesces identical debug records by category and message.
    REQUIRE(records.size() == 1U);
    CHECK(records.front().message == expected);
    CHECK(f.logger.SuppressedCount("guest.liblog", expected) == 2U);
    const auto last = [&] { return f.logger.Snapshot(std::nullopt, "guest.liblog").back().message; };
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_print", {3U, tag.Value(), data.Value(), 0U}) == 1035U);
    CHECK(last() == prefix + atlas.substr(0, 1023U));
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_write", {3U, tag.Value(), data.Value(), 0U}) == 4076U);
    CHECK(last() == prefix + atlas.substr(0, 4064U));
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_write", {3U, data.Value(), 0U, 0U}) == 4076U);
    CHECK(last() == "[guest] " + atlas.substr(0, 4074U) + ": ");
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_write", {3U, 0U, 0U, 0U}) == 3U);
    WriteGuestString(f, data, atlas.substr(0, 4061U) + "中");
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_buf_write", {0U, 3U, tag.Value(), data.Value()}) == 4076U);
    CHECK(last() == prefix + atlas.substr(0, 4061U) + "中");
    WriteGuestString(f, data, atlas.substr(0, 4062U) + "中");
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_write", {3U, tag.Value(), data.Value(), 0U}) == 4076U);
    CHECK(last() == prefix + atlas.substr(0, 4062U));
    WriteGuestString(f, data, atlas.substr(0, 1016U) + "中");
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_print", {3U, tag.Value(), format.Value(), data.Value()}) ==
          1035U);
    CHECK(last() == prefix + "Atlas=" + atlas.substr(0, 1016U));
    WriteGuestString(f, data, "\xff" + atlas.substr(0, 1015U) + "中");
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_print", {3U, tag.Value(), format.Value(), data.Value()}) ==
          1035U);
    CHECK(last().starts_with(prefix + "<hex:"));
    std::string empty_fields;
    for (int i = 0; i < 1025; ++i)
        empty_fields += "%.0d";
    WriteGuestString(f, data, empty_fields + "%d");
    // The stack page continues into output. Keep the format in a separate mapping.
    f.memory.Write(f.stack, std::vector<std::byte>(1026U * 4U));
    f.memory.Write32(f.stack.Add(1025U * 4U), 7U);
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_vprint", {3U, 0U, data.Value(), f.stack.Value()}) == 4U);
    CHECK(last() == "[guest] <null>: 7");
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_bwrite", {1U, data.Value(), 70000U, 0U}) == 4076U);
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_btwrite", {1U, 2U, data.Value(), UINT32_MAX}) == 4076U);
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_btwrite", {1U, 2U, data.Value(), 3U}) == 8U);
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_bwrite", {1U, 0U, 1U, 0U}) == UINT32_MAX);
}

TEST_CASE("Android liblog respects Bionic field flags and A32 value types") {
    BoundaryFixture f;
    const auto format = f.output;
    const auto text = format.Add(1256U);
    WriteGuestString(f, text, "hello");

    struct Sample {
        std::string_view format;
        std::uint64_t value;
        std::string expected;
    };

    const auto real = std::bit_cast<std::uint64_t>(1.25);
    const Sample samples[]{{"%5d", 42, "   42"},
                           {"%-5d", 42, "42   "},
                           {"%05d", 42, "00042"},
                           {"%+d", 42, "+42"},
                           {"%.3d", 42, "042"},
                           {"%#x", 42, "0x2a"},
                           {"%hd", 65535, "-1"},
                           {"%hhd", 257, "257"},
                           {"%f", real, "1.250000"},
                           {"%.2f", real, "1.25"},
                           {"%g", real, "1.25"},
                           {"%e", real, "1.250000e+00"},
                           {"%p", 0, "0x0"},
                           {"%p", 42, "0x2a"},
                           {"%10s", text.Value(), "     hello"},
                           {"%-10s", text.Value(), "hello     "},
                           {"%.3s", text.Value(), "hel"},
                           {"%5%", 0, "    %"},
                           {"%s", 0, "(null)"},
                           {"%.3s", 0, "(nu"},
                           {"%*d", UINT64_C(0x2afffffffb), "42   "},
                           {"%.*s", (static_cast<std::uint64_t>(text.Value()) << 32U) | UINT32_MAX, "hello"},
                           {"%Lf", std::bit_cast<std::uint64_t>(-std::numeric_limits<double>::infinity()), "-Inf"},
                           {"%f", std::bit_cast<std::uint64_t>(-0.0), "0.000000"},
                           {"%+g", std::bit_cast<std::uint64_t>(-0.0), "+0"},
                           {"%.1f", std::bit_cast<std::uint64_t>(-1.25), "-1.2"},
                           {"%G", std::bit_cast<std::uint64_t>(std::numeric_limits<double>::quiet_NaN()), "NaN"},
                           {"%F%a%A%m%d", 7, "FaAm7"},
                           {"%qd", UINT64_C(0x100000001), "4294967297"},
                           {"%Ld", UINT64_C(0x100000001), "1"},
                           {"a%cb", 0, "a"},
                           {"a%", 0, "a"},
                           {"%9999999999999999999d", 7, std::string(1023U, ' ')},
                           {"%.9999999999999999f", real, "1.25" + std::string(1019U, '0')},
                           {"%1025s", text.Value(), std::string(1020U, ' ') + "hel"}};
    for (const auto& sample : samples) {
        CAPTURE(sample.format);
        WriteGuestString(f, format, sample.format);
        f.memory.Write64(f.stack, sample.value);
        // Warn priority keeps duplicate results visible across table rows.
        CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_vprint", {5U, 0U, format.Value(), f.stack.Value()}) ==
              sample.expected.size() + 3U);
        CHECK(f.logger.Snapshot(std::nullopt, "guest.liblog").back().message == "[guest] <null>: " + sample.expected);
    }
    WriteGuestString(f, format, "%n%d");
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_print", {3U, 0U, format.Value(), text.Value()}) > 0U);
    CHECK(f.memory.Read8(text) == 'h');
    CHECK(f.logger.Snapshot(std::nullopt, "guest.liblog").back().message ==
          "[guest] <null>: n" + std::to_string(text.Value()));
    WriteGuestString(f, format, std::string(1019U, 'x') + "%7s");
    CHECK(FastBoundaryCall(f, "liblog.so", "__android_log_print", {3U, 0U, format.Value(), text.Value()}) == 1026U);
    CHECK(f.logger.Snapshot(std::nullopt, "guest.liblog").back().message.ends_with("  he"));
}

TEST_CASE("Android liblog reads only required format bytes and arguments") {
    using namespace ogplay::runtime;
    BoundaryFixture f;
    LogBoundaryContext context{f.memory, &f.logger};
    LogModule module(context);
    const auto format = f.output;
    const auto tail = f.output.Add(f.memory.PageSize() - 3U);
    WriteGuestString(f, tail, "abc", false);
    WriteGuestString(f, format, "%.*s");
    const auto print = [&](std::uint32_t arg) {
        return module.Print(A32CallFrame(std::array{3U, 0U, format.Value(), arg, tail.Value()}));
    };
    CHECK(print(3U) == 6U);
    WriteGuestString(f, format, "%s");
    CHECK_THROWS_AS(print(tail.Value()), ogplay::memory::MemoryFault);
    WriteGuestString(f, format, "%d%d");
    CHECK_THROWS_AS(module.Print(A32CallFrame(std::array{3U, 0U, format.Value(), 1U})), std::length_error);
    WriteGuestString(f, format, "abc%1$s%d");
    for (int i = 0; i < 2; ++i)
        CHECK(module.VPrint(A32CallFrame(std::array{3U, 0U, format.Value(), 0U})) == 12U);
    CHECK(f.logger.Snapshot(std::nullopt, "guest.liblog").back().message == "[guest] <null>: abc%1$s%d");
    CHECK(f.logger.Snapshot(std::nullopt, "runtime.liblog").size() == 1U);
    WriteGuestString(f, format, std::string(1023U, 'x') + "%s");
    CHECK(module.VPrint(A32CallFrame(std::array{3U, 0U, format.Value(), 0U})) == 1026U);
    const auto end = format.Add(f.memory.PageSize() - 1023U);
    WriteGuestString(f, end, std::string(1023U, 'x'), false);
    CHECK(module.Print(A32CallFrame(std::array{3U, 0U, end.Value()})) == 1026U);
    WriteGuestString(f, format, "ok");
    CHECK_THROWS_WITH(module.Assert(A32CallFrame(std::array{1U, 0U, format.Value()})), "guest liblog assertion: ok");
    CHECK_THROWS_WITH(module.Assert(A32CallFrame(std::array{0U, 0U, 0U})),
                      "guest liblog assertion: Unspecified assertion failed");
    WriteGuestString(f, format, "");
    CHECK_THROWS_WITH(module.Assert(A32CallFrame(std::array{format.Value(), 0U, 0U})),
                      "guest liblog assertion: Assertion failed: ");
    // Exception text reaches the JSON fault log and must stay valid UTF-8.
    const std::string filler(1022U, 'x');
    WriteGuestString(f, format, filler + "中");
    CHECK_THROWS_WITH(module.Assert(A32CallFrame(std::array{0U, 0U, format.Value()})),
                      ("guest liblog assertion: " + filler).c_str());
    const std::string condition(1004U, 'x');
    WriteGuestString(f, format, condition + "中");
    CHECK_THROWS_WITH(module.Assert(A32CallFrame(std::array{format.Value(), 0U, 0U})),
                      ("guest liblog assertion: Assertion failed: " + condition).c_str());
    WriteGuestString(f, format, "\xd6\xd0");
    CHECK_THROWS_WITH(module.Assert(A32CallFrame(std::array{0U, 0U, format.Value()})),
                      "guest liblog assertion: <hex:d6d0>");
}
