#include "yaniko/runtime.h"

#include <float.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 固定大小栈上大整数，专供 IEEE-754 float/double Dragon4 最短十进制格式化 */
#define YKRT_BIGINT_WORDS 44u

typedef struct YkBigInt {
    uint32_t len;
    uint32_t words[YKRT_BIGINT_WORDS];
} YkBigInt;

static void bigint_zero(YkBigInt* b) {
    b->len = 0;
    memset(b->words, 0, sizeof(b->words));
}

static void bigint_from_u64(YkBigInt* b, uint64_t v) {
    bigint_zero(b);
    if (v == 0) {
        return;
    }
    b->words[0] = (uint32_t)(v & 0xFFFFFFFFu);
    uint32_t hi = (uint32_t)(v >> 32u);
    if (hi != 0) {
        b->words[1] = hi;
        b->len = 2;
    } else {
        b->len = 1;
    }
}

static void bigint_normalize(YkBigInt* b) {
    while (b->len > 0 && b->words[b->len - 1u] == 0) {
        --b->len;
    }
}

static int bigint_cmp(const YkBigInt* a, const YkBigInt* b) {
    if (a->len != b->len) {
        return (a->len < b->len) ? -1 : 1;
    }
    for (uint32_t i = a->len; i > 0; --i) {
        uint32_t aw = a->words[i - 1u];
        uint32_t bw = b->words[i - 1u];
        if (aw != bw) {
            return (aw < bw) ? -1 : 1;
        }
    }
    return 0;
}

static void bigint_add(YkBigInt* dst, const YkBigInt* a, const YkBigInt* b) {
    uint32_t n = (a->len > b->len) ? a->len : b->len;
    uint64_t carry = 0;
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t av = (i < a->len) ? (uint64_t)a->words[i] : 0u;
        uint64_t bv = (i < b->len) ? (uint64_t)b->words[i] : 0u;
        uint64_t sum = av + bv + carry;
        dst->words[i] = (uint32_t)(sum & 0xFFFFFFFFu);
        carry = sum >> 32u;
    }
    if (carry != 0 && n < YKRT_BIGINT_WORDS) {
        dst->words[n++] = (uint32_t)carry;
    }
    dst->len = n;
    bigint_normalize(dst);
}

static void bigint_sub_inplace(YkBigInt* a, const YkBigInt* b) {
    uint64_t borrow = 0;
    for (uint32_t i = 0; i < a->len; ++i) {
        uint64_t av = (uint64_t)a->words[i];
        uint64_t bv = (i < b->len) ? (uint64_t)b->words[i] : 0u;
        uint64_t sub = bv + borrow;
        if (av >= sub) {
            a->words[i] = (uint32_t)(av - sub);
            borrow = 0;
        } else {
            a->words[i] = (uint32_t)((1ULL << 32u) + av - sub);
            borrow = 1;
        }
    }
    bigint_normalize(a);
}

static void bigint_mul_u32(YkBigInt* b, uint32_t m) {
    if (b->len == 0 || m == 0) {
        bigint_zero(b);
        return;
    }
    uint64_t carry = 0;
    for (uint32_t i = 0; i < b->len; ++i) {
        uint64_t prod = (uint64_t)b->words[i] * (uint64_t)m + carry;
        b->words[i] = (uint32_t)(prod & 0xFFFFFFFFu);
        carry = prod >> 32u;
    }
    if (carry != 0 && b->len < YKRT_BIGINT_WORDS) {
        b->words[b->len++] = (uint32_t)carry;
    }
}

