#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/logger.h"

namespace {

class TestSymbols final : public ogplay::base::GuestSymbolProvider {
public:
    std::optional<ogplay::base::SymbolizedAddress> Resolve(const std::uint64_t address) const override {
        if (address != 0x1234) return std::nullopt;
        return ogplay::base::SymbolizedAddress{"libguest.so", "guest_entry+0x4", 0x234, "guest.cpp:7"};
    }
};

class CollectingSink final : public ogplay::base::LogSink {
public:
    void Consume(const ogplay::base::LogRecord&, const std::string_view text, const std::string_view json) override {
        texts.emplace_back(text);
        json_records.emplace_back(json);
    }
    std::vector<std::string> texts;
    std::vector<std::string> json_records;
};

std::string ReadUtf8(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST_CASE("logger retains the newest structured records") {
    ogplay::base::Logger logger(2);
    logger.Write(ogplay::base::LogLevel::debug, "ogplay.cpu.jit", "first record");
    logger.Write(ogplay::base::LogLevel::warn, "ogplay.hle.jni", "second record", {.frame = 12},
                 {{"slot", std::uint64_t{17}}});
    logger.Write(ogplay::base::LogLevel::error, "ogplay.hle.jni", "third record");

    const auto records = logger.Snapshot();
    REQUIRE(records.size() == 2);
    CHECK(records.front().message == "second record");
    CHECK(records.front().frame == 12);
    CHECK(logger.DroppedCount() == 1);
}

TEST_CASE("logger filters by level and category prefix") {
    ogplay::base::Logger logger;
    logger.Write(ogplay::base::LogLevel::debug, "ogplay.gl.draw", "draw");
    logger.Write(ogplay::base::LogLevel::warn, "ogplay.gl.error", "error");
    logger.Write(ogplay::base::LogLevel::error, "ogplay.hle.jni", "jni");

    const auto records = logger.Snapshot(ogplay::base::LogLevel::warn, "ogplay.gl");
    REQUIRE(records.size() == 1);
    CHECK(records.front().category == "ogplay.gl.error");
}

TEST_CASE("logger rejects unstructured records") {
    ogplay::base::Logger logger;
    CHECK_THROWS_AS(logger.Write(ogplay::base::LogLevel::info, "", "message"), std::invalid_argument);
    CHECK_THROWS_AS(logger.Write(ogplay::base::LogLevel::info, "ogplay.core", ""), std::invalid_argument);
}

TEST_CASE("logger applies hierarchical sink filters and automatic deduplication") {
    ogplay::base::Logger logger;
    auto sink = std::make_shared<CollectingSink>();
    logger.AddSink(sink, ogplay::base::LogLevel::debug, "ogplay.gl");

    logger.Write(ogplay::base::LogLevel::debug, "ogplay.gl.draw", "draw");
    logger.Write(ogplay::base::LogLevel::debug, "ogplay.gl.draw", "draw");
    logger.Write(ogplay::base::LogLevel::error, "ogplay.hle.jni", "failure");

    REQUIRE(sink->texts.size() == 1);
    CHECK(logger.SuppressedCount("ogplay.gl.draw", "draw") == 1);
}

TEST_CASE("logger supports deterministic per-frame and token-bucket limits") {
    ogplay::base::Logger logger;
    const ogplay::base::RateLimitPolicy every_two{.mode = ogplay::base::RateLimitMode::every_n_frames,
                                                  .frame_interval = 2};
    for (std::uint64_t frame = 1; frame <= 4; ++frame) {
        logger.Write(ogplay::base::LogLevel::warn, "session.metric", "periodic", {.frame = frame}, {}, every_two);
    }
    const ogplay::base::RateLimitPolicy bucket{
        .mode = ogplay::base::RateLimitMode::token_bucket, .tokens_per_second = 0.0001, .burst = 2.0};
    logger.Write(ogplay::base::LogLevel::warn, "hle.hot", "bucket", {}, {}, bucket);
    logger.Write(ogplay::base::LogLevel::warn, "hle.hot", "bucket", {}, {}, bucket);
    logger.Write(ogplay::base::LogLevel::warn, "hle.hot", "bucket", {}, {}, bucket);

    CHECK(logger.Snapshot(std::nullopt, "session.metric").size() == 2);
    CHECK(logger.Snapshot(std::nullopt, "hle.hot").size() == 2);
    CHECK(logger.SuppressedCount("hle.hot", "bucket") == 1);
}

TEST_CASE("guest addresses are symbolized in text and JSON") {
    ogplay::base::Logger logger;
    logger.SetSymbolProvider(std::make_shared<TestSymbols>());
    logger.Write(ogplay::base::LogLevel::error, "cpu.fault", "guest fault", {},
                 {{"pc", ogplay::base::GuestAddress{0x1234}}});

    const auto record = logger.Snapshot().front();
    CHECK(logger.RenderText(record).find("guest_entry") != std::string::npos);
    CHECK(logger.RenderJson(record).find("\"module\":\"libguest.so\"") != std::string::npos);
}

TEST_CASE("multiline text fields are rendered as indented blocks") {
    ogplay::base::Logger logger;
    logger.Write(ogplay::base::LogLevel::error, "cpu.fault", "guest fault\nsecond line", {},
                 {{"reason", std::string{"outer\n  inner"}}});

    auto record = logger.Snapshot().front();
    using namespace std::chrono_literals;
    record.wall = std::chrono::sys_days{std::chrono::year{2026} / 12 / 28} + 9h + 5min + 7s + 42ms;
    CHECK(logger.RenderText(record) == "09:05:07.042Z error [f=0] cpu.fault guest fault\n"
                                       "  second line reason=\n"
                                       "  outer\n"
                                       "    inner");
    CHECK(logger.RenderJson(record).find("outer\\n  inner") !=
          std::string::npos);
}

TEST_CASE("text sinks fold consecutive equal records and keep reporting the count") {
    using namespace std::chrono_literals;
    ogplay::base::RepeatFolder folder;
    ogplay::base::LogRecord record;
    record.wall = std::chrono::sys_days{std::chrono::year{2026} / 12 / 28} + 1h;
    record.level = ogplay::base::LogLevel::error;
    record.category = "guest.egl";
    record.message = "clock unavailable";
    record.fields = {{"code", std::uint64_t{7}}};
    CHECK(folder.Accept(record, "first") == "first\n");

    // Time, frame and thread do not make a record different.
    record.wall += 1s;
    record.frame = 9;
    record.guest_thread = 3;
    CHECK(folder.Accept(record, "second").empty());
    record.wall += 4s;
    CHECK(folder.Accept(record, "third") == "01:00:05.000Z error guest.egl previous record repeated count=2\n");

    record.wall += 1s;
    CHECK(folder.Accept(record, "fourth").empty());
    record.fields = {{"code", std::uint64_t{8}}};
    CHECK(folder.Accept(record, "other") == "01:00:06.000Z error guest.egl previous record repeated count=1\nother\n");
    CHECK(folder.Flush().empty());
}

TEST_CASE("file sink writes the pending repeat count when it closes") {
    const auto path = std::filesystem::temp_directory_path() / "ogplay-repeat-sink-test.log";
    std::filesystem::remove(path);
    {
        ogplay::base::Logger logger;
        logger.AddSink(std::make_shared<ogplay::base::FileSink>(path));
        for (int i = 0; i < 3; ++i)
            logger.Write(ogplay::base::LogLevel::error, "ogplay.test", "same record");
        CHECK(logger.Snapshot().size() == 3);
    }
    const auto text = ReadUtf8(path);
    CHECK(std::count(text.begin(), text.end(), '\n') == 2);
    CHECK(text.find("previous record repeated count=2") != std::string::npos);
    std::filesystem::remove(path);
}

TEST_CASE("diagnostic bundle contains ring, session and unimplemented state") {
    const auto directory = std::filesystem::temp_directory_path() / "ogplay-diagnostic-test";
    std::filesystem::remove_all(directory);
    ogplay::base::Logger logger;
    logger.Write(ogplay::base::LogLevel::fatal, "cpu.fault", "fatal guest fault");
    ogplay::base::CapabilityLedger ledger;
    ledger.RecordUnimplemented("syscall.999", 0x5678);

    logger.DumpDiagnosticBundle(directory, ledger, "fault summary", "{\"phase\":\"faulted\"}");

    CHECK(ReadUtf8(directory / "summary.txt") == "fault summary");
    CHECK(ReadUtf8(directory / "ring.jsonl").find("fatal guest fault") != std::string::npos);
    CHECK(ReadUtf8(directory / "unimplemented.json").find("syscall.999") != std::string::npos);
    CHECK(ReadUtf8(directory / "session.json").find("faulted") != std::string::npos);
    std::filesystem::remove_all(directory);
}

TEST_CASE("diagnostic bundle rejects malformed session JSON") {
    const auto directory = std::filesystem::temp_directory_path() /
                           "ogplay-invalid-diagnostic-test";
    std::filesystem::remove_all(directory);
    ogplay::base::Logger logger;
    ogplay::base::CapabilityLedger ledger;

    CHECK_THROWS_AS(logger.DumpDiagnosticBundle(directory, ledger, "summary",
                                                R"({"phase":})"),
                    std::invalid_argument);
    std::filesystem::remove_all(directory);
}

TEST_CASE("console and file sinks render text and JSONL") {
    std::FILE* console_file = nullptr;
#ifdef _MSC_VER
    REQUIRE(::tmpfile_s(&console_file) == 0);
#else
    console_file = std::tmpfile();
#endif
    REQUIRE(console_file != nullptr);
    {
        ogplay::base::Logger logger;
        logger.AddSink(std::make_shared<ogplay::base::ConsoleSink>(console_file), ogplay::base::LogLevel::info);
        logger.Write(ogplay::base::LogLevel::warn, "ogplay.test", "console record");
    }
    std::rewind(console_file);
    std::array<char, 256> console_buffer{};
    const auto console_bytes = std::fread(console_buffer.data(), sizeof(char),
                                          console_buffer.size() - 1U, console_file);
    std::fclose(console_file);
    CHECK(std::string_view(console_buffer.data(), console_bytes).find("console record") !=
          std::string_view::npos);

    const auto path = std::filesystem::temp_directory_path() / "ogplay-jsonl-sink-test.jsonl";
    std::filesystem::remove(path);
    {
        ogplay::base::Logger logger;
        logger.AddSink(std::make_shared<ogplay::base::FileSink>(path, ogplay::base::LogFormat::jsonl),
                       ogplay::base::LogLevel::debug);
        logger.Write(ogplay::base::LogLevel::error, "ogplay.test", "file record");
    }
    const auto jsonl = ReadUtf8(path);
    CHECK(jsonl.find("\"message\":\"file record\"") != std::string::npos);
    std::filesystem::remove(path);
}
