// Compiled twice: to A32 machine code for the guest and natively as the expected-result oracle.
// Only 32-bit arithmetic and memory offsets, so both builds compute the same values.
#include <stdint.h>

#ifndef GUEST
#define GUEST(name) name
#endif
#define NOINLINE __attribute__((noinline))

static NOINLINE void Fill(uint32_t* p, uint32_t count, uint32_t seed) {
    for (uint32_t i = 0; i < count; ++i) {
        seed = seed * 1664525u + 1013904223u;
        p[i] = seed;
    }
}

static NOINLINE uint32_t Crc32(const uint32_t* table, const uint8_t* p, uint32_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    while (size-- != 0)
        crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

uint32_t GUEST(mixed_crc32)(uint32_t n, uint32_t* m) {
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k)
            c = (c & 1) != 0 ? (c >> 1) ^ 0xEDB88320u : c >> 1;
        m[i] = c;
    }
    Fill(m + 256, 1024, 1);
    uint32_t sum = 0;
    while (n-- != 0) {
        m[256 + (n & 1023)] += sum;
        sum += Crc32(m, (const uint8_t*)(m + 256), 4096);
    }
    return sum;
}

static NOINLINE void QuickSort(int32_t* a, int32_t low, int32_t high) {
    while (low < high) {
        const int32_t pivot = a[(low + high) >> 1];
        int32_t i = low;
        int32_t j = high;
        while (i <= j) {
            while (a[i] < pivot)
                ++i;
            while (a[j] > pivot)
                --j;
            if (i <= j) {
                const int32_t t = a[i];
                a[i++] = a[j];
                a[j--] = t;
            }
        }
        if (j - low < high - i) {
            QuickSort(a, low, j);
            low = i;
        } else {
            QuickSort(a, i, high);
            high = j;
        }
    }
}

uint32_t GUEST(mixed_sort)(uint32_t n, uint32_t* m) {
    uint32_t sum = 0;
    while (n-- != 0) {
        Fill(m, 1024, n);
        QuickSort((int32_t*)m, 0, 1023);
        sum = sum * 31 + m[0] + m[511] + m[1023];
    }
    return sum;
}

uint32_t GUEST(mixed_matmul)(uint32_t n, uint32_t* m) {
    int32_t* a = (int32_t*)m;
    int32_t* b = a + 1024;
    int32_t* c = b + 1024;
    Fill(m, 2048, 5);
    uint32_t sum = 0;
    while (n-- != 0) {
        for (uint32_t i = 0; i < 32; ++i) {
            for (uint32_t j = 0; j < 32; ++j) {
                int32_t t = 0;
                for (uint32_t k = 0; k < 32; ++k)
                    t += a[i * 32 + k] * b[k * 32 + j];
                c[i * 32 + j] = t;
            }
        }
        a[n & 1023] ^= c[(n * 7) & 1023];
        sum += (uint32_t)c[n & 1023];
    }
    return sum;
}

static inline uint32_t Rol(uint32_t v, unsigned s) {
    return (v << s) | (v >> (32 - s));
}

static NOINLINE void Sha1Block(uint32_t* h, const uint32_t* in, uint32_t* w) {
    for (unsigned i = 0; i < 16; ++i)
        w[i] = in[i];
    for (unsigned i = 16; i < 80; ++i)
        w[i] = Rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (unsigned i = 0; i < 80; ++i) {
        uint32_t f;
        if (i < 20) {
            f = ((b & c) | (~b & d)) + 0x5A827999u;
        } else if (i < 40) {
            f = (b ^ c ^ d) + 0x6ED9EBA1u;
        } else if (i < 60) {
            f = ((b & c) | (b & d) | (c & d)) + 0x8F1BBCDCu;
        } else {
            f = (b ^ c ^ d) + 0xCA62C1D6u;
        }
        const uint32_t t = Rol(a, 5) + f + e + w[i];
        e = d;
        d = c;
        c = Rol(b, 30);
        b = a;
        a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

uint32_t GUEST(mixed_sha1)(uint32_t n, uint32_t* m) {
    Fill(m, 1024, 9);
    uint32_t* h = m + 1024;
    h[0] = 0x67452301u;
    h[1] = 0xEFCDAB89u;
    h[2] = 0x98BADCFEu;
    h[3] = 0x10325476u;
    h[4] = 0xC3D2E1F0u;
    while (n-- != 0)
        Sha1Block(h, m + (n & 63) * 16, m + 1040);
    return h[0] ^ h[1] ^ h[2] ^ h[3] ^ h[4];
}

// A byte-code loop: switch dispatch, sub-word loads and unpredictable control flow.
uint32_t GUEST(mixed_switch)(uint32_t n, uint32_t* m) {
    Fill(m, 1024, 21);
    const uint8_t* code = (const uint8_t*)m;
    uint16_t* half = (uint16_t*)(m + 1024);
    for (uint32_t i = 0; i < 256; ++i)
        half[i] = (uint16_t)(i * 257);
    uint32_t a = 1;
    uint32_t b = 2;
    uint32_t pc = 0;
    while (n-- != 0) {
        const uint32_t op = code[pc & 4095];
        ++pc;
        switch (op & 15) {
        case 0: a += b; break;
        case 1: b ^= a; break;
        case 2: a = (a << 3) | (a >> 29); break;
        case 3: b += half[a & 255]; break;
        case 4: half[b & 255] = (uint16_t)a; break;
        case 5: a -= op; break;
        case 6:
            if ((int32_t)a < 0) b += 5;
            break;
        case 7: pc += a & 7; break;
        case 8: a = a * 33 + op; break;
        case 9: b = (uint32_t)((int32_t)b >> 1) + op; break;
        case 10: a ^= (uint32_t)(int32_t)(int16_t)half[op]; break;
        case 11: b = a > b ? a - b : b - a; break;
        case 12: a += (uint8_t)b; break;
        case 13: b |= 1u << (a & 31); break;
        case 14: a &= ~(b >> 3); break;
        default: b -= a; break;
        }
    }
    return a ^ b ^ pc;
}

static NOINLINE uint32_t Fib(uint32_t n) {
    return n < 2 ? n : Fib(n - 1) + Fib(n - 2);
}

uint32_t GUEST(mixed_fib)(uint32_t n, uint32_t* m) {
    uint32_t sum = m[0] = 0;
    while (n-- != 0)
        sum += Fib(15 + (n & 1));
    return sum;
}

// Everything above in comparable shares.
uint32_t GUEST(mixed_all)(uint32_t n, uint32_t* m) {
    uint32_t sum = 0;
    while (n-- != 0) {
        sum = sum * 31 + GUEST(mixed_crc32)(4 + (n & 1), m);
        sum = sum * 31 + GUEST(mixed_sort)(1, m);
        sum = sum * 31 + GUEST(mixed_matmul)(1, m);
        sum = sum * 31 + GUEST(mixed_sha1)(60, m);
        sum = sum * 31 + GUEST(mixed_switch)(10000, m);
        sum = sum * 31 + GUEST(mixed_fib)(4, m);
    }
    return sum;
}
