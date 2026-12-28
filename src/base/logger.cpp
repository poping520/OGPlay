#include "ogplay/base/logger.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/json.h"
#include "ogplay/base/text.h"

namespace ogplay::base {
namespace {

std::string Hex(const std::uint64_t value) {
    std::ostringstream output;
    output << "0x" << std::hex << value;
    return output.str();
}

// Time of day in UTC; frontend.session and last-run.json carry the date.
std::string TimeText(const std::chrono::system_clock::time_point wall) {
    const auto time = std::chrono::floor<std::chrono::milliseconds>(wall);
    const std::chrono::hh_mm_ss clock(time - std::chrono::floor<std::chrono::days>(time));
    std::array<char, 32> text{};
    std::snprintf(text.data(), text.size(), "%02d:%02d:%02d.%03dZ", static_cast<int>(clock.hours().count()),
                  static_cast<int>(clock.minutes().count()), static_cast<int>(clock.seconds().count()),
                  static_cast<int>(clock.subseconds().count()));
    return text.data();
}

// Continuation lines are indented, so a line that starts at column 0 is always a record of its own.
void AppendIndented(std::ostringstream& output, const std::string_view text) {
    for (const char character : text) {
        output << character;
        if (character == '\n') output << "  ";
    }
}

std::string RenderFieldText(const FieldValue& value,
                            const GuestSymbolProvider* symbols) {
    return std::visit([symbols](const auto& item) -> std::string {
        using Value = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<Value, std::string>) {
            return item;
        } else if constexpr (std::is_same_v<Value, bool>) {
            return item ? "true" : "false";
        } else if constexpr (std::is_same_v<Value, GuestAddress>) {
            std::string rendered = Hex(item.value);
            if (symbols != nullptr) {
                if (const auto symbol = symbols->Resolve(item.value)) {
                    rendered += " (" + symbol->module + " + " + Hex(symbol->offset);
                    if (!symbol->symbol.empty()) rendered += " " + symbol->symbol;
                    if (!symbol->source_hint.empty()) rendered += " " + symbol->source_hint;
                    rendered += ')';
                }
            }
            return rendered;
        } else {
            std::ostringstream output;
            output << item;
            return output.str();
        }
    }, value);
}

JsonWriter::Value RenderFieldJson(JsonWriter& writer, const FieldValue& value,
                                  const GuestSymbolProvider* symbols) {
    return std::visit([&writer, symbols](const auto& item) -> JsonWriter::Value {
        using Value = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<Value, std::string>) {
            return writer.String(item);
        } else if constexpr (std::is_same_v<Value, bool>) {
            return writer.Bool(item);
        } else if constexpr (std::is_same_v<Value, GuestAddress>) {
            const auto object = writer.Object();
            writer.AddUnsignedInteger(object, "address", item.value);
            if (symbols != nullptr) {
                if (const auto symbol = symbols->Resolve(item.value)) {
                    writer.AddString(object, "module", symbol->module);
                    writer.AddString(object, "symbol", symbol->symbol);
                    writer.AddUnsignedInteger(object, "offset", symbol->offset);
                    writer.AddString(object, "source_hint", symbol->source_hint);
                }
            }
            return object;
        } else if constexpr (std::is_same_v<Value, std::int64_t>) {
            return writer.Integer(item);
        } else if constexpr (std::is_same_v<Value, std::uint64_t>) {
            return writer.UnsignedInteger(item);
        } else {
            return writer.Real(item);
        }
    }, value);
}

void WriteUtf8(const std::filesystem::path& path, const std::string_view content) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("cannot create diagnostic file: " + path.string());
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!output) throw std::runtime_error("cannot write diagnostic file: " + path.string());
}

}  // namespace

std::string RepeatFolder::Accept(const LogRecord& record, const std::string_view rendered_text) {
    if (last_ && last_->level == record.level && last_->category == record.category &&
        last_->message == record.message && last_->fields == record.fields) {
        ++pending_;
        last_->wall = record.wall;
        // A wall clock set back must not silence the count.
        if (record.wall >= written_ && record.wall - written_ < kInterval) return {};
        written_ = record.wall;
        return Flush();
    }
    auto output = Flush();
    last_ = record;
    written_ = record.wall;
    return output.append(rendered_text).append(1, '\n');
}