static void bigint_shift_left(YkBigInt* b, uint32_t bits) {
    if (b->len == 0 || bits == 0) {
        return;
    }
    uint32_t word_shift = bits / 32u;
    uint32_t bit_shift = bits % 32u;
    uint32_t old_len = b->len;
    if (bit_shift == 0) {
        for (uint32_t i = old_len; i > 0; --i) {
            uint32_t dst_idx = i - 1u + word_shift;
            if (dst_idx < YKRT_BIGINT_WORDS) {
                b->words[dst_idx] = b->words[i - 1u];
            }
        }
        for (uint32_t i = 0; i < word_shift && i < YKRT_BIGINT_WORDS; ++i) {
            b->words[i] = 0;
        }
        b->len = old_len + word_shift;
        if (b->len > YKRT_BIGINT_WORDS) {
            b->len = YKRT_BIGINT_WORDS;
        }
    } else {
        uint32_t new_len = old_len + word_shift + 1u;
        if (new_len > YKRT_BIGINT_WORDS) {
            new_len = YKRT_BIGINT_WORDS;
        }
        memset(b->words + old_len, 0, sizeof(uint32_t) * (YKRT_BIGINT_WORDS - old_len));
        for (uint32_t i = old_len; i > 0; --i) {
            uint32_t w = b->words[i - 1u];
            b->words[i - 1u] = 0;
            uint32_t dst = i - 1u + word_shift;
            if (dst + 1u < YKRT_BIGINT_WORDS) {
                b->words[dst + 1u] |= w >> (32u - bit_shift);
            }
            if (dst < YKRT_BIGINT_WORDS) {
                b->words[dst] |= w << bit_shift;
            }
        }
        b->len = new_len;
        bigint_normalize(b);
    }
}

static void bigint_mul_pow10(YkBigInt* b, uint32_t exp10) {
    while (exp10 >= 9u) {
        bigint_mul_u32(b, 1000000000u);
        exp10 -= 9u;
    }
    if (exp10 > 0) {
        uint32_t p = 1u;
        for (uint32_t i = 0; i < exp10; ++i) {
            p *= 10u;
        }
        bigint_mul_u32(b, p);
    }
}

static uint32_t bigint_bit_len_u64(uint64_t v) {
    uint32_t n = 0;
    while (v > 0) {
        v >>= 1u;
        ++n;
    }
    return n;
}

