#include "core/space_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define YKRT_DEFAULT_ARENA_CAP (64u * 1024u)

static const YkTypeDesc g_yk_string_type_desc = {0x594B5F535452494EULL, "String", YK_TYPE_STRING, (uint32_t)sizeof(void*), (uint32_t)sizeof(void*), 0u, NULL};

static size_t align_up_size(size_t v, size_t align) {
    return (v + align - 1u) & ~(align - 1u);
}

void ykrt_gc_destroy_space(YkSpace* space) {
    if (space == NULL) {
        return;
    }
    YkGcArena* cur = space->gc_arenas;
    while (cur != NULL) {
        YkGcArena* next = cur->next;
        free(cur);
        cur = next;
    }
    space->gc_arenas = NULL;
    space->gc_objects = NULL;
    free(space->explicit_roots);
    space->explicit_roots = NULL;
    space->explicit_root_count = 0;
    space->explicit_root_cap = 0;
}

void* yk_alloc(YkSpace* space, const YkTypeDesc* type_desc, size_t size) {
    if (space == NULL) {
        yk_panic(NULL, "cannot allocate GC object without active space");
    }
    size_t min_size = sizeof(YkObjHeader);
    if (size < min_size) {
        size = min_size;
    }
    size_t aligned = align_up_size(size, 16u);

    YkGcArena* arena = space->gc_arenas;
    if (arena == NULL || arena->cap - arena->used < aligned) {
        size_t cap = (aligned > (YKRT_DEFAULT_ARENA_CAP / 2u)) ? aligned : YKRT_DEFAULT_ARENA_CAP;
        size_t alloc_bytes = offsetof(YkGcArena, data) + cap;
        YkGcArena* fresh = (YkGcArena*)malloc(alloc_bytes);
        if (fresh == NULL) {
            yk_panic(space, "out of memory allocating GC arena");
        }
        fresh->used = 0;
        fresh->cap = cap;
        /* 大对象独立挂接，避免浪费当前常规页剩余空间 */
        if (arena != NULL && aligned > (YKRT_DEFAULT_ARENA_CAP / 2u)) {
            fresh->next = arena->next;
            arena->next = fresh;
            arena = fresh;
        } else {
            fresh->next = space->gc_arenas;
            space->gc_arenas = fresh;
            arena = fresh;
        }
    }

    void* ptr = arena->data + arena->used;
    arena->used += aligned;
    memset(ptr, 0, aligned);

    YkObjHeader* hdr = (YkObjHeader*)ptr;
    hdr->type_id = (type_desc != NULL) ? type_desc->type_id : 0ULL;
    hdr->type_desc = type_desc;
    hdr->gc_next = space->gc_objects;
    hdr->gc_mark = 0u;
    space->gc_objects = hdr;
    return ptr;
}

void yk_root_add(YkSpace* space, void* obj) {
    if (space == NULL || obj == NULL) {
        return;
    }
    for (uint32_t i = 0; i < space->explicit_root_count; ++i) {
        if (space->explicit_roots[i].obj == obj) {
            ++space->explicit_roots[i].ref_count;
            return;
        }
    }
    if (space->explicit_root_count >= space->explicit_root_cap) {
        uint32_t new_cap = (space->explicit_root_cap == 0) ? 16u : (space->explicit_root_cap * 2u);
        YkExplicitRoot* grown = (YkExplicitRoot*)realloc(space->explicit_roots, sizeof(YkExplicitRoot) * new_cap);
        if (grown == NULL) {
            yk_panic(space, "out of memory growing explicit root table");
        }
        space->explicit_roots = grown;
        space->explicit_root_cap = new_cap;
    }
    space->explicit_roots[space->explicit_root_count].obj = obj;
    space->explicit_roots[space->explicit_root_count].ref_count = 1u;
    ++space->explicit_root_count;
}

void yk_root_remove(YkSpace* space, void* obj) {
    if (space == NULL || obj == NULL) {
        return;
    }
    for (uint32_t i = 0; i < space->explicit_root_count; ++i) {
        if (space->explicit_roots[i].obj == obj) {
            if (space->explicit_roots[i].ref_count > 1u) {
                --space->explicit_roots[i].ref_count;
            } else {
                space->explicit_roots[i] = space->explicit_roots[space->explicit_root_count - 1u];
                --space->explicit_root_count;
            }
            return;
        }
    }
}

