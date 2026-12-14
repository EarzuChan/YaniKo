#include <stdint.h>
#include <string.h>
#include <windows.h>

#define YK_EXT_EXPORT __declspec(dllexport)

typedef struct YkExtS1 {
    uint8_t a;
} YkExtS1;

typedef struct YkExtS3 {
    uint8_t a;
    uint8_t b;
    uint8_t c;
} YkExtS3;

typedef struct YkExtS4 {
    int16_t a;
    int16_t b;
} YkExtS4;

typedef struct YkExtS8 {
    int32_t a;
    int32_t b;
} YkExtS8;

typedef struct YkExtS12 {
    int32_t a;
    int32_t b;
    int32_t c;
} YkExtS12;

typedef struct YkExtS16 {
    int64_t lo;
    int64_t hi;
} YkExtS16;

typedef struct YkExtVec3f {
    float x;
    float y;
    float z;
} YkExtVec3f;

typedef struct YkExtVec2d {
    double x;
    double y;
} YkExtVec2d;

typedef struct YkExtBig24 {
    int64_t a;
    int64_t b;
    int64_t c;
} YkExtBig24;

/* 标量与多槽位（含 10 参数跨寄存器与栈槽混合整数/浮点）测试 */
YK_EXT_EXPORT int64_t yk_ext_scalars(int8_t i8, int16_t i16, int32_t i32, int64_t i64, uint8_t u8, uint16_t u16, uint32_t u32, uint64_t u64, intptr_t ni, uintptr_t nui) {
    int64_t acc = (int64_t)i8 + (int64_t)i16 + (int64_t)i32 + i64;
    acc += (int64_t)u8 + (int64_t)u16 + (int64_t)u32 + (int64_t)u64;
    acc += (int64_t)ni + (int64_t)nui;
    return acc;
}

YK_EXT_EXPORT double yk_ext_mixed_float(int32_t a, float b, double c, int32_t d, float e, double f, uint8_t flag, uint32_t ch) {
    double sum = (double)a + (double)b + c + (double)d + (double)e + f;
    if (flag != 0u) {
        sum += (double)ch;
    }
    return sum;
}

YK_EXT_EXPORT float yk_ext_ret_f32(float x, float y) {
    return x * 2.0f + y;
}

YK_EXT_EXPORT uint8_t yk_ext_ret_bool(int32_t x) {
    return (uint8_t)(x > 0 ? 1u : 0u);
}

YK_EXT_EXPORT uint32_t yk_ext_ret_char(uint32_t c, int32_t delta) {
    return (uint32_t)((int32_t)c + delta);
}

/* 1 / 3 / 4 / 8 / 12 / 16 字节与浮点 HFA 结构体按值传参与返回 */
YK_EXT_EXPORT YkExtS1 yk_ext_s1(YkExtS1 v, uint8_t add) {
    YkExtS1 out;
    out.a = (uint8_t)(v.a + add);
    return out;
}

YK_EXT_EXPORT YkExtS3 yk_ext_s3(YkExtS3 v, uint8_t add) {
    YkExtS3 out;
    out.a = (uint8_t)(v.a + add);
    out.b = (uint8_t)(v.b + add);
    out.c = (uint8_t)(v.c + add);
    return out;
}

YK_EXT_EXPORT YkExtS4 yk_ext_s4(YkExtS4 v, int16_t dx, int16_t dy) {
    YkExtS4 out;
    out.a = (int16_t)(v.a + dx);
    out.b = (int16_t)(v.b + dy);
    return out;
}

YK_EXT_EXPORT YkExtS8 yk_ext_s8(YkExtS8 v, int32_t k) {
    YkExtS8 out;
    out.a = v.a * k;
    out.b = v.b * k;
    return out;
}

YK_EXT_EXPORT YkExtS12 yk_ext_s12(YkExtS12 v, int32_t k) {
    YkExtS12 out;
    out.a = v.a + k;
    out.b = v.b + k * 2;
    out.c = v.c + k * 3;
    return out;
}

YK_EXT_EXPORT YkExtS16 yk_ext_s16(YkExtS16 v, int64_t dlo, int64_t dhi) {
    YkExtS16 out;
    out.lo = v.lo + dlo;
    out.hi = v.hi + dhi;
    return out;
}

YK_EXT_EXPORT YkExtVec3f yk_ext_vec3f(YkExtVec3f v, float s) {
    YkExtVec3f out;
    out.x = v.x * s;
    out.y = v.y * s;
    out.z = v.z * s;
    return out;
}

YK_EXT_EXPORT YkExtVec2d yk_ext_vec2d(YkExtVec2d v, double dx, double dy) {
    YkExtVec2d out;
    out.x = v.x + dx;
    out.y = v.y + dy;
    return out;
}