static int dragon4_format_ieee(int sign, uint64_t f, int32_t k, int unequal, int even_mantissa, char* out_buf, size_t out_cap) {
    YkBigInt r;
    YkBigInt s;
    YkBigInt m_plus;
    YkBigInt m_minus;

    if (k >= 0) {
        bigint_from_u64(&r, f);
        bigint_from_u64(&s, 1);
        bigint_from_u64(&m_plus, 1);
        bigint_from_u64(&m_minus, 1);
        if (!unequal) {
            bigint_shift_left(&r, (uint32_t)k + 1u);
            bigint_shift_left(&s, 1u);
            bigint_shift_left(&m_plus, (uint32_t)k);
            bigint_shift_left(&m_minus, (uint32_t)k);
        } else {
            bigint_shift_left(&r, (uint32_t)k + 2u);
            bigint_shift_left(&s, 2u);
            bigint_shift_left(&m_plus, (uint32_t)k + 1u);
            bigint_shift_left(&m_minus, (uint32_t)k);
        }
    } else {
        bigint_from_u64(&r, f);
        bigint_from_u64(&s, 1);
        bigint_from_u64(&m_plus, 1);
        bigint_from_u64(&m_minus, 1);
        if (!unequal) {
            bigint_shift_left(&r, 1u);
            bigint_shift_left(&s, (uint32_t)(-k) + 1u);
        } else {
            bigint_shift_left(&r, 2u);
            bigint_shift_left(&s, (uint32_t)(-k) + 2u);
            bigint_shift_left(&m_plus, 1u);
        }
    }

    int32_t log2_v = k + (int32_t)bigint_bit_len_u64(f) - 1;
    int32_t k10 = (int32_t)floor((double)log2_v * 0.30102999566398119521) + 1;
    if (k10 > 0) {
        bigint_mul_pow10(&s, (uint32_t)k10);
    } else if (k10 < 0) {
        uint32_t p = (uint32_t)(-k10);
        bigint_mul_pow10(&r, p);
        bigint_mul_pow10(&m_plus, p);
        bigint_mul_pow10(&m_minus, p);
    }

    YkBigInt r_plus_m;
    bigint_add(&r_plus_m, &r, &m_plus);
    while (bigint_cmp(&r_plus_m, &s) > 0 || (even_mantissa && bigint_cmp(&r_plus_m, &s) == 0)) {
        bigint_mul_u32(&s, 10u);
        ++k10;
    }

    for (;;) {
        YkBigInt tmp = r_plus_m;
        bigint_mul_u32(&tmp, 10u);
        int c = bigint_cmp(&tmp, &s);
        if (c < 0 || (!even_mantissa && c == 0)) {
            bigint_mul_u32(&r, 10u);
            bigint_mul_u32(&m_plus, 10u);
            bigint_mul_u32(&m_minus, 10u);
            r_plus_m = tmp;
            --k10;
        } else {
            break;
        }
    }

    char digits[32];
    int digit_count = 0;

    for (;;) {
        bigint_mul_u32(&r, 10u);
        bigint_mul_u32(&m_plus, 10u);
        bigint_mul_u32(&m_minus, 10u);

        uint32_t q = 0;
        while (bigint_cmp(&r, &s) >= 0) {
            bigint_sub_inplace(&r, &s);
            ++q;
        }

        int cmp_low = bigint_cmp(&r, &m_minus);
        int low = even_mantissa ? (cmp_low <= 0) : (cmp_low < 0);

        bigint_add(&r_plus_m, &r, &m_plus);
        int cmp_high = bigint_cmp(&r_plus_m, &s);
        int high = even_mantissa ? (cmp_high >= 0) : (cmp_high > 0);

        if (!low && !high) {
            digits[digit_count++] = (char)('0' + q);
            if (digit_count >= 30) {
                break;
            }
        } else if (low && !high) {
            digits[digit_count++] = (char)('0' + q);
            break;
        } else if (!low && high) {
            digits[digit_count++] = (char)('0' + q + 1u);
            break;
        } else {
            YkBigInt two_r = r;
            bigint_shift_left(&two_r, 1u);
            int cmp_mid = bigint_cmp(&two_r, &s);
            if (cmp_mid < 0) {
                digits[digit_count++] = (char)('0' + q);
            } else if (cmp_mid > 0) {
                digits[digit_count++] = (char)('0' + q + 1u);
            } else {
                digits[digit_count++] = (char)('0' + (((q & 1u) == 0) ? q : (q + 1u)));
            }
            break;
        }
    }

    /* 若首位是 '0'（可能由前置进位条件极少数边界引起），去掉多余前导 0 并调整 k10 */
    int start = 0;
    while (start + 1 < digit_count && digits[start] == '0') {
        ++start;
        --k10;
    }
    int len = digit_count - start;
    const char* d = digits + start;

    /* 按 LANG 3.2（与 Kotlin 一致）：|v| 在 [1e-3, 1e7) 内用定点形式并总带小数点，之外用科学计数法 */
    int sci_exp = k10 - 1;
    size_t pos = 0;
    if (sign && pos + 1 < out_cap) {
        out_buf[pos++] = '-';
    }

    if (sci_exp >= -3 && sci_exp < 7) {
        if (sci_exp < 0) {
            out_buf[pos++] = '0';
            out_buf[pos++] = '.';
            int zeros = -sci_exp - 1;
            for (int i = 0; i < zeros && pos + 1 < out_cap; ++i) {
                out_buf[pos++] = '0';
            }
            for (int i = 0; i < len && pos + 1 < out_cap; ++i) {
                out_buf[pos++] = d[i];
            }
        } else if (sci_exp < len - 1) {
            int int_digits = sci_exp + 1;
            for (int i = 0; i < int_digits && pos + 1 < out_cap; ++i) {
                out_buf[pos++] = d[i];
            }
            if (pos + 1 < out_cap) {
                out_buf[pos++] = '.';
            }
            for (int i = int_digits; i < len && pos + 1 < out_cap; ++i) {
                out_buf[pos++] = d[i];
            }
        } else {
            for (int i = 0; i < len && pos + 1 < out_cap; ++i) {
                out_buf[pos++] = d[i];
            }
            int zeros = (sci_exp + 1) - len;
            for (int i = 0; i < zeros && pos + 1 < out_cap; ++i) {
                out_buf[pos++] = '0';
            }
            if (pos + 2 < out_cap) {
                out_buf[pos++] = '.';
                out_buf[pos++] = '0';
            }
        }
    } else {
        out_buf[pos++] = d[0];
        if (pos + 1 < out_cap) {
            out_buf[pos++] = '.';
        }
        if (len > 1) {
            for (int i = 1; i < len && pos + 1 < out_cap; ++i) {
                out_buf[pos++] = d[i];
            }
        } else if (pos + 1 < out_cap) {
            out_buf[pos++] = '0';
        }
        int written = snprintf(out_buf + pos, out_cap - pos, "E%d", sci_exp);
        if (written > 0) {
            pos += (size_t)written;
        }
    }

    if (pos >= out_cap) {
        pos = out_cap - 1u;
    }
    out_buf[pos] = '\0';
    return (int)pos;
}