std::string RepeatFolder::Flush() {
    if (pending_ == 0) return {};
    std::ostringstream output;
    output << TimeText(last_->wall) << ' ' << ToString(last_->level) << ' ' << last_->category
           << " previous record repeated count=" << std::exchange(pending_, 0) << '\n';
    return output.str();
}

ConsoleSink::ConsoleSink(std::FILE* stream, const LogFormat format)
    : stream_(stream), format_(format) {
    if (stream_ == nullptr) throw std::invalid_argument("console sink stream must not be null");
}

ConsoleSink::~ConsoleSink() {
    const auto output = repeats_.Flush();
    static_cast<void>(std::fwrite(output.data(), sizeof(char), output.size(), stream_));
    std::fflush(stream_);
}

void ConsoleSink::Consume(const LogRecord& record, const std::string_view rendered_text,
                          const std::string_view rendered_json) {
    std::scoped_lock lock(mutex_);
    const auto output =
        format_ == LogFormat::jsonl ? std::string(rendered_json) + '\n' : repeats_.Accept(record, rendered_text);
    if (output.empty()) return;
    static_cast<void>(std::fwrite(output.data(), sizeof(char), output.size(), stream_));
    std::fflush(stream_);
}

class FileSink::Impl final {
public:
    Impl(const std::filesystem::path& path, const LogFormat format)
        : output(path, std::ios::binary | std::ios::app), format(format) {
        if (!output) throw std::runtime_error("cannot open log sink: " + path.string());
    }

    std::ofstream output;
    LogFormat format;
    std::mutex mutex;
    RepeatFolder repeats;
};

FileSink::FileSink(std::filesystem::path path, const LogFormat format)
    : impl_(std::make_unique<Impl>(path, format)) {}

FileSink::~FileSink() {
    impl_->output << impl_->repeats.Flush();
}

void FileSink::Consume(const LogRecord& record, const std::string_view rendered_text,
                       const std::string_view rendered_json) {
    std::scoped_lock lock(impl_->mutex);
    const auto output = impl_->format == LogFormat::jsonl ? std::string(rendered_json) + '\n'
                                                          : impl_->repeats.Accept(record, rendered_text);
    if (output.empty()) return;
    impl_->output << output;
    impl_->output.flush();
}

Logger::Logger(const std::size_t ring_capacity) : capacity_(ring_capacity) {
    if (capacity_ == 0) throw std::invalid_argument("logger ring capacity must be greater than zero");
}

void Logger::AddSink(std::shared_ptr<LogSink> sink,
                     const LogLevel minimum,
                     std::string category_prefix) {
    if (!sink) throw std::invalid_argument("log sink must not be null");
    std::scoped_lock lock(mutex_);
    sinks_.push_back({std::move(sink), minimum, std::move(category_prefix)});
}

void Logger::SetSymbolProvider(std::shared_ptr<const GuestSymbolProvider> provider) {
    std::scoped_lock lock(mutex_);
    symbol_provider_ = std::move(provider);
}

bool Logger::AcceptRateLimit(const std::string& key,
                             const LogLevel level,
                             const LogContext& context,
                             const RateLimitPolicy& requested) {
    auto policy = requested;
    if (policy.mode == RateLimitMode::automatic) {
        policy.mode = level < LogLevel::warn ? RateLimitMode::first_and_count : RateLimitMode::none;
    }
    if (policy.mode == RateLimitMode::none) return true;

    auto& state = rate_states_[key];
    bool accepted = false;
    switch (policy.mode) {
    case RateLimitMode::first_and_count:
        accepted = !state.emitted;
        break;
    case RateLimitMode::every_n_frames:
        if (policy.frame_interval == 0) throw std::invalid_argument("frame interval must not be zero");
        accepted = context.frame % policy.frame_interval == 0;
        break;
    case RateLimitMode::token_bucket: {
        if (policy.tokens_per_second <= 0.0 || policy.burst < 1.0) {
            throw std::invalid_argument("token bucket rate and burst must be positive");
        }
        const auto now = std::chrono::steady_clock::now();
        if (!state.emitted) {
            state.tokens = policy.burst;
        } else {
            const auto seconds = std::chrono::duration<double>(now - state.last_refill).count();
            state.tokens = std::min(policy.burst, state.tokens + seconds * policy.tokens_per_second);
        }
        state.last_refill = now;
        accepted = state.tokens >= 1.0;
        if (accepted) state.tokens -= 1.0;
        break;
    }
    case RateLimitMode::automatic:
    case RateLimitMode::none:
        break;
    }
    state.emitted = state.emitted || accepted;
    if (!accepted) ++state.suppressed;
    return accepted;
}