/* @Pointer 只读指针（含 NULL、大结构体、InlineArray） */
YK_EXT_EXPORT int64_t yk_ext_sum_big_opt(const YkExtBig24* p) {
    if (p == NULL) {
        return -999;
    }
    return p->a + p->b + p->c;
}

YK_EXT_EXPORT int32_t yk_ext_read_opt_i32(const int32_t* p) {
    if (p == NULL) {
        return -1;
    }
    return *p * 10;
}

YK_EXT_EXPORT int32_t yk_ext_sum_i32_arr(const int32_t* arr, int32_t count) {
    int32_t sum = 0;
    for (int32_t i = 0; i < count; ++i) {
        sum += arr[i];
    }
    return sum;
}

/* @MutablePointer 可写指针（标量、结构体、双参数交换、UTF-16 宽字符输出缓冲） */
YK_EXT_EXPORT void yk_ext_inc_i32(int32_t* p, int32_t delta) {
    if (p != NULL) {
        *p += delta;
    }
}

YK_EXT_EXPORT void yk_ext_swap_i32(int32_t* a, int32_t* b) {
    if (a != NULL && b != NULL) {
        int32_t t = *a;
        *a = *b;
        *b = t;
    }
}

YK_EXT_EXPORT void yk_ext_scale_big(YkExtBig24* p, int64_t k) {
    if (p != NULL) {
        p->a *= k;
        p->b *= k;
        p->c *= k;
    }
}

YK_EXT_EXPORT int32_t yk_ext_write_utf16(uint16_t* buf, int32_t cap) {
    static const uint16_t kMsg[] = {'H', 'i', ' ', 0x4E2Du, 0x6587u, 0};
    const int32_t len = 5;
    if (buf == NULL || cap <= len) {
        return -1;
    }
    memcpy(buf, kMsg, (size_t)(len + 1) * sizeof(uint16_t));
    return len;
}

/* @WideString / @CString 与 Win32 LastError 保护测试 */
YK_EXT_EXPORT int32_t yk_ext_wstr_checksum(const uint16_t* s, int32_t* out_len) {
    if (s == NULL) {
        if (out_len != NULL) {
            *out_len = -1;
        }
        return -1;
    }
    int32_t len = 0;
    uint32_t sum = 0u;
    while (s[len] != 0u) {
        sum += (uint32_t)s[len];
        ++len;
    }
    if (out_len != NULL) {
        *out_len = len;
    }
    return (int32_t)(sum & 0x7FFFFFFFu);
}

YK_EXT_EXPORT int32_t yk_ext_cstr_checksum(const char* s, int32_t* out_len) {
    if (s == NULL) {
        if (out_len != NULL) {
            *out_len = -1;
        }
        return -1;
    }
    int32_t len = 0;
    uint32_t sum = 0u;
    while (s[len] != '\0') {
        sum += (uint8_t)s[len];
        ++len;
    }
    if (out_len != NULL) {
        *out_len = len;
    }
    return (int32_t)(sum & 0x7FFFFFFFu);
}

YK_EXT_EXPORT int32_t yk_ext_wstr_set_last_error(const uint16_t* s, uint32_t err_code) {
    int32_t len = 0;
    if (s != NULL) {
        while (s[len] != 0u) {
            ++len;
        }
    }
    SetLastError((DWORD)err_code);
    return len;
}

/* 运行期真实地址观测辅助 */
YK_EXT_EXPORT uint64_t yk_ext_ptr_addr(const void* p) {
    return (uint64_t)(uintptr_t)p;
}

/* M4ex2 三期：Array / Slice / MutableSlice 零拷贝缓冲与高对齐结构体跨步测试 */
YK_EXT_EXPORT int32_t yk_ext_sum_i32_ptr_opt(const int32_t* arr, int32_t count) {
    if (arr == NULL) {
        return -777;
    }
    int32_t sum = 0;
    for (int32_t i = 0; i < count; ++i) {
        sum += arr[i];
    }
    return sum;
}

YK_EXT_EXPORT int32_t yk_ext_scale_i32_arr(int32_t* arr, int32_t count, int32_t factor) {
    if (arr == NULL) {
        return -1;
    }
    int32_t sum = 0;
    for (int32_t i = 0; i < count; ++i) {
        arr[i] *= factor;
        sum += arr[i];
    }
    return sum;
}

YK_EXT_EXPORT int32_t yk_ext_xor_bytes(uint8_t* buf, int32_t count, uint8_t key) {
    if (buf == NULL) {
        return -1;
    }
    int32_t sum = 0;
    for (int32_t i = 0; i < count; ++i) {
        buf[i] ^= key;
        sum += (int32_t)buf[i];
    }
    return sum;
}