static YkString* format_f32_internal(YkSpace* space, float v) {
    uint32_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    int sign = (int)(bits >> 31u);
    uint32_t exp = (bits >> 23u) & 0xFFu;
    uint32_t mant = bits & 0x7FFFFFu;

    if (exp == 0xFFu) {
        if (mant != 0) {
            return yk_string_new(space, "NaN", 3u);
        }
        return sign ? yk_string_new(space, "-Infinity", 9u) : yk_string_new(space, "Infinity", 8u);
    }
    if (exp == 0 && mant == 0) {
        return sign ? yk_string_new(space, "-0.0", 4u) : yk_string_new(space, "0.0", 3u);
    }

    uint64_t f = (exp == 0) ? (uint64_t)mant : ((1ULL << 23u) | (uint64_t)mant);
    int32_t k = (exp == 0) ? -149 : ((int32_t)exp - 127 - 23);
    int unequal = (exp > 1u && mant == 0);
    int even_mantissa = ((mant & 1u) == 0);

    char buf[64];
    int len = dragon4_format_ieee(sign, f, k, unequal, even_mantissa, buf, sizeof(buf));
    return yk_string_new(space, buf, (uint32_t)len);
}

static YkString* format_f64_internal(YkSpace* space, double v) {
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    int sign = (int)(bits >> 63u);
    uint32_t exp = (uint32_t)((bits >> 52u) & 0x7FFu);
    uint64_t mant = bits & 0x000FFFFFFFFFFFFFULL;

    if (exp == 0x7FFu) {
        if (mant != 0) {
            return yk_string_new(space, "NaN", 3u);
        }
        return sign ? yk_string_new(space, "-Infinity", 9u) : yk_string_new(space, "Infinity", 8u);
    }
    if (exp == 0 && mant == 0) {
        return sign ? yk_string_new(space, "-0.0", 4u) : yk_string_new(space, "0.0", 3u);
    }

    uint64_t f = (exp == 0) ? mant : ((1ULL << 52u) | mant);
    int32_t k = (exp == 0) ? -1074 : ((int32_t)exp - 1023 - 52);
    int unequal = (exp > 1u && mant == 0);
    int even_mantissa = ((mant & 1ULL) == 0);

    char buf[64];
    int len = dragon4_format_ieee(sign, f, k, unequal, even_mantissa, buf, sizeof(buf));
    return yk_string_new(space, buf, (uint32_t)len);
}

YkString* yk_fmt_i32(YkSpace* space, int32_t v) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRId32, v);
    return yk_string_new(space, buf, (uint32_t)(len > 0 ? len : 0));
}

YkString* yk_fmt_i64(YkSpace* space, int64_t v) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRId64, v);
    return yk_string_new(space, buf, (uint32_t)(len > 0 ? len : 0));
}

YkString* yk_fmt_u32(YkSpace* space, uint32_t v) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRIu32, v);
    return yk_string_new(space, buf, (uint32_t)(len > 0 ? len : 0));
}

YkString* yk_fmt_u64(YkSpace* space, uint64_t v) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%" PRIu64, v);
    return yk_string_new(space, buf, (uint32_t)(len > 0 ? len : 0));
}

YkString* yk_fmt_f32(YkSpace* space, float v) {
    return format_f32_internal(space, v);
}