static uint32_t utf8_step(const uint8_t* bytes, uint32_t len, uint32_t pos, int* out_valid) {
    uint8_t b0 = bytes[pos];
    if (b0 <= 0x7Fu) {
        *out_valid = 1;
        return 1u;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if (pos + 1u < len) {
            uint8_t b1 = bytes[pos + 1u];
            if (b1 >= 0x80u && b1 <= 0xBFu) {
                *out_valid = 1;
                return 2u;
            }
        }
        *out_valid = 0;
        return 1u;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        if (pos + 1u < len) {
            uint8_t b1 = bytes[pos + 1u];
            int b1_ok = (b0 == 0xE0u) ? (b1 >= 0xA0u && b1 <= 0xBFu) : ((b0 == 0xEDu) ? (b1 >= 0x80u && b1 <= 0x9Fu) : (b1 >= 0x80u && b1 <= 0xBFu));
            if (b1_ok) {
                if (pos + 2u < len) {
                    uint8_t b2 = bytes[pos + 2u];
                    if (b2 >= 0x80u && b2 <= 0xBFu) {
                        *out_valid = 1;
                        return 3u;
                    }
                }
                *out_valid = 0;
                return 2u;
            }
        }
        *out_valid = 0;
        return 1u;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (pos + 1u < len) {
            uint8_t b1 = bytes[pos + 1u];
            int b1_ok = (b0 == 0xF0u) ? (b1 >= 0x90u && b1 <= 0xBFu) : ((b0 == 0xF4u) ? (b1 >= 0x80u && b1 <= 0x8Fu) : (b1 >= 0x80u && b1 <= 0xBFu));
            if (b1_ok) {
                if (pos + 2u < len) {
                    uint8_t b2 = bytes[pos + 2u];
                    if (b2 >= 0x80u && b2 <= 0xBFu) {
                        if (pos + 3u < len) {
                            uint8_t b3 = bytes[pos + 3u];
                            if (b3 >= 0x80u && b3 <= 0xBFu) {
                                *out_valid = 1;
                                return 4u;
                            }
                        }
                        *out_valid = 0;
                        return 3u;
                    }
                }
                *out_valid = 0;
                return 2u;
            }
        }
        *out_valid = 0;
        return 1u;
    }
    *out_valid = 0;
    return 1u;
}

YkString* yk_string_new(YkSpace* space, const char* utf8, uint32_t byte_len) {
    if (space == NULL) {
        yk_panic(NULL, "cannot create String without active space");
    }
    if (utf8 == NULL || byte_len == 0) {
        YkString* empty = (YkString*)yk_alloc(space, &g_yk_string_type_desc, offsetof(YkString, data) + 1u);
        empty->byte_len = 0;
        empty->data[0] = '\0';
        return empty;
    }

    const uint8_t* src = (const uint8_t*)utf8;
    uint32_t out_len = 0;
    int all_valid = 1;
    uint32_t pos = 0;
    while (pos < byte_len) {
        int valid = 0;
        uint32_t step = utf8_step(src, byte_len, pos, &valid);
        if (valid) {
            out_len += step;
        } else {
            all_valid = 0;
            out_len += 3u; /* U+FFFD (EF BF BD) */
        }
        pos += step;
    }

    YkString* str = (YkString*)yk_alloc(space, &g_yk_string_type_desc, offsetof(YkString, data) + (size_t)out_len + 1u);
    str->byte_len = out_len;
    if (all_valid) {
        memcpy(str->data, src, byte_len);
    } else {
        uint32_t w = 0;
        pos = 0;
        while (pos < byte_len) {
            int valid = 0;
            uint32_t step = utf8_step(src, byte_len, pos, &valid);
            if (valid) {
                memcpy(str->data + w, src + pos, step);
                w += step;
            } else {
                str->data[w++] = (char)0xEFu;
                str->data[w++] = (char)0xBFu;
                str->data[w++] = (char)0xBDu;
            }
            pos += step;
        }
    }
    str->data[out_len] = '\0';
    return str;
}

YkString* yk_string_from_cstr(YkSpace* space, const char* cstr) {
    if (cstr == NULL) {
        return yk_string_new(space, "", 0u);
    }
    size_t len = strlen(cstr);
    return yk_string_new(space, cstr, (uint32_t)len);
}