YK_EXT_EXPORT int32_t yk_ext_bump_aligned64(uint8_t* buf, int32_t count, int32_t stride, int32_t delta) {
    if (buf == NULL || stride < 8) {
        return -1;
    }
    int32_t sum = 0;
    for (int32_t i = 0; i < count; ++i) {
        int32_t* fields = (int32_t*)(buf + (size_t)i * (size_t)stride);
        fields[0] += delta;
        fields[1] += delta * 2;
        sum += fields[0] + fields[1];
    }
    return sum;
}

/* M4ex3：结构体字段内嵌裸指针（双 NUL 宽多串、UTF-8、切片、64B 对齐纯值、可写输出缓冲）与边界指针解码测试 */
typedef struct YkExtFfiAlignedSub {
    int64_t id;
    int32_t flags;
    int32_t _pad;
} YkExtFfiAlignedSub;

typedef struct YkExtFfiPacket {
    const uint16_t* wide_multi;
    const char* utf8_label;
    const int32_t* scores;
    int32_t score_count;
    int32_t stride_hint;
    const uint8_t* aligned_sub;
    uint8_t* out_bytes;
    int32_t out_cap;
    int32_t reserved;
} YkExtFfiPacket;

YK_EXT_EXPORT int32_t yk_ext_process_ffi_packet(const YkExtFfiPacket* pkt) {
    if (pkt == NULL || pkt->wide_multi == NULL || pkt->utf8_label == NULL || pkt->scores == NULL || pkt->aligned_sub == NULL || pkt->out_bytes == NULL) {
        return -1;
    }
    if ((((uintptr_t)pkt->aligned_sub) & 63u) != 0u) {
        return -2;
    }
    YkExtFfiAlignedSub sub;
    memcpy(&sub, pkt->aligned_sub, sizeof(sub));

    /* 扫描双 NUL 结尾 UTF-16LE 多字符串 */
    int32_t w_items = 0;
    int32_t w_units = 0;
    size_t idx = 0u;
    for (;;) {
        if (pkt->wide_multi[idx] == 0u) {
            break;
        }
        ++w_items;
        while (pkt->wide_multi[idx] != 0u) {
            ++w_units;
            ++idx;
        }
        ++idx;
    }

    int32_t label_sum = 0;
    for (const uint8_t* p = (const uint8_t*)pkt->utf8_label; *p != 0u; ++p) {
        label_sum += (int32_t)(*p);
    }

    int32_t score_sum = 0;
    for (int32_t i = 0; i < pkt->score_count; ++i) {
        score_sum += pkt->scores[i];
    }

    for (int32_t i = 0; i < pkt->out_cap; ++i) {
        pkt->out_bytes[i] = (uint8_t)(0xA0 + i);
    }

    return (w_items * 1000) + (w_units * 10) + label_sum + score_sum + (int32_t)(sub.id % 10000) + sub.flags + pkt->stride_hint;
}

YK_EXT_EXPORT const uint16_t* yk_ext_get_edge_wide_ptr(int32_t mode) {
    static const uint16_t k_surrogate[] = {0x0041u, 0xD83Du, 0xDE00u, 0x0000u};
    static const uint16_t k_isolated[] = {0x0058u, 0xD800u, 0x0059u, 0xDC00u, 0x0000u, 0x005Au, 0x0000u};
    if (mode == 1) {
        return k_surrogate;
    }
    if (mode == 2) {
        return k_isolated;
    }
    return NULL;
}

YK_EXT_EXPORT const char* yk_ext_get_edge_cstr_ptr(int32_t mode) {
    static const char k_embedded_nul[] = {'H', 'i', '\0', 'B', 'i', 'n', '!', '\0'};
    static const char k_invalid_utf8[] = {'A', (char)0xFFu, 'B', '\0'};
    if (mode == 1) {
        return k_embedded_nul;
    }
    if (mode == 2) {
        return k_invalid_utf8;
    }
    return NULL;
}

YK_EXT_EXPORT const uint8_t* yk_ext_get_ro_bytes_ptr(int32_t* out_len) {
    static const uint8_t k_pattern[8] = {0x10u, 0x20u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u};
    if (out_len != NULL) {
        *out_len = 8;
    }
    return k_pattern;
}

YK_EXT_EXPORT void yk_ext_set_last_error_val(uint32_t err) {
    SetLastError(err);
}

YK_EXT_EXPORT uint32_t yk_ext_get_last_error_val(void) {
    return GetLastError();
}