void Logger::Write(const LogLevel level,
                   const std::string_view category,
                   const std::string_view message,
                   const LogContext& context,
                   std::vector<LogField> fields,
                   const RateLimitPolicy& rate_limit) {
    if (category.empty()) throw std::invalid_argument("structured log category must not be empty");
    if (message.empty()) throw std::invalid_argument("structured log message must not be empty");

    LogRecord record{
        .wall = std::chrono::system_clock::now(), .frame = context.frame,
        .guest_ticks = context.guest_ticks, .host_thread = context.host_thread,
        .guest_thread = context.guest_thread, .level = level,
        .category = std::string(category), .message = std::string(message),
        .fields = std::move(fields),
    };
    std::vector<SinkBinding> sinks;
    {
        std::scoped_lock lock(mutex_);
        const auto key = record.category + '\n' + record.message;
        if (!AcceptRateLimit(key, level, context, rate_limit)) return;
        if (records_.size() == capacity_) {
            records_.pop_front();
            ++dropped_;
        }
        records_.push_back(record);
        sinks = sinks_;
    }

    const auto text = RenderText(record);
    const auto json = RenderJson(record);
    for (const auto& binding : sinks) {
        if (record.level >= binding.minimum &&
            (binding.category_prefix.empty() || record.category.starts_with(binding.category_prefix))) {
            binding.sink->Consume(record, text, json);
        }
    }
}

void Logger::BeginFrame(const LogContext& context) {
    Write(LogLevel::trace, "session.frame", "frame begin", context, {},
          {.mode = RateLimitMode::none});
}

void Logger::EndFrame(const LogContext& context) {
    Write(LogLevel::trace, "session.frame", "frame end", context, {},
          {.mode = RateLimitMode::none});
}

std::vector<LogRecord> Logger::Snapshot(const std::optional<LogLevel> minimum,
                                        const std::string_view category_prefix,
                                        const std::size_t limit) const {
    std::scoped_lock lock(mutex_);
    std::vector<LogRecord> result;
    for (const auto& record : records_) {
        if (minimum && record.level < *minimum) continue;
        if (!category_prefix.empty() && !record.category.starts_with(category_prefix)) continue;
        result.push_back(record);
    }
    if (limit != 0 && result.size() > limit) {
        result.erase(result.begin(), result.end() - static_cast<std::ptrdiff_t>(limit));
    }
    return result;
}

std::optional<std::vector<LogRecord>> Logger::TrySnapshot(std::size_t limit) const {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return std::nullopt;
    limit = std::min({limit, records_.size(), std::size_t{128}});
    const auto text = [](std::string_view value) {
        value = value.substr(0, 512);
        // Only inspect/copy a bounded prefix; do not scan arbitrarily large messages.
        for (unsigned removed = 0; removed < 4; ++removed) {
            if (IsValidUtf8(value)) return std::string(value);
            if (value.empty()) break;
            value.remove_suffix(1);
        }
        return std::string("<invalid_utf8>");
    };
    std::vector<LogRecord> result; result.reserve(limit);
    for (auto it = records_.end() - static_cast<std::ptrdiff_t>(limit); it != records_.end(); ++it) {
        LogRecord record;
        record.wall = it->wall; record.frame = it->frame; record.guest_ticks = it->guest_ticks;
        record.host_thread = it->host_thread; record.guest_thread = it->guest_thread; record.level = it->level;
        record.category = text(it->category); record.message = text(it->message);
        for (std::size_t i = 0; i < std::min<std::size_t>(it->fields.size(), 32); ++i) {
            LogField field; field.key = text(it->fields[i].key);
            if (const auto* value = std::get_if<std::string>(&it->fields[i].value)) field.value = text(*value);
            else field.value = it->fields[i].value;
            record.fields.push_back(std::move(field));
        }
        result.push_back(std::move(record));
    }
    return result;
}
std::string Logger::RenderText(const LogRecord& record) const {
    std::shared_ptr<const GuestSymbolProvider> symbols;
    {
        std::scoped_lock lock(mutex_);
        symbols = symbol_provider_;
    }
    std::ostringstream output;
    output << TimeText(record.wall) << ' ' << ToString(record.level) << " [f=" << record.frame << "] "
           << record.category << " ";
    AppendIndented(output, record.message);
    for (const auto& field : record.fields) {
        const auto rendered = RenderFieldText(field.value, symbols.get());
        output << " " << field.key << "=";
        if (rendered.find('\n') == std::string::npos) {
            output << rendered;
            continue;
        }
        output << '\n' << "  ";
        AppendIndented(output, rendered);
    }
    return output.str();
}

