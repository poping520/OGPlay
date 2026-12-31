// Same loop bodies for ARMv7 guests and native timing. Keep four independent lanes,
// and consume each pass so the compiler cannot elide the loads and stores.
#include <stdint.h>

#if defined(_MSC_VER) && !defined(__clang__)
// No vector extensions in cl. Use the reference interpreter for these checks.
constexpr auto neon_int = nullptr, neon_f32 = nullptr, neon_pairs = nullptr, neon_all = nullptr;
#else
typedef uint32_t U4 __attribute__((vector_size(16)));
typedef float F4 __attribute__((vector_size(16)));

static inline uint32_t Fold(U4 x) {
    return x[0] ^ x[1] ^ x[2] ^ x[3];
}

__attribute__((noinline)) uint32_t neon_int(uint32_t n, uint32_t* data) {
    U4 a = {13, 27, 55, 111};
    U4 b = {1, 3, 5, 7};
    const U4 factor = {31, 33, 65, 129};
    (void)data;
    for (uint32_t i = 0; i < n; ++i) {
        for (unsigned j = 0; j < 64; ++j) {
            a = a * factor + b;
            b = (b + factor) ^ a;
        }
    }
    return Fold(a + b);
}

__attribute__((noinline)) uint32_t neon_f32(uint32_t n, uint32_t* data) {
    F4* points = (F4*)data;
    const F4 scale = {0.875f, 0.75f, 0.625f, 0.5f};
    const F4 delta = {0.03125f, 0.5f, 1.25f, 2.0f};
    for (unsigned i = 0; i < 128; ++i)
        points[i] = delta * (float)i;
    F4 sum = {};
    for (uint32_t i = 0; i < n; ++i) {
        for (unsigned j = 0; j < 128; ++j) {
            F4 next = points[j] * scale + delta;
            points[j] = next;
            sum += next;
        }
    }
    return Fold((U4)sum);
}

__attribute__((noinline)) uint32_t neon_pairs(uint32_t n, uint32_t* data) {
    U4* xy = (U4*)data;
    for (unsigned i = 0; i < 256; ++i)
        xy[i] = (U4){11, 37, 89, 97} + i;
    U4 sum = {};
    for (uint32_t i = 0; i < n; ++i) {
        for (unsigned j = 0; j < 256; j += 2) {
            U4 x = __builtin_shufflevector(xy[j], xy[j + 1], 0, 2, 4, 6);
            U4 y = __builtin_shufflevector(xy[j], xy[j + 1], 1, 3, 5, 7);
            x += y;
            y ^= x;
            xy[j] = __builtin_shufflevector(x, y, 0, 4, 1, 5);
            xy[j + 1] = __builtin_shufflevector(x, y, 2, 6, 3, 7);
            sum += x;
        }
    }
    return Fold(sum);
}

uint32_t neon_all(uint32_t n, uint32_t* data) {
    uint32_t result = neon_int(n, data);
    result ^= neon_f32(n, data);
    return result ^ neon_pairs(n, data);
}

#endif

uint32_t exclusive(uint32_t n, uint32_t* data) {
#if defined(_MSC_VER) && !defined(__clang__)
    std::atomic_ref<uint32_t> value(*data);
    value.store(0, std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; ++i)
        value.fetch_add(1, std::memory_order_relaxed);
    return value.load(std::memory_order_relaxed);
#else
    __atomic_store_n(data, 0, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < n; ++i)
        __atomic_fetch_add(data, 1, __ATOMIC_RELAXED);
    return __atomic_load_n(data, __ATOMIC_RELAXED);
#endif
}