const char* yk_string_data(const YkString* str) {
    return (str != NULL) ? str->data : "";
}

uint32_t yk_string_len(const YkString* str) {
    return (str != NULL) ? str->byte_len : 0u;
}

YkString* yk_string_concat(YkSpace* space, const YkString* a, const YkString* b) {
    uint32_t alen = (a != NULL) ? a->byte_len : 0u;
    uint32_t blen = (b != NULL) ? b->byte_len : 0u;
    uint32_t total = alen + blen;
    YkString* out = (YkString*)yk_alloc(space, &g_yk_string_type_desc, offsetof(YkString, data) + (size_t)total + 1u);
    out->byte_len = total;
    if (alen > 0) {
        memcpy(out->data, a->data, alen);
    }
    if (blen > 0) {
        memcpy(out->data + alen, b->data, blen);
    }
    out->data[total] = '\0';
    return out;
}

int32_t yk_string_equals(const YkString* a, const YkString* b) {
    if (a == b) {
        return 1;
    }
    if (a == NULL || b == NULL) {
        return 0;
    }
    if (a->byte_len != b->byte_len) {
        return 0;
    }
    if (a->byte_len == 0) {
        return 1;
    }
    return memcmp(a->data, b->data, a->byte_len) == 0 ? 1 : 0;
}

int32_t yk_string_hash(const YkString* str) {
    if (str == NULL) {
        return 0;
    }
    uint32_t h = 0;
    for (uint32_t i = 0; i < str->byte_len; ++i) {
        h = h * 31u + (uint32_t)(uint8_t)str->data[i];
    }
    return (int32_t)h;
}

int32_t yk_string_decode_next(const YkString* str, uint32_t* cursor, uint32_t* out_codepoint) {
    if (str == NULL || cursor == NULL || out_codepoint == NULL || *cursor >= str->byte_len) {
        return 0;
    }
    const uint8_t* p = (const uint8_t*)str->data + *cursor;
    uint32_t avail = str->byte_len - *cursor;
    uint8_t b0 = p[0];
    if (b0 <= 0x7Fu) {
        *out_codepoint = (uint32_t)b0;
        *cursor += 1u;
        return 1;
    }
    if (b0 <= 0xDFu && avail >= 2u) {
        *out_codepoint = (((uint32_t)(b0 & 0x1Fu)) << 6u) | (uint32_t)(p[1] & 0x3Fu);
        *cursor += 2u;
        return 1;
    }
    if (b0 <= 0xEFu && avail >= 3u) {
        *out_codepoint = (((uint32_t)(b0 & 0x0Fu)) << 12u) | (((uint32_t)(p[1] & 0x3Fu)) << 6u) | (uint32_t)(p[2] & 0x3Fu);
        *cursor += 3u;
        return 1;
    }
    if (avail >= 4u) {
        *out_codepoint = (((uint32_t)(b0 & 0x07u)) << 18u) | (((uint32_t)(p[1] & 0x3Fu)) << 12u) | (((uint32_t)(p[2] & 0x3Fu)) << 6u) | (uint32_t)(p[3] & 0x3Fu);
        *cursor += 4u;
        return 1;
    }
    *out_codepoint = 0xFFFDu;
    *cursor = str->byte_len;
    return 1;
}

static int is_ascii_ws(char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\v' || ch == '\f';
}

typedef struct YkStrLineSlice {
    uint32_t start;
    uint32_t len;
    int is_blank;
    uint32_t indent;
} YkStrLineSlice;

