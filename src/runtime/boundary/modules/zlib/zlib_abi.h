#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace ogplay::runtime::zlib_boundary {
// Module-local C type descriptions. API19 ILP32 has 32-bit long/off_t, including
// the binary's *64 aliases (zlibCompileFlags=0x55). No A64 ABI is implemented.
enum class CType { pointer, unsigned_int, unsigned_long, signed_int, offset };

struct Ilp32 final {
    static consteval std::size_t Size(CType) { return 4; }

    static consteval std::size_t Alignment(CType) { return 4; }
};

template <std::size_t N>
struct Layout final {
    std::array<std::size_t, N> offsets{};
    std::size_t size{};

    consteval explicit Layout(std::array<CType, N> fields) {
        std::size_t alignment = 1;
        for (std::size_t i = 0; i < N; ++i) {
            const auto a = Ilp32::Alignment(fields[i]);
            size = (size + a - 1) / a * a;
            offsets[i] = size;
            size += Ilp32::Size(fields[i]);
            if (a > alignment) alignment = a;
        }
        size = (size + alignment - 1) / alignment * alignment;
    }
};

using C = CType;

enum StreamField : std::size_t {
    next_in,
    avail_in,
    total_in,
    next_out,
    avail_out,
    total_out,
    msg,
    state,
    zalloc,
    zfree,
    opaque,
    data_type,
    adler,
    reserved
};

inline constexpr Layout<14> stream_layout({C::pointer, C::unsigned_int, C::unsigned_long, C::pointer, C::unsigned_int,
                                           C::unsigned_long, C::pointer, C::pointer, C::pointer, C::pointer, C::pointer,
                                           C::signed_int, C::unsigned_long, C::unsigned_long});

enum HeaderField : std::size_t {
    text,
    time,
    xflags,
    os,
    extra,
    extra_len,
    extra_max,
    name,
    name_max,
    comment,
    comm_max,
    hcrc,
    done
};

inline constexpr Layout<13> header_layout({C::signed_int, C::unsigned_long, C::signed_int, C::signed_int, C::pointer,
                                           C::unsigned_int, C::unsigned_int, C::pointer, C::unsigned_int, C::pointer,
                                           C::unsigned_int, C::signed_int, C::signed_int});

enum FileField : std::size_t { have, next, position };

inline constexpr Layout<3> file_layout({C::unsigned_int, C::pointer, C::offset});
static_assert(stream_layout.size == 56 && header_layout.size == 52 && file_layout.size == 12);
}  // namespace ogplay::runtime::zlib_boundary