std::string Logger::RenderJson(const LogRecord& record) const {
    std::shared_ptr<const GuestSymbolProvider> symbols;
    {
        std::scoped_lock lock(mutex_);
        symbols = symbol_provider_;
    }
    const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        record.wall.time_since_epoch()).count();
    JsonWriter writer;
    const auto root = writer.Object();
    writer.AddInteger(root, "ts_ms", wall_ms);
    writer.AddUnsignedInteger(root, "frame", record.frame);
    writer.AddUnsignedInteger(root, "guest_ticks", record.guest_ticks);
    writer.AddUnsignedInteger(root, "host_thread", record.host_thread);
    writer.AddUnsignedInteger(root, "guest_thread", record.guest_thread);
    writer.AddString(root, "level", ToString(record.level));
    writer.AddString(root, "category", record.category);
    writer.AddString(root, "message", record.message);
    const auto fields = writer.Object();
    for (const auto& field : record.fields) {
        writer.Add(fields, field.key, RenderFieldJson(writer, field.value, symbols.get()));
    }
    writer.Add(root, "fields", fields);
    return writer.Serialize(root);
}

std::optional<SymbolizedAddress> Logger::ResolveGuestAddress(
    const std::uint64_t address) const {
    std::shared_ptr<const GuestSymbolProvider> symbols;
    {
        std::scoped_lock lock(mutex_);
        symbols = symbol_provider_;
    }
    return symbols ? symbols->Resolve(address) : std::nullopt;
}

std::uint64_t Logger::SuppressedCount(const std::string_view category,
                                      const std::string_view message) const {
    std::scoped_lock lock(mutex_);
    const auto item = rate_states_.find(std::string(category) + '\n' + std::string(message));
    return item == rate_states_.end() ? 0 : item->second.suppressed;
}

std::size_t Logger::Capacity() const noexcept { return capacity_; }

std::uint64_t Logger::DroppedCount() const {
    std::scoped_lock lock(mutex_);
    return dropped_;
}

void Logger::DumpRingJsonl(const std::filesystem::path& path) const {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("cannot create ring dump: " + path.string());
    for (const auto& record : Snapshot()) output << RenderJson(record) << '\n';
}

void Logger::DumpDiagnosticBundle(const std::filesystem::path& directory,
                                  const CapabilityLedger& ledger,
                                  const std::string_view summary,
                                  const std::string_view session_json) const {
    std::filesystem::create_directories(directory);
    WriteUtf8(directory / "summary.txt", summary);
    JsonParseError parse_error;
    auto session = JsonDocument::ParseStrict(session_json, parse_error);
    if (!session) {
        throw std::invalid_argument("session diagnostic JSON is invalid: " +
                                    parse_error.message);
    }
    JsonWriter session_writer;
    WriteUtf8(directory / "session.json",
              session_writer.Serialize(session_writer.Copy(session->Root())));
    DumpRingJsonl(directory / "ring.jsonl");

    JsonWriter writer;
    const auto root = writer.Object();
    const auto unimplemented = writer.Array();
    for (const auto& hit : ledger.Unimplemented()) {
        const auto item = writer.Object();
        writer.AddString(item, "symbol", hit.id);
        writer.AddUnsignedInteger(item, "count", hit.count);
        writer.AddUnsignedInteger(item, "first_lr", hit.first_lr);
        writer.AddUnsignedInteger(item, "last_lr", hit.last_lr);
        writer.Append(unimplemented, item);
    }
    writer.Add(root, "unimplemented", unimplemented);
    WriteUtf8(directory / "unimplemented.json", writer.Serialize(root));
}

std::string_view ToString(const LogLevel level) noexcept {
    switch (level) {
    case LogLevel::trace: return "trace";
    case LogLevel::debug: return "debug";
    case LogLevel::info: return "info";
    case LogLevel::warn: return "warn";
    case LogLevel::error: return "error";
    case LogLevel::fatal: return "fatal";
    }
    return "unknown";
}

}  // namespace ogplay::base