YkString* yk_string_trim_indent(YkSpace* space, const YkString* str) {
    if (str == NULL || str->byte_len == 0) {
        return yk_string_new(space, "", 0u);
    }

    const char* s = str->data;
    uint32_t n = str->byte_len;
    uint32_t line_cap = 16u;
    uint32_t line_count = 0;
    YkStrLineSlice* lines = (YkStrLineSlice*)malloc(sizeof(YkStrLineSlice) * line_cap);
    if (lines == NULL) {
        yk_panic(space, "out of memory trimming string indent");
    }

    uint32_t line_start = 0;
    for (uint32_t i = 0; i <= n; ++i) {
        if (i == n || s[i] == '\n') {
            uint32_t line_end = i;
            if (line_end > line_start && s[line_end - 1u] == '\r') {
                --line_end;
            }
            uint32_t llen = line_end - line_start;
            uint32_t indent = 0;
            while (indent < llen && is_ascii_ws(s[line_start + indent])) {
                ++indent;
            }
            if (line_count >= line_cap) {
                line_cap *= 2u;
                YkStrLineSlice* grown = (YkStrLineSlice*)realloc(lines, sizeof(YkStrLineSlice) * line_cap);
                if (grown == NULL) {
                    free(lines);
                    yk_panic(space, "out of memory trimming string indent");
                }
                lines = grown;
            }
            lines[line_count].start = line_start;
            lines[line_count].len = llen;
            lines[line_count].is_blank = (indent == llen) ? 1 : 0;
            lines[line_count].indent = indent;
            ++line_count;
            line_start = i + 1u;
        }
    }

    uint32_t first = 0;
    uint32_t last = line_count;
    if (first < last && lines[first].is_blank) {
        ++first;
    }
    if (first < last && lines[last - 1u].is_blank) {
        --last;
    }
    if (first >= last) {
        free(lines);
        return yk_string_new(space, "", 0u);
    }

    uint32_t min_indent = UINT32_MAX;
    for (uint32_t i = first; i < last; ++i) {
        if (!lines[i].is_blank && lines[i].indent < min_indent) {
            min_indent = lines[i].indent;
        }
    }
    if (min_indent == UINT32_MAX) {
        min_indent = 0;
    }

    uint32_t out_len = 0;
    for (uint32_t i = first; i < last; ++i) {
        if (i > first) {
            out_len += 1u;
        }
        if (lines[i].len > min_indent) {
            out_len += (lines[i].len - min_indent);
        }
    }

    YkString* out = (YkString*)yk_alloc(space, &g_yk_string_type_desc, offsetof(YkString, data) + (size_t)out_len + 1u);
    out->byte_len = out_len;
    uint32_t w = 0;
    for (uint32_t i = first; i < last; ++i) {
        if (i > first) {
            out->data[w++] = '\n';
        }
        if (lines[i].len > min_indent) {
            uint32_t copy_len = lines[i].len - min_indent;
            memcpy(out->data + w, s + lines[i].start + min_indent, copy_len);
            w += copy_len;
        }
    }
    out->data[out_len] = '\0';
    free(lines);
    return out;
}

static int is_valid_unicode_scalar(int64_t code) {
    if (code < 0 || code > 0x10FFFFLL) {
        return 0;
    }
    if (code >= 0xD800LL && code <= 0xDFFFLL) {
        return 0;
    }
    return 1;
}

uint32_t yk_char_from_i32(YkSpace* space, int32_t code) {
    if (!is_valid_unicode_scalar((int64_t)code)) {
        yk_panic(space, "Char code out of valid Unicode scalar range");
    }
    return (uint32_t)code;
}

uint32_t yk_char_add_i32(YkSpace* space, uint32_t ch, int32_t delta) {
    int64_t res = (int64_t)ch + (int64_t)delta;
    if (!is_valid_unicode_scalar(res)) {
        yk_panic(space, "Char arithmetic out of valid Unicode scalar range");
    }
    return (uint32_t)res;
}

uint32_t yk_char_sub_i32(YkSpace* space, uint32_t ch, int32_t delta) {
    int64_t res = (int64_t)ch - (int64_t)delta;
    if (!is_valid_unicode_scalar(res)) {
        yk_panic(space, "Char arithmetic out of valid Unicode scalar range");
    }
    return (uint32_t)res;
}

void yk_bounds_check(YkSpace* space, int32_t index, uint32_t size) {
    if (index < 0 || (uint32_t)index >= size) {
        yk_panic(space, "InlineArray index out of bounds");
    }
}

void yk_print_str(const YkString* str) {
    if (str != NULL && str->byte_len > 0) {
        fwrite(str->data, 1u, str->byte_len, stdout);
        fflush(stdout);
    }
}

void yk_println_str(const YkString* str) {
    if (str != NULL && str->byte_len > 0) {
        fwrite(str->data, 1u, str->byte_len, stdout);
    }
    fputc('\n', stdout);
    fflush(stdout);
}

_Noreturn void yk_panic_str(YkSpace* space, const YkString* message) {
    const char* msg = (message != NULL) ? message->data : "panic";
    yk_panic(space, msg);
}
