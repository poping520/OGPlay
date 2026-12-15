#include "log_format.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string_view>

#include "ogplay/memory/address_space.h"

namespace ogplay::runtime {
namespace {
class WordReader {
public:
    WordReader(memory::AddressSpace& memory, const A32CallFrame& call, std::size_t first,
               std::optional<memory::GuestAddress> list)
        : memory_(memory), call_(call), list_(list), cursor_(list ? 0U : first) {}

    std::uint32_t Next() {
        const auto index = cursor_++;
        if (list_) return memory_.Read32(list_->Add(index * 4U), call_.ThreadId());
        if (index < call_.Arguments().size()) return call_.Arguments()[index];
        const auto sp = call_.StackPointer();
        if (!sp || index < 4U) throw std::length_error("guest liblog format consumes too many A32 arguments");
        return memory_.Read32(sp->Add((index - 4U) * 4U), call_.ThreadId());
    }

    std::uint64_t Next64() {
        cursor_ += ((list_ ? list_->Value() / 4U : 0U) + cursor_) & 1U;
        const auto low = Next();
        return low | (static_cast<std::uint64_t>(Next()) << 32U);
    }

private:
    memory::AddressSpace& memory_;
    const A32CallFrame& call_;
    std::optional<memory::GuestAddress> list_;
    std::size_t cursor_;
};

// Keep lookahead within the current page and the remaining literal output budget.
class FormatReader {
public:
    FormatReader(memory::AddressSpace& memory, GuestCString format, std::uint64_t thread)
        : memory_(memory), format_(format), thread_(thread) {}

    char Peek(std::size_t budget = 1U) {
        if (offset == end_) {
            if (terminated_ || format_.IsNull()) return 0;
            const auto address = format_.Address().Add(offset);
            const auto page = memory_.PageSize();
            const auto count =
                std::min({budget, sizeof(window_), static_cast<std::size_t>(page - address.Value() % page)});
            const auto size = memory_.BoundedCStringLength(address, count, thread_);
            terminated_ = size < count;
            if (!size) return 0;
            memory_.Read(address, std::as_writable_bytes(std::span{window_}.first(size)), thread_);
            end_ += size;
            start_ = offset;
        }
        return window_[offset - start_];
    }

    char Take() {
        const auto ch = Peek();
        if (ch) ++offset;
        return ch;
    }

    std::size_t Number() {
        std::size_t n = 0;
        while (Peek() >= '0' && Peek() <= '9') {
            const auto digit = static_cast<std::size_t>(Take() - '0');
            constexpr std::size_t maximum = std::numeric_limits<int>::max();
            n = n > (maximum - digit) / 10U ? maximum : n * 10U + digit;
        }
        return n;
    }

