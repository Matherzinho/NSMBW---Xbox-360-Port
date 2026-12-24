#pragma once
// Substitui <immintrin.h> no Xbox 360: o Xenon não tem SSE. Cada função reproduz o resultado
// da instrução do x86, inclusive a ordem de bytes do x86 nas cargas e nos bytes das pistas,
// para o código do runtime continuar igual. É lento; as rotas quentes serão trocadas depois.
#include <cstdint>
#include <cstring>

struct __m128 { uint32_t u[4]; };
struct __m128d { uint32_t u[4]; };
struct __m128i { uint32_t u[4]; };

#define _MM_SHUFFLE(a, b, c, d) (((a) << 6) | ((b) << 4) | ((c) << 2) | (d))
#define XSSE inline __attribute__((always_inline))

XSSE float xsse_f(uint32_t v) { float f; std::memcpy(&f, &v, 4); return f; }
XSSE uint32_t xsse_b(float f) { uint32_t v; std::memcpy(&v, &f, 4); return v; }
XSSE uint8_t xsse_get8(const __m128i& a, int i) { return static_cast<uint8_t>(a.u[i / 4] >> (8 * (i % 4))); }
XSSE uint64_t xsse_get64(const uint32_t* u) { return u[0] | (static_cast<uint64_t>(u[1]) << 32); }
XSSE void xsse_set8(__m128i& a, int i, uint8_t v) {
    const int s = 8 * (i % 4);
    a.u[i / 4] = (a.u[i / 4] & ~(0xFFu << s)) | (static_cast<uint32_t>(v) << s);
}
XSSE uint64_t xsse_le64(uint64_t v) {
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return __builtin_bswap64(v);
#else
    return v;
#endif
}

XSSE __m128 _mm_castpd_ps(__m128d a) { return {{a.u[0], a.u[1], a.u[2], a.u[3]}}; }
XSSE __m128d _mm_castps_pd(__m128 a) { return {{a.u[0], a.u[1], a.u[2], a.u[3]}}; }
XSSE __m128i _mm_castps_si128(__m128 a) { return {{a.u[0], a.u[1], a.u[2], a.u[3]}}; }
XSSE __m128 _mm_castsi128_ps(__m128i a) { return {{a.u[0], a.u[1], a.u[2], a.u[3]}}; }

XSSE __m128d _mm_set_sd(double d) {
    uint64_t v; std::memcpy(&v, &d, 8);
    return {{static_cast<uint32_t>(v), static_cast<uint32_t>(v >> 32), 0, 0}};
}
XSSE double _mm_cvtsd_f64(__m128d a) {
    const uint64_t v = xsse_get64(a.u); double d; std::memcpy(&d, &v, 8); return d;
}
XSSE __m128 _mm_set_ss(float f) { return {{xsse_b(f), 0, 0, 0}}; }
XSSE __m128 _mm_set1_ps(float f) { const uint32_t b = xsse_b(f); return {{b, b, b, b}}; }
XSSE __m128 _mm_setzero_ps() { return {{0, 0, 0, 0}}; }
XSSE float _mm_cvtss_f32(__m128 a) { return xsse_f(a.u[0]); }
XSSE __m128i _mm_set1_epi32(int v) { const uint32_t b = static_cast<uint32_t>(v); return {{b, b, b, b}}; }

#define XSSE_LANES_F(name, expr) \
    XSSE __m128 name(__m128 a, __m128 b) { \
        __m128 r; \
        for (int i = 0; i < 4; i++) { const float x = xsse_f(a.u[i]), y = xsse_f(b.u[i]); r.u[i] = xsse_b(expr); } \
        return r; \
    }
XSSE_LANES_F(_mm_add_ps, x + y)
XSSE_LANES_F(_mm_sub_ps, x - y)
XSSE_LANES_F(_mm_mul_ps, x * y)
XSSE_LANES_F(_mm_div_ps, x / y)
// Como no x86: se uma pista for NaN ou as duas forem zero, o resultado é a segunda.
XSSE_LANES_F(_mm_max_ps, x > y ? x : y)
XSSE_LANES_F(_mm_min_ps, x < y ? x : y)
#undef XSSE_LANES_F

XSSE __m128 _mm_fmadd_ps(__m128 a, __m128 b, __m128 c) {
    __m128 r;
    for (int i = 0; i < 4; i++) r.u[i] = xsse_b(__builtin_fmaf(xsse_f(a.u[i]), xsse_f(b.u[i]), xsse_f(c.u[i])));
    return r;
}
XSSE __m128 _mm_fmsub_ps(__m128 a, __m128 b, __m128 c) {
    __m128 r;
    for (int i = 0; i < 4; i++) r.u[i] = xsse_b(__builtin_fmaf(xsse_f(a.u[i]), xsse_f(b.u[i]), -xsse_f(c.u[i])));
    return r;
}

#define XSSE_BITS(type, name, expr) \
    XSSE type name(type a, type b) { \
        type r; \
        for (int i = 0; i < 4; i++) { const uint32_t x = a.u[i], y = b.u[i]; r.u[i] = (expr); } \
        return r; \
    }