YkString* yk_fmt_f64(YkSpace* space, double v) {
    return format_f64_internal(space, v);
}

YkString* yk_fmt_bool(YkSpace* space, uint8_t v) {
    if (v != 0) {
        return yk_string_new(space, "true", 4u);
    }
    return yk_string_new(space, "false", 5u);
}

YkString* yk_fmt_char(YkSpace* space, uint32_t codepoint) {
    char buf[4];
    uint32_t len = 0;
    if (codepoint <= 0x7Fu) {
        buf[0] = (char)codepoint;
        len = 1u;
    } else if (codepoint <= 0x7FFu) {
        buf[0] = (char)(0xC0u | (codepoint >> 6u));
        buf[1] = (char)(0x80u | (codepoint & 0x3Fu));
        len = 2u;
    } else if (codepoint <= 0xFFFFu) {
        buf[0] = (char)(0xE0u | (codepoint >> 12u));
        buf[1] = (char)(0x80u | ((codepoint >> 6u) & 0x3Fu));
        buf[2] = (char)(0x80u | (codepoint & 0x3Fu));
        len = 3u;
    } else {
        buf[0] = (char)(0xF0u | (codepoint >> 18u));
        buf[1] = (char)(0x80u | ((codepoint >> 12u) & 0x3Fu));
        buf[2] = (char)(0x80u | ((codepoint >> 6u) & 0x3Fu));
        buf[3] = (char)(0x80u | (codepoint & 0x3Fu));
        len = 4u;
    }
    return yk_string_new(space, buf, len);
}

YkString* yk_fmt_unit(YkSpace* space) {
    return yk_string_new(space, "Unit", 4u);
}

int8_t yk_f64_to_i8(double v) {
    if (isnan(v)) {
        return 0;
    }
    if (v >= 127.0) {
        return 127;
    }
    if (v <= -128.0) {
        return -128;
    }
    return (int8_t)(int32_t)v;
}

int16_t yk_f64_to_i16(double v) {
    if (isnan(v)) {
        return 0;
    }
    if (v >= 32767.0) {
        return 32767;
    }
    if (v <= -32768.0) {
        return -32768;
    }
    return (int16_t)(int32_t)v;
}

int32_t yk_f64_to_i32(double v) {
    if (isnan(v)) {
        return 0;
    }
    if (v >= 2147483647.0) {
        return INT32_MAX;
    }
    if (v <= -2147483648.0) {
        return INT32_MIN;
    }
    return (int32_t)v;
}

int64_t yk_f64_to_i64(double v) {
    if (isnan(v)) {
        return 0;
    }
    if (v >= 9223372036854775808.0) {
        return INT64_MAX;
    }
    if (v <= -9223372036854775808.0) {
        return INT64_MIN;
    }
    return (int64_t)v;
}

uint8_t yk_f64_to_u8(double v) {
    if (isnan(v) || v <= 0.0) {
        return 0u;
    }
    if (v >= 255.0) {
        return 255u;
    }
    return (uint8_t)(uint32_t)v;
}

uint16_t yk_f64_to_u16(double v) {
    if (isnan(v) || v <= 0.0) {
        return 0u;
    }
    if (v >= 65535.0) {
        return 65535u;
    }
    return (uint16_t)(uint32_t)v;
}

uint32_t yk_f64_to_u32(double v) {
    if (isnan(v) || v <= 0.0) {
        return 0u;
    }
    if (v >= 4294967295.0) {
        return UINT32_MAX;
    }
    return (uint32_t)v;
}

uint64_t yk_f64_to_u64(double v) {
    if (isnan(v) || v <= 0.0) {
        return 0ULL;
    }
    if (v >= 18446744073709551616.0) {
        return UINT64_MAX;
    }
    return (uint64_t)v;
}

int32_t yk_hash_f32(float v) {
    if (v == 0.0f) {
        return 0;
    }
    uint32_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    return (int32_t)bits;
}

int32_t yk_hash_f64(double v) {
    if (v == 0.0) {
        return 0;
    }
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    return (int32_t)(uint32_t)(bits ^ (bits >> 32u));
}