    std::size_t offset{};

private:
    memory::AddressSpace& memory_;
    GuestCString format_;
    std::uint64_t thread_;
    char window_[64]{};
    std::size_t start_{}, end_{};
    bool terminated_{};
};

struct Spec {
    char type{}, sign{};
    bool left{}, zero{}, alt{}, wide{}, word{}, half{}, positional{};
    std::size_t width{};
    std::optional<std::size_t> precision;
};

Spec Parse(FormatReader& input, WordReader& words) {
    Spec spec;
    // Defer stars until we know the conversion doesn't use positional arguments.
    std::size_t stars{}, width_star{}, precision_star{};
    for (;;) {
        const auto ch = input.Peek();
        if (ch >= '1' && ch <= '9') {
            spec.width = input.Number();
            width_star = 0;
            if (input.Peek() == '$') {
                spec.positional = true;
                return spec;
            }
            continue;
        }
        input.Take();
        switch (ch) {
        case ' ':
            if (!spec.sign) spec.sign = ' ';
            continue;
        case '+': spec.sign = '+'; continue;
        case '-': spec.left = true; continue;
        case '0': spec.zero = true; continue;
        case '#': spec.alt = true; continue;
        case 'h': spec.half = true; continue;
        case 'l':
            if (input.Peek() == 'l') {
                input.Take();
                spec.wide = true;
            } else
                spec.word = true;
            continue;
        case 'q':
        case 'j': spec.wide = true; continue;
        case 'z':
        case 't': spec.word = true; continue;
        case 'L': continue;  // A32 long double is double.
        case '*': width_star = ++stars; continue;
        case '.':
            if (input.Peek() == '*') {
                input.Take();
                precision_star = ++stars;
            } else {
                spec.precision = input.Number();
                precision_star = 0;
                if (input.Peek() == '$') {
                    spec.positional = true;
                    return spec;
                }
            }
            continue;
        default: spec.type = ch; break;
        }
        break;
    }
    for (std::size_t i = 1; i <= stars; ++i) {
        const auto value = std::bit_cast<std::int32_t>(words.Next());
        if (i == width_star) {
            if (value < 0) spec.left = true;
            spec.width = static_cast<std::size_t>(std::abs(static_cast<std::int64_t>(value)));
        } else if (i == precision_star) {
            if (value < 0)
                spec.precision.reset();
            else
                spec.precision = static_cast<std::size_t>(value);
        }
    }
    return spec;
}

struct Field {
    std::string prefix, text;
    std::size_t zeros{}, extra{};
    std::optional<memory::GuestAddress> source;
};

Field Integer(Spec& spec, WordReader& words) {
    Field field;
    const auto ch = spec.type;
    const bool signed_value = ch == 'd' || ch == 'D' || ch == 'i';
    const bool pointer = ch == 'p';
    const bool wide = spec.wide && !pointer;
    const bool half = spec.half && !spec.word && ch != 'D' && ch != 'O' && ch != 'U' && !pointer;
    std::uint64_t value = wide ? words.Next64() : words.Next();
    if (signed_value) {
        const std::int64_t number = wide   ? std::bit_cast<std::int64_t>(value)
                                    : half ? static_cast<std::int16_t>(value)
                                           : static_cast<std::int32_t>(value);
        if (number < 0) spec.sign = '-';
        if (spec.sign) field.prefix = spec.sign;
        value = number < 0 ? 0U - static_cast<std::uint64_t>(number) : static_cast<std::uint64_t>(number);
    } else if (half && !wide)
        value = static_cast<std::uint16_t>(value);
    const int radix = ch == 'o' || ch == 'O' ? 8 : ch == 'x' || ch == 'X' || pointer ? 16 : 10;
    if (pointer || (spec.alt && radix == 16 && value)) field.prefix = ch == 'X' ? "0X" : "0x";
    if (value || spec.precision != 0U) {
        char digits[32];
        const auto end = std::to_chars(digits, digits + sizeof(digits), value, radix).ptr;
        field.text.assign(digits, end);
        if (ch == 'X')
            for (auto& c : field.text)
                if (c >= 'a') c = static_cast<char>(c - 'a' + 'A');
        if (spec.alt && radix == 8 && value) field.text.insert(0, 1, '0');
    }
    if (spec.precision) {
        spec.zero = false;
        if (*spec.precision > field.text.size()) field.zeros = *spec.precision - field.text.size();
    }
    return field;
}

Field Floating(const Spec& spec, double value) {
    Field field;
    // Bionic cvt() tests value < 0, so negative zero has no sign.
    if (value < 0)
        field.prefix = "-";
    else if (spec.sign)
        field.prefix = spec.sign;
    if (!std::isfinite(value)) {
        field.text = std::isnan(value) ? "NaN" : "Inf";
        return field;
    }
    const bool general = spec.type == 'g' || spec.type == 'G';
    const auto precision = std::max<std::size_t>(general ? 1U : 0U, spec.precision.value_or(6U));
    // All binary64 fractional digits terminate within 1074 places. Additional
    // zeros affect alignment but cannot appear before the output limit.
    const auto effective = std::min<std::size_t>(precision, 1100U);
    if (!general || spec.alt) field.extra = precision - effective;
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    if (spec.alt) stream << std::showpoint;
    if (spec.type == 'E' || spec.type == 'G') stream << std::uppercase;
    if (spec.type == 'f')
        stream << std::fixed;
    else if (!general)
        stream << std::scientific;
    stream << std::setprecision(static_cast<int>(effective)) << std::abs(value);
    field.text = stream.str();
    return field;
}

}  // namespace

FormattedLog FormatLog(memory::AddressSpace& memory, const A32CallFrame& call, std::size_t format_index,
                       std::optional<memory::GuestAddress> list) {
    FormattedLog result;
    auto& out = result.text;
    FormatReader input(memory, call.CString(format_index), call.ThreadId());
    WordReader words(memory, call, format_index + 1U, list);
    const auto remaining = [&] { return kLogMessageBytes - out.size(); };
    const auto pad = [&](std::size_t count, char ch) { out.append(std::min(count, remaining()), ch); };
    while (remaining() && input.Peek(remaining())) {
        const auto start = input.offset;
        const auto ch = input.Take();
        if (ch != '%') {
            out += ch;
            continue;
        }
        auto spec = Parse(input, words);
        if (spec.positional) {
            result.positional = true;
            const auto address = call.CString(format_index).Address().Add(start);
            const auto length = memory.BoundedCStringLength(address, remaining(), call.ThreadId());
            out.resize(out.size() + length);
            if (length) memory.Read(address, std::as_writable_bytes(std::span{out}).last(length), call.ThreadId());
            break;
        }
        if (!spec.type) break;
        Field field;
        if (spec.type == 's') {
            const memory::GuestAddress source{words.Next()};
            const auto limit = std::min(spec.precision.value_or(SIZE_MAX), std::max(spec.width, remaining()));
            if (source.IsNull())
                field.text = std::string_view("(null)").substr(0, limit);
            else {
                field.source = source;
                field.extra = memory.BoundedCStringLength(source, limit, call.ThreadId());
            }
        } else if (std::string_view("diDuUoOxXp").find(spec.type) != std::string_view::npos) {
            field = Integer(spec, words);
        } else if (std::string_view("eEfgG").find(spec.type) != std::string_view::npos) {
            field = Floating(spec, std::bit_cast<double>(words.Next64()));
        } else {
            field.text = spec.type == 'c' ? static_cast<char>(words.Next()) : spec.type;
        }
        const auto size = field.prefix.size() + field.zeros + field.text.size() + field.extra;
        const auto padding = spec.width > size ? spec.width - size : 0U;
        if (!spec.left && !spec.zero) pad(padding, ' ');
        out.append(field.prefix, 0, remaining());
        if (!spec.left && spec.zero) pad(padding, '0');
        pad(field.zeros, '0');
        if (field.source) {
            const auto count = std::min(remaining(), field.extra);
            out.resize(out.size() + count);
            if (count) memory.Read(*field.source, std::as_writable_bytes(std::span{out}).last(count), call.ThreadId());
        } else
            out.append(field.text, 0, remaining());
        if (spec.left) pad(padding, ' ');
    }
    const auto nul = out.find('\0');
    if (nul != std::string::npos) out.resize(nul);
    result.truncated = !remaining();
    return result;
}
}  // namespace ogplay::runtime