XSSE_BITS(__m128, _mm_and_ps, x & y)
XSSE_BITS(__m128, _mm_or_ps, x | y)
XSSE_BITS(__m128, _mm_xor_ps, x ^ y)
XSSE_BITS(__m128, _mm_andnot_ps, ~x & y)
XSSE_BITS(__m128d, _mm_andnot_pd, ~x & y)
XSSE_BITS(__m128i, _mm_and_si128, x & y)
XSSE_BITS(__m128i, _mm_or_si128, x | y)
XSSE_BITS(__m128i, _mm_andnot_si128, ~x & y)
XSSE_BITS(__m128i, _mm_cmpgt_epi32, static_cast<int32_t>(x) > static_cast<int32_t>(y) ? 0xFFFFFFFFu : 0u)
XSSE_BITS(__m128i, _mm_cmplt_epi32, static_cast<int32_t>(x) < static_cast<int32_t>(y) ? 0xFFFFFFFFu : 0u)
#undef XSSE_BITS

XSSE __m128 _mm_cmpord_ps(__m128 a, __m128 b) {
    __m128 r;
    for (int i = 0; i < 4; i++) {
        const float x = xsse_f(a.u[i]), y = xsse_f(b.u[i]);
        r.u[i] = (x == x && y == y) ? 0xFFFFFFFFu : 0u;
    }
    return r;
}
XSSE __m128d _mm_cmplt_sd(__m128d a, __m128d b) {
    const uint32_t m = _mm_cvtsd_f64(a) < _mm_cvtsd_f64(b) ? 0xFFFFFFFFu : 0u;
    return {{m, m, a.u[2], a.u[3]}};
}

XSSE __m128 _mm_shuffle_ps(__m128 a, __m128 b, int imm) {
    return {{a.u[imm & 3], a.u[(imm >> 2) & 3], b.u[(imm >> 4) & 3], b.u[(imm >> 6) & 3]}};
}
XSSE __m128 _mm_unpacklo_ps(__m128 a, __m128 b) { return {{a.u[0], b.u[0], a.u[1], b.u[1]}}; }

XSSE __m128i _mm_cvtsi64_si128(long long v) {
    return {{static_cast<uint32_t>(v), static_cast<uint32_t>(static_cast<uint64_t>(v) >> 32), 0, 0}};
}
XSSE long long _mm_cvtsi128_si64(__m128i a) { return static_cast<long long>(xsse_get64(a.u)); }
XSSE int _mm_cvtsi128_si32(__m128i a) { return static_cast<int>(a.u[0]); }

XSSE __m128i _mm_cvttps_epi32(__m128 a) {
    __m128i r;
    for (int i = 0; i < 4; i++) {
        const float f = xsse_f(a.u[i]);
        r.u[i] = (f >= -2147483648.0f && f < 2147483648.0f)
            ? static_cast<uint32_t>(static_cast<int32_t>(f)) : 0x80000000u;
    }
    return r;
}

XSSE __m128i _mm_packs_epi32(__m128i a, __m128i b) {
    __m128i r = {{0, 0, 0, 0}};
    for (int i = 0; i < 8; i++) {
        int32_t v = static_cast<int32_t>(i < 4 ? a.u[i] : b.u[i - 4]);
        v = v > 32767 ? 32767 : (v < -32768 ? -32768 : v);
        r.u[i / 2] |= (static_cast<uint32_t>(v) & 0xFFFFu) << (16 * (i % 2));
    }
    return r;
}
XSSE __m128i _mm_packus_epi16(__m128i a, __m128i b) {
    __m128i r = {{0, 0, 0, 0}};
    for (int i = 0; i < 16; i++) {
        const __m128i& s = i < 8 ? a : b;
        const int k = i % 8;
        int16_t v = static_cast<int16_t>(s.u[k / 2] >> (16 * (k % 2)));
        xsse_set8(r, i, static_cast<uint8_t>(v > 255 ? 255 : (v < 0 ? 0 : v)));
    }
    return r;
}

XSSE __m128i _mm_setr_epi8(char b0, char b1, char b2, char b3, char b4, char b5, char b6, char b7,
                           char b8, char b9, char b10, char b11, char b12, char b13, char b14, char b15) {
    const char b[16] = {b0, b1, b2, b3, b4, b5, b6, b7, b8, b9, b10, b11, b12, b13, b14, b15};
    __m128i r = {{0, 0, 0, 0}};
    for (int i = 0; i < 16; i++) xsse_set8(r, i, static_cast<uint8_t>(b[i]));
    return r;
}
XSSE __m128i _mm_shuffle_epi8(__m128i a, __m128i order) {
    __m128i r = {{0, 0, 0, 0}};
    for (int i = 0; i < 16; i++) {
        const uint8_t o = xsse_get8(order, i);
        xsse_set8(r, i, (o & 0x80) ? 0 : xsse_get8(a, o & 15));
    }
    return r;
}

XSSE __m128i _mm_loadl_epi64(const __m128i* p) {
    uint64_t v; std::memcpy(&v, p, 8);
    return _mm_cvtsi64_si128(static_cast<long long>(xsse_le64(v)));
}
XSSE void _mm_storel_epi64(__m128i* p, __m128i a) {
    const uint64_t v = xsse_le64(xsse_get64(a.u));
    std::memcpy(p, &v, 8);
}

// No MXCSR here: FTZ+DAZ are only remembered.
inline thread_local uint32_t g_xsseCsr = 0x1F80;
inline uint32_t _mm_getcsr() { return g_xsseCsr; }
inline void _mm_setcsr(uint32_t v) {
    g_xsseCsr = v;
    // FPSCR[NI] isn't touched: NI only flushes denormals.
}
#undef XSSE
