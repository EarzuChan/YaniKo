#include "core/coro.h"
#include "core/concrete.h"
#include "core/image_meta.h"
#include "core/space_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#ifndef ERROR_DYNAMIC_CODE_BLOCKED
#define ERROR_DYNAMIC_CODE_BLOCKED 1655L
#endif

#define YKRT_MAX_IMAGE_SIZE (512u * 1024u * 1024u)
#define YKRT_MAX_PE_SECTIONS 96u
#define YKRT_PAGE_SIZE 4096u

struct YkLoadedImage {
    uint32_t slot_id;
    uint32_t ref_count;
    int active;
    int is_file;
    HMODULE hmodule;
    uint8_t* mem_base;
    size_t mem_size;
    PRUNTIME_FUNCTION unwind_table;
    uint8_t sha256[32];
    size_t raw_size;
    const YkModuleDesc* desc;
};

static const uint8_t g_ykrt_runtime_token = 1u;

static SRWLOCK g_image_lock = SRWLOCK_INIT;
static YkLoadedImage** g_images = NULL;
static uint32_t g_image_cap = 0u;

/* ---- 纯 C SHA-256（用于字节装载路径的进程级映像去重，零外部依赖） ---- */

typedef struct YkSha256Ctx {
    uint32_t state[8];
    uint64_t bit_len;
    uint8_t buf[64];
    size_t buf_len;
} YkSha256Ctx;

static const uint32_t g_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(YkSha256Ctx* ctx, const uint8_t block[64]) {
    uint32_t w[64];
    for (uint32_t i = 0u; i < 16u; ++i) {
        w[i] = ((uint32_t)block[i * 4u] << 24u) | ((uint32_t)block[i * 4u + 1u] << 16u) | ((uint32_t)block[i * 4u + 2u] << 8u) | (uint32_t)block[i * 4u + 3u];
    }
    for (uint32_t i = 16u; i < 64u; ++i) {
        uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
        uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for (uint32_t i = 0u; i < 64u; ++i) {
        uint32_t s1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t tmp1 = h + s1 + ch + g_sha256_k[i] + w[i];
        uint32_t s0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t tmp2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + tmp1;
        d = c;
        c = b;
        b = a;
        a = tmp1 + tmp2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_compute(const uint8_t* data, size_t len, uint8_t out_hash[32]) {
    YkSha256Ctx ctx;
    ctx.state[0] = 0x6a09e667u;
    ctx.state[1] = 0xbb67ae85u;
    ctx.state[2] = 0x3c6ef372u;
    ctx.state[3] = 0xa54ff53au;
    ctx.state[4] = 0x510e527fu;
    ctx.state[5] = 0x9b05688cu;
    ctx.state[6] = 0x1f83d9abu;
    ctx.state[7] = 0x5be0cd19u;
    ctx.bit_len = (uint64_t)len * 8u;
    ctx.buf_len = 0u;

    size_t pos = 0u;
    while (pos + 64u <= len) {
        sha256_transform(&ctx, data + pos);
        pos += 64u;
    }
    size_t rem = len - pos;
    if (rem > 0u) {
        memcpy(ctx.buf, data + pos, rem);
    }
    ctx.buf[rem++] = 0x80u;
    if (rem > 56u) {
        memset(ctx.buf + rem, 0, 64u - rem);
        sha256_transform(&ctx, ctx.buf);
        rem = 0u;
    }
    memset(ctx.buf + rem, 0, 56u - rem);
    for (int i = 0; i < 8; ++i) {
        ctx.buf[56 + i] = (uint8_t)(ctx.bit_len >> (unsigned)((7 - i) * 8));
    }
    sha256_transform(&ctx, ctx.buf);

    for (uint32_t i = 0u; i < 8u; ++i) {
        out_hash[i * 4u] = (uint8_t)(ctx.state[i] >> 24u);
        out_hash[i * 4u + 1u] = (uint8_t)(ctx.state[i] >> 16u);
        out_hash[i * 4u + 2u] = (uint8_t)(ctx.state[i] >> 8u);
        out_hash[i * 4u + 3u] = (uint8_t)ctx.state[i];
    }
}

/* ---- 运行时函数表填充 ---- */

static void* rt_memcpy_shim(void* dst, const void* src, size_t n) {
    return memcpy(dst, src, n);
}

static void* rt_memset_shim(void* dst, int ch, size_t n) {
    return memset(dst, ch, n);
}

static double rt_fmod_shim(double x, double y) {
    return fmod(x, y);
}

static float rt_fmodf_shim(float x, float y) {
    return fmodf(x, y);
}

static void fill_runtime_api(YkRuntimeApi* api) {
    memset(api, 0, sizeof(*api));
    api->abi_version = YK_RUNTIME_ABI_VERSION;
    api->table_size = (uint32_t)sizeof(*api);
    api->coro_checkpoint = ykrt_coro_aot_checkpoint;
    api->runtime_token = &g_ykrt_runtime_token;

    api->rt_memcpy = rt_memcpy_shim;
    api->rt_memset = rt_memset_shim;
    api->rt_fmod = rt_fmod_shim;
    api->rt_fmodf = rt_fmodf_shim;

    api->string_new = yk_string_new;
    api->string_from_cstr = yk_string_from_cstr;
    api->string_data = yk_string_data;
    api->string_len = yk_string_len;
    api->panic = yk_panic;

    api->aot_alloc = yk_aot_alloc;
    api->aot_alloc_context = yk_aot_alloc_context;
    api->type_context = yk_type_context;
    api->compose_context = yk_compose_context;
    api->owner_context = yk_owner_context;
    api->project_context = yk_project_context;
    api->bind_context = yk_bind_context;
    api->nullable_context = yk_nullable_context;
    api->aot_raw_array_new = yk_aot_raw_array_new;
    api->raw_array_len = yk_raw_array_len;
    api->raw_array_data = yk_raw_array_data;
    api->raw_array_copy = yk_raw_array_copy;
    api->raw_array_clear = yk_raw_array_clear;
    api->native_wrapper_new = yk_native_wrapper_new;
    api->native_wrapper_ptr = yk_native_wrapper_ptr;
    api->string_concat = yk_string_concat;
    api->string_equals = yk_string_equals;
    api->string_hash = yk_string_hash;
    api->string_decode_next = yk_string_decode_next;
    api->string_trim_indent = yk_string_trim_indent;

    api->fmt_i32 = yk_fmt_i32;
    api->fmt_i64 = yk_fmt_i64;
    api->fmt_u32 = yk_fmt_u32;
    api->fmt_u64 = yk_fmt_u64;
    api->fmt_f32 = yk_fmt_f32;
    api->fmt_f64 = yk_fmt_f64;
    api->fmt_bool = yk_fmt_bool;
    api->fmt_char = yk_fmt_char;
    api->fmt_unit = yk_fmt_unit;

    api->f64_to_i8 = yk_f64_to_i8;
    api->f64_to_i16 = yk_f64_to_i16;
    api->f64_to_i32 = yk_f64_to_i32;
    api->f64_to_i64 = yk_f64_to_i64;
    api->f64_to_u8 = yk_f64_to_u8;
    api->f64_to_u16 = yk_f64_to_u16;
    api->f64_to_u32 = yk_f64_to_u32;
    api->f64_to_u64 = yk_f64_to_u64;

    api->hash_f32 = yk_hash_f32;
    api->hash_f64 = yk_hash_f64;

    api->char_from_i32 = yk_char_from_i32;
    api->char_add_i32 = yk_char_add_i32;
    api->char_sub_i32 = yk_char_sub_i32;
    api->bounds_check = yk_bounds_check;

    api->aot_closure_new = yk_aot_closure_new;
    api->closure_invoke = yk_closure_invoke;
    api->object_identity_hash = yk_object_identity_hash;
    api->default_to_string = yk_default_to_string;
    api->is_instance = yk_is_instance;
    api->check_cast = yk_check_cast;
    api->check_cast_nullable = yk_check_cast_nullable;
    api->is_instance_witness = yk_is_instance_witness;
    api->check_cast_witness = yk_check_cast_witness;
    api->try_cast_witness = yk_try_cast_witness;
    api->itable_lookup = yk_itable_lookup;
    api->vcall = yk_vcall;
    api->any_to_string = yk_any_to_string;
    api->any_hash_code = yk_any_hash_code;
    api->any_equals = yk_any_equals;

    api->panic_null_assertion = yk_panic_null_assertion;
    api->panic_cast = yk_panic_cast;
    api->panic_lateinit = yk_panic_lateinit;
    api->panic_str = yk_panic_str;

    api->space_module_globals = yk_space_module_globals;
    api->space_singleton_get = yk_space_singleton_get;
    api->space_call_native = yk_space_call_native;
    api->space_external_get = yk_space_external_get;
    api->space_import_get = yk_space_import_get;
    api->space_call_import_vm = yk_space_call_import_vm;
    api->external_enter = yk_external_enter;
    api->external_leave = yk_external_leave;
    api->external_wstr_begin = yk_external_wstr_begin;
    api->external_wstr_end = yk_external_wstr_end;
    api->call_native = yk_call_native;
    api->frame_push = yk_frame_push;
    api->frame_pop = yk_frame_pop;
    api->check_stack_margin = yk_check_stack_margin;
    api->space_global_begin_init = yk_space_global_begin_init;
    api->space_global_finish_init = yk_space_global_finish_init;
    api->space_global_check_ready = yk_space_global_check_ready;
    api->callback_alloc = yk_callback_alloc;
    api->ctor_enter = yk_ctor_enter;
    api->ctor_leave = yk_ctor_leave;
    api->obj_guard_failed = yk_obj_guard_failed;
}

/* ---- 进程级槽位管理（解除 256 上限，随引用归零回收槽位） ---- */

static int allocate_image_slot_locked(uint32_t* out_slot) {
    for (uint32_t i = 0u; i < g_image_cap; ++i) {
        if (g_images[i] == NULL) {
            *out_slot = i;
            return 1;
        }
    }
    uint32_t new_cap = (g_image_cap == 0u) ? 16u : (g_image_cap * 2u);
    YkLoadedImage** grown = (YkLoadedImage**)realloc(g_images, sizeof(YkLoadedImage*) * new_cap);
    if (grown == NULL) {
        return 0;
    }
    memset(grown + g_image_cap, 0, sizeof(YkLoadedImage*) * (new_cap - g_image_cap));
    uint32_t slot = g_image_cap;
    g_images = grown;
    g_image_cap = new_cap;
    *out_slot = slot;
    return 1;
}

static uint16_t expected_pe_machine(void) {
#if defined(_M_AMD64) || defined(__x86_64__)
    return IMAGE_FILE_MACHINE_AMD64;
#elif defined(_M_ARM64) || defined(__aarch64__)
    return IMAGE_FILE_MACHINE_ARM64;
#else
    return 0u;
#endif
}

typedef struct YkPeParsed {
    const IMAGE_NT_HEADERS64* nt;
    const IMAGE_SECTION_HEADER* sections;
    uint16_t section_count;
    uint32_t size_of_image;
    uint32_t size_of_headers;
    uint64_t preferred_base;
    IMAGE_DATA_DIRECTORY export_dir;
    IMAGE_DATA_DIRECTORY reloc_dir;
    IMAGE_DATA_DIRECTORY exception_dir;
} YkPeParsed;

static int data_dir_nonempty(const IMAGE_OPTIONAL_HEADER64* opt, uint32_t idx) {
    if (idx >= opt->NumberOfRvaAndSizes || idx >= IMAGE_NUMBEROF_DIRECTORY_ENTRIES) {
        return 0;
    }
    return opt->DataDirectory[idx].VirtualAddress != 0u || opt->DataDirectory[idx].Size != 0u;
}

static int rva_in_exec_section(const YkPeParsed* pe, uint32_t rva) {
    for (uint16_t i = 0u; i < pe->section_count; ++i) {
        const IMAGE_SECTION_HEADER* s = &pe->sections[i];
        uint32_t span = (s->Misc.VirtualSize > s->SizeOfRawData) ? s->Misc.VirtualSize : s->SizeOfRawData;
        if (rva >= s->VirtualAddress && rva < s->VirtualAddress + span) {
            return (s->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0u;
        }
    }
    return 0;
}

static int rva_to_file_offset(const YkPeParsed* pe, uint32_t rva, uint32_t need_bytes, size_t file_size, size_t* out_off) {
    for (uint16_t i = 0u; i < pe->section_count; ++i) {
        const IMAGE_SECTION_HEADER* s = &pe->sections[i];
        if (rva >= s->VirtualAddress && rva < s->VirtualAddress + s->SizeOfRawData) {
            uint32_t delta = rva - s->VirtualAddress;
            if (need_bytes > s->SizeOfRawData - delta) {
                return 0;
            }
            size_t foff = (size_t)s->PointerToRawData + (size_t)delta;
            if (foff > file_size || need_bytes > file_size - foff) {
                return 0;
            }
            *out_off = foff;
            return 1;
        }
    }
    return 0;
}

static int parse_and_validate_pe_headers(YkSpace* space, const uint8_t* raw, size_t raw_size, size_t total_file_size, int require_full_sections, YkPeParsed* out_pe) {
    if (raw == NULL || raw_size < sizeof(IMAGE_DOS_HEADER) || total_file_size < sizeof(IMAGE_DOS_HEADER)) {
        ykrt_space_set_error(space, "invalid module image: file too small for PE header");
        return 0;
    }
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)raw;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        ykrt_space_set_error(space, "invalid module image: bad MZ signature");
        return 0;
    }
    if (dos->e_lfanew < (LONG)sizeof(IMAGE_DOS_HEADER) || (size_t)dos->e_lfanew > raw_size || raw_size - (size_t)dos->e_lfanew < sizeof(IMAGE_NT_HEADERS64)) {
        ykrt_space_set_error(space, "invalid module image: bad PE header offset");
        return 0;
    }

    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(raw + (size_t)dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        ykrt_space_set_error(space, "invalid module image: bad PE signature");
        return 0;
    }
    if (nt->FileHeader.Machine != expected_pe_machine()) {
        ykrt_space_format_error(space, "invalid module image: architecture mismatch (machine 0x%04x)", (unsigned)nt->FileHeader.Machine);
        return 0;
    }
    if ((nt->FileHeader.Characteristics & IMAGE_FILE_DLL) == 0u) {
        ykrt_space_set_error(space, "invalid module image: PE file is not a DLL image");
        return 0;
    }
    if (nt->FileHeader.SizeOfOptionalHeader < offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory)) {
        ykrt_space_set_error(space, "invalid module image: optional header too small");
        return 0;
    }
    const IMAGE_OPTIONAL_HEADER64* opt = &nt->OptionalHeader;
    if (opt->Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        ykrt_space_set_error(space, "invalid module image: not a PE32+ image");
        return 0;
    }
    if (opt->AddressOfEntryPoint != 0u) {
        ykrt_space_set_error(space, "invalid module image: non-zero AddressOfEntryPoint is forbidden");
        return 0;
    }
    if (opt->SectionAlignment < YKRT_PAGE_SIZE || (opt->SectionAlignment & (opt->SectionAlignment - 1u)) != 0u) {
        ykrt_space_set_error(space, "invalid module image: unsupported SectionAlignment");
        return 0;
    }
    if (opt->SizeOfImage == 0u || opt->SizeOfImage > YKRT_MAX_IMAGE_SIZE || opt->SizeOfHeaders < sizeof(IMAGE_DOS_HEADER) || opt->SizeOfHeaders > opt->SizeOfImage || opt->SizeOfHeaders > total_file_size) {
        ykrt_space_set_error(space, "invalid module image: invalid SizeOfImage or SizeOfHeaders");
        return 0;
    }
    if (opt->NumberOfRvaAndSizes > IMAGE_NUMBEROF_DIRECTORY_ENTRIES) {
        ykrt_space_set_error(space, "invalid module image: invalid NumberOfRvaAndSizes");
        return 0;
    }

    if (data_dir_nonempty(opt, IMAGE_DIRECTORY_ENTRY_IMPORT) || data_dir_nonempty(opt, IMAGE_DIRECTORY_ENTRY_BOUND_IMPORT) || data_dir_nonempty(opt, IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT)) {
        ykrt_space_set_error(space, "invalid module image: PE imports are forbidden in .ykn");
        return 0;
    }
    if (data_dir_nonempty(opt, IMAGE_DIRECTORY_ENTRY_TLS)) {
        ykrt_space_set_error(space, "invalid module image: TLS directory is forbidden in .ykn");
        return 0;
    }
    if (data_dir_nonempty(opt, IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG)) {
        ykrt_space_set_error(space, "invalid module image: LoadConfig directory is forbidden in .ykn");
        return 0;
    }
    if (data_dir_nonempty(opt, IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR)) {
        ykrt_space_set_error(space, "invalid module image: CLR header is forbidden in .ykn");
        return 0;
    }
    if (!data_dir_nonempty(opt, IMAGE_DIRECTORY_ENTRY_EXPORT) || opt->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size < sizeof(IMAGE_EXPORT_DIRECTORY)) {
        ykrt_space_set_error(space, "invalid module image: missing export directory");
        return 0;
    }

    uint16_t nsec = nt->FileHeader.NumberOfSections;
    if (nsec == 0u || nsec > YKRT_MAX_PE_SECTIONS) {
        ykrt_space_set_error(space, "invalid module image: invalid section count");
        return 0;
    }

    size_t sec_table_off = (size_t)dos->e_lfanew + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + (size_t)nt->FileHeader.SizeOfOptionalHeader;
    size_t sec_table_bytes = (size_t)nsec * sizeof(IMAGE_SECTION_HEADER);
    if (sec_table_off > raw_size || sec_table_bytes > raw_size - sec_table_off || sec_table_off + sec_table_bytes > opt->SizeOfHeaders) {
        ykrt_space_set_error(space, "invalid module image: truncated section table");
        return 0;
    }

    const IMAGE_SECTION_HEADER* secs = (const IMAGE_SECTION_HEADER*)(raw + sec_table_off);
    uint32_t prev_sec_end = opt->SizeOfHeaders;
    for (uint16_t i = 0u; i < nsec; ++i) {
        const IMAGE_SECTION_HEADER* s = &secs[i];
        if ((s->Characteristics & IMAGE_SCN_MEM_WRITE) != 0u && (s->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0u) {
            ykrt_space_set_error(space, "invalid module image: writable+executable section is forbidden");
            return 0;
        }
        if (s->VirtualAddress < prev_sec_end || (s->VirtualAddress % opt->SectionAlignment) != 0u) {
            ykrt_space_set_error(space, "invalid module image: misaligned or overlapping section RVA");
            return 0;
        }
        uint32_t span = (s->Misc.VirtualSize > s->SizeOfRawData) ? s->Misc.VirtualSize : s->SizeOfRawData;
        if (span > opt->SizeOfImage || s->VirtualAddress > opt->SizeOfImage - span) {
            ykrt_space_set_error(space, "invalid module image: section exceeds SizeOfImage");
            return 0;
        }
        uint32_t sec_end = s->VirtualAddress + span;
        uint32_t align_mask = opt->SectionAlignment - 1u;
        prev_sec_end = (sec_end <= opt->SizeOfImage - align_mask) ? ((sec_end + align_mask) & ~align_mask) : opt->SizeOfImage;
        if (s->SizeOfRawData > 0u) {
            size_t bound = require_full_sections ? raw_size : total_file_size;
            if ((size_t)s->PointerToRawData > bound || (size_t)s->SizeOfRawData > bound - (size_t)s->PointerToRawData) {
                ykrt_space_set_error(space, "invalid module image: section raw data exceeds file size");
                return 0;
            }
        }
    }

    memset(out_pe, 0, sizeof(*out_pe));
    out_pe->nt = nt;
    out_pe->sections = secs;
    out_pe->section_count = nsec;
    out_pe->size_of_image = opt->SizeOfImage;
    out_pe->size_of_headers = opt->SizeOfHeaders;
    out_pe->preferred_base = opt->ImageBase;
    out_pe->export_dir = opt->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (IMAGE_DIRECTORY_ENTRY_BASERELOC < opt->NumberOfRvaAndSizes) {
        out_pe->reloc_dir = opt->DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    }
    if (IMAGE_DIRECTORY_ENTRY_EXCEPTION < opt->NumberOfRvaAndSizes) {
        out_pe->exception_dir = opt->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    }
    return 1;
}

static int find_export_rva_in_mapped(YkSpace* space, const uint8_t* base, const YkPeParsed* pe, const char* target_name, uint32_t* out_rva) {
    uint32_t exp_rva = pe->export_dir.VirtualAddress;
    uint32_t exp_sz = pe->export_dir.Size;
    if (exp_rva >= pe->size_of_image || exp_sz > pe->size_of_image - exp_rva || exp_sz < sizeof(IMAGE_EXPORT_DIRECTORY)) {
        ykrt_space_set_error(space, "invalid module image: export directory out of bounds");
        return 0;
    }
    const IMAGE_EXPORT_DIRECTORY* exp = (const IMAGE_EXPORT_DIRECTORY*)(base + exp_rva);
    if (exp->NumberOfNames != 1u || exp->NumberOfFunctions != 1u) {
        ykrt_space_set_error(space, "invalid module image: .ykn must export solely 'yk_get_module_desc'");
        return 0;
    }
    if (exp->AddressOfNames >= pe->size_of_image || (uint64_t)exp->NumberOfNames * 4u > pe->size_of_image - exp->AddressOfNames || exp->AddressOfNameOrdinals >= pe->size_of_image ||
        (uint64_t)exp->NumberOfNames * 2u > pe->size_of_image - exp->AddressOfNameOrdinals || exp->AddressOfFunctions >= pe->size_of_image || (uint64_t)exp->NumberOfFunctions * 4u > pe->size_of_image - exp->AddressOfFunctions) {
        ykrt_space_set_error(space, "invalid module image: export sub-tables out of bounds");
        return 0;
    }

    const uint32_t* name_rvas = (const uint32_t*)(base + exp->AddressOfNames);
    const uint16_t* ordinals = (const uint16_t*)(base + exp->AddressOfNameOrdinals);
    const uint32_t* func_rvas = (const uint32_t*)(base + exp->AddressOfFunctions);
    size_t target_len = strlen(target_name);

    for (uint32_t i = 0u; i < exp->NumberOfNames; ++i) {
        uint32_t nrva = name_rvas[i];
        if (nrva >= pe->size_of_image) {
            continue;
        }
        size_t max_len = pe->size_of_image - nrva;
        if (max_len <= target_len) {
            continue;
        }
        const char* name_ptr = (const char*)(base + nrva);
        if (memcmp(name_ptr, target_name, target_len) == 0 && name_ptr[target_len] == '\0') {
            uint16_t ord = ordinals[i];
            if (ord >= exp->NumberOfFunctions) {
                ykrt_space_set_error(space, "invalid module image: export ordinal out of bounds");
                return 0;
            }
            uint32_t fn_rva = func_rvas[ord];
            if (fn_rva >= exp_rva && fn_rva < exp_rva + exp_sz) {
                ykrt_space_set_error(space, "invalid module image: forwarded export is forbidden");
                return 0;
            }
            if (fn_rva >= pe->size_of_image || !rva_in_exec_section(pe, fn_rva)) {
                ykrt_space_set_error(space, "invalid module image: export target is not in an executable section");
                return 0;
            }
            *out_rva = fn_rva;
            return 1;
        }
    }

    ykrt_space_format_error(space, "invalid module image: missing required export '%s'", target_name);
    return 0;
}

static int verify_export_in_raw_file(YkSpace* space, HANDLE hfile, size_t file_size, const YkPeParsed* pe, const char* target_name) {
    uint32_t exp_rva = pe->export_dir.VirtualAddress;
    uint32_t exp_sz = pe->export_dir.Size;
    size_t exp_foff = 0u;
    if (!rva_to_file_offset(pe, exp_rva, sizeof(IMAGE_EXPORT_DIRECTORY), file_size, &exp_foff)) {
        ykrt_space_set_error(space, "invalid module image: export directory not mapped in file");
        return 0;
    }

    /* 仅读取导出目录所在节区，避免在 LoadLibraryW 前把大文件整份读入 */
    const IMAGE_SECTION_HEADER* exp_sec = NULL;
    for (uint16_t i = 0u; i < pe->section_count; ++i) {
        const IMAGE_SECTION_HEADER* s = &pe->sections[i];
        if (exp_rva >= s->VirtualAddress && exp_rva < s->VirtualAddress + s->SizeOfRawData) {
            exp_sec = s;
            break;
        }
    }
    if (exp_sec == NULL || exp_sec->SizeOfRawData == 0u || exp_sec->SizeOfRawData > (64u * 1024u * 1024u)) {
        ykrt_space_set_error(space, "invalid module image: invalid export section");
        return 0;
    }

    uint8_t* sec_buf = (uint8_t*)malloc(exp_sec->SizeOfRawData);
    if (sec_buf == NULL) {
        ykrt_space_set_error(space, "out of memory validating module export table");
        return 0;
    }

    LARGE_INTEGER seek_pos;
    seek_pos.QuadPart = (LONGLONG)exp_sec->PointerToRawData;
    DWORD nread = 0u;
    if (!SetFilePointerEx(hfile, seek_pos, NULL, FILE_BEGIN) || !ReadFile(hfile, sec_buf, exp_sec->SizeOfRawData, &nread, NULL) || nread != exp_sec->SizeOfRawData) {
        free(sec_buf);
        ykrt_space_set_error(space, "invalid module image: failed reading export section");
        return 0;
    }

    uint32_t sec_base_rva = exp_sec->VirtualAddress;
    uint32_t sec_len = exp_sec->SizeOfRawData;
    uint32_t rel_exp = exp_rva - sec_base_rva;
    if (rel_exp + sizeof(IMAGE_EXPORT_DIRECTORY) > sec_len) {
        free(sec_buf);
        ykrt_space_set_error(space, "invalid module image: export directory truncated");
        return 0;
    }

    const IMAGE_EXPORT_DIRECTORY* exp = (const IMAGE_EXPORT_DIRECTORY*)(sec_buf + rel_exp);
    if (exp->NumberOfNames != 1u || exp->NumberOfFunctions != 1u || exp->AddressOfNames < sec_base_rva || exp->AddressOfNameOrdinals < sec_base_rva || exp->AddressOfFunctions < sec_base_rva) {
        free(sec_buf);
        ykrt_space_set_error(space, "invalid module image: .ykn must export solely 'yk_get_module_desc'");
        return 0;
    }
    uint32_t names_off = exp->AddressOfNames - sec_base_rva;
    uint32_t ords_off = exp->AddressOfNameOrdinals - sec_base_rva;
    uint32_t funcs_off = exp->AddressOfFunctions - sec_base_rva;
    if (names_off > sec_len || (uint64_t)exp->NumberOfNames * 4u > sec_len - names_off || ords_off > sec_len || (uint64_t)exp->NumberOfNames * 2u > sec_len - ords_off || funcs_off > sec_len ||
        (uint64_t)exp->NumberOfFunctions * 4u > sec_len - funcs_off) {
        free(sec_buf);
        ykrt_space_set_error(space, "invalid module image: export sub-tables exceed section");
        return 0;
    }

    const uint32_t* name_rvas = (const uint32_t*)(sec_buf + names_off);
    const uint16_t* ordinals = (const uint16_t*)(sec_buf + ords_off);
    const uint32_t* func_rvas = (const uint32_t*)(sec_buf + funcs_off);
    size_t target_len = strlen(target_name);
    int found = 0;

    for (uint32_t i = 0u; i < exp->NumberOfNames; ++i) {
        uint32_t nrva = name_rvas[i];
        if (nrva < sec_base_rva || nrva >= sec_base_rva + sec_len) {
            continue;
        }
        uint32_t noff = nrva - sec_base_rva;
        if (sec_len - noff <= target_len) {
            continue;
        }
        const char* name_ptr = (const char*)(sec_buf + noff);
        if (memcmp(name_ptr, target_name, target_len) == 0 && name_ptr[target_len] == '\0') {
            uint16_t ord = ordinals[i];
            if (ord >= exp->NumberOfFunctions) {
                break;
            }
            uint32_t fn_rva = func_rvas[ord];
            if (fn_rva >= exp_rva && fn_rva < exp_rva + exp_sz) {
                break;
            }
            if (fn_rva < pe->size_of_image && rva_in_exec_section(pe, fn_rva)) {
                found = 1;
            }
            break;
        }
    }

    free(sec_buf);
    if (!found) {
        ykrt_space_format_error(space, "invalid module image: missing required export '%s'", target_name);
        return 0;
    }
    return 1;
}

static int apply_pe_relocations(YkSpace* space, uint8_t* base, const YkPeParsed* pe) {
    int64_t delta = (int64_t)((uintptr_t)base - (uintptr_t)pe->preferred_base);
    if (delta == 0) {
        return 1;
    }
    if ((pe->nt->FileHeader.Characteristics & IMAGE_FILE_RELOCS_STRIPPED) != 0u) {
        ykrt_space_set_error(space, "invalid module image: base relocations stripped");
        return 0;
    }
    uint32_t reloc_rva = pe->reloc_dir.VirtualAddress;
    uint32_t reloc_sz = pe->reloc_dir.Size;
    if (reloc_rva == 0u || reloc_sz == 0u) {
        return 1;
    }
    if (reloc_rva >= pe->size_of_image || reloc_sz > pe->size_of_image - reloc_rva) {
        ykrt_space_set_error(space, "invalid module image: relocation directory out of bounds");
        return 0;
    }

    uint32_t pos = 0u;
    while (pos < reloc_sz) {
        if (reloc_sz - pos < sizeof(IMAGE_BASE_RELOCATION)) {
            ykrt_space_set_error(space, "invalid module image: truncated relocation block");
            return 0;
        }
        IMAGE_BASE_RELOCATION blk;
        memcpy(&blk, base + reloc_rva + pos, sizeof(blk));
        if (blk.SizeOfBlock < sizeof(IMAGE_BASE_RELOCATION) || blk.SizeOfBlock > reloc_sz - pos || ((blk.SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) % 2u) != 0u) {
            ykrt_space_set_error(space, "invalid module image: invalid relocation block size");
            return 0;
        }
        uint32_t entry_count = (blk.SizeOfBlock - (uint32_t)sizeof(IMAGE_BASE_RELOCATION)) / 2u;
        const uint8_t* entries_ptr = base + reloc_rva + pos + sizeof(IMAGE_BASE_RELOCATION);
        for (uint32_t i = 0u; i < entry_count; ++i) {
            uint16_t raw_entry = 0u;
            memcpy(&raw_entry, entries_ptr + i * 2u, sizeof(uint16_t));
            uint16_t rtype = (uint16_t)(raw_entry >> 12u);
            uint16_t roff = (uint16_t)(raw_entry & 0x0FFFu);
            if (rtype == IMAGE_REL_BASED_ABSOLUTE) {
                continue;
            }
            if (rtype == IMAGE_REL_BASED_DIR64) {
                if (blk.VirtualAddress < pe->size_of_headers || blk.VirtualAddress >= pe->size_of_image || roff > pe->size_of_image - blk.VirtualAddress || pe->size_of_image - blk.VirtualAddress - roff < 8u) {
                    ykrt_space_set_error(space, "invalid module image: DIR64 relocation out of bounds");
                    return 0;
                }
                uint8_t* target = base + blk.VirtualAddress + roff;
                uint64_t val = 0u;
                memcpy(&val, target, sizeof(uint64_t));
                val = (uint64_t)((int64_t)val + delta);
                memcpy(target, &val, sizeof(uint64_t));
                continue;
            }
            ykrt_space_format_error(space, "invalid module image: unsupported relocation type %u", (unsigned)rtype);
            return 0;
        }
        pos += blk.SizeOfBlock;
    }
    return 1;
}

static int probe_mismatched_abi_in_mapped_image(const uint8_t* mapped_base, uint32_t* out_abi) {
    if (mapped_base == NULL || out_abi == NULL) {
        return 0;
    }
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)mapped_base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < (LONG)sizeof(IMAGE_DOS_HEADER)) {
        return 0;
    }
    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(mapped_base + (size_t)dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return 0;
    }
    uint32_t size_of_image = nt->OptionalHeader.SizeOfImage;
    uint16_t nsec = nt->FileHeader.NumberOfSections;
    const IMAGE_SECTION_HEADER* secs = IMAGE_FIRST_SECTION(nt);
    uintptr_t lo = (uintptr_t)mapped_base;
    uintptr_t hi = lo + (uintptr_t)size_of_image;

    for (uint16_t i = 0u; i < nsec; ++i) {
        const IMAGE_SECTION_HEADER* s = &secs[i];
        if ((s->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0u || (s->Characteristics & IMAGE_SCN_MEM_READ) == 0u || (s->Characteristics & IMAGE_SCN_MEM_DISCARDABLE) != 0u) {
            continue;
        }
        uint32_t span = (s->Misc.VirtualSize > 0u && s->Misc.VirtualSize < s->SizeOfRawData) ? s->Misc.VirtualSize : s->SizeOfRawData;
        if (s->VirtualAddress >= size_of_image || span < 16u) {
            continue;
        }
        if (span > size_of_image - s->VirtualAddress) {
            span = size_of_image - s->VirtualAddress;
        }
        const uint8_t* sec_ptr = mapped_base + s->VirtualAddress;
        for (uint32_t off = 0u; off <= span - 16u; off += 4u) {
            uint32_t magic = 0u;
            uint32_t abi = 0u;
            uintptr_t name_addr = 0u;
            memcpy(&magic, sec_ptr + off, sizeof(uint32_t));
            if (magic != YK_MODULE_MAGIC) {
                continue;
            }
            memcpy(&abi, sec_ptr + off + 4u, sizeof(uint32_t));
            if (abi == YK_RUNTIME_ABI_VERSION || abi < 1u || abi > 10000u) {
                continue;
            }
            memcpy(&name_addr, sec_ptr + off + 8u, sizeof(uintptr_t));
            if (name_addr < lo || name_addr >= hi) {
                continue;
            }
            uint8_t ch = *((const uint8_t*)name_addr);
            if (!((ch >= (uint8_t)'a' && ch <= (uint8_t)'z') || (ch >= (uint8_t)'A' && ch <= (uint8_t)'Z') || ch == (uint8_t)'_')) {
                continue;
            }
            *out_abi = abi;
            return 1;
        }
    }
    return 0;
}

/* 握手前核对映像元数据节：缺失时按旧版映像探测并报告其 ABI，ABI 不符直接拒绝，不执行映像内任何代码 */
static int check_mapped_image_meta(YkSpace* space, const uint8_t* mapped_base, YkrtImageMetaView* out_meta) {
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)mapped_base;
    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(mapped_base + (size_t)dos->e_lfanew);
    YkrtImageMetaStatus ms = ykrt_read_image_meta_ex(mapped_base, (size_t)nt->OptionalHeader.SizeOfImage, 1, out_meta);
    if (ms == YKRT_IMAGE_META_OK && out_meta->abi_version == YK_RUNTIME_ABI_VERSION) {
        return 1;
    }
    uint32_t legacy_abi = 0u;
    if (ms == YKRT_IMAGE_META_OK) {
        legacy_abi = out_meta->abi_version;
    } else if (!probe_mismatched_abi_in_mapped_image(mapped_base, &legacy_abi)) {
        ykrt_space_set_error(space, "invalid module image: missing or corrupted .ykmeta image metadata; rebuild the .ykn module with a matching toolchain");
        return 0;
    }
    ykrt_space_format_error(space, "module ABI version %u does not match runtime ABI version %u; rebuild the .ykn module with a matching toolchain", (unsigned)legacy_abi, (unsigned)YK_RUNTIME_ABI_VERSION);
    return 0;
}

static int validate_module_desc(YkSpace* space, const uint8_t* mapped_base, const YkModuleDesc* desc, const YkrtImageMetaView* meta) {
    if (desc == NULL) {
        uint32_t legacy_abi = 0u;
        if (probe_mismatched_abi_in_mapped_image(mapped_base, &legacy_abi)) {
            ykrt_space_format_error(space, "module ABI version %u does not match runtime ABI version %u; rebuild the .ykn module with a matching toolchain", (unsigned)legacy_abi, (unsigned)YK_RUNTIME_ABI_VERSION);
            return 0;
        }
        ykrt_space_set_error(space, "module image handshake rejected (ABI mismatch or already bound to another ykrt instance)");
        return 0;
    }
    if (desc->magic != YK_MODULE_MAGIC) {
        ykrt_space_format_error(space, "invalid module descriptor magic 0x%08x", (unsigned)desc->magic);
        return 0;
    }
    if (desc->abi_version != meta->abi_version) {
        ykrt_space_format_error(space, "module descriptor ABI version %u does not match .ykmeta ABI version %u; rebuild the .ykn module with a matching toolchain", (unsigned)desc->abi_version, (unsigned)meta->abi_version);
        return 0;
    }
    if (desc->name == NULL || desc->name[0] == '\0') {
        ykrt_space_set_error(space, "invalid module descriptor: empty module name");
        return 0;
    }
    if (strcmp(desc->name, meta->module_name) != 0) {
        ykrt_space_format_error(space, "invalid module image: .ykmeta names module '%s' but the descriptor names '%s'", meta->module_name, desc->name);
        return 0;
    }
    if (desc->main_is_suspend > 1u || (desc->main_ret_kind != YK_VAL_UNIT && desc->main_ret_kind != YK_VAL_INT) || (!desc->main_entry && (desc->main_is_suspend || desc->main_ret_kind != YK_VAL_UNIT))) {
        ykrt_space_set_error(space, "invalid module descriptor: inconsistent main entry");
        return 0;
    }
    if (desc->native_count > 0u && desc->natives == NULL) {
        ykrt_space_set_error(space, "invalid module descriptor: missing native requirement table");
        return 0;
    }
    if (desc->host_type_count > 0u && desc->host_types == NULL) {
        ykrt_space_set_error(space, "invalid module descriptor: missing host type contract table");
        return 0;
    }
    if (desc->global_slot_count > 0u && desc->global_slots == NULL) {
        ykrt_space_set_error(space, "invalid module descriptor: missing global slot table");
        return 0;
    }
    if (desc->coro_entry_count && !desc->coro_entries) {
        ykrt_space_set_error(space, "invalid module descriptor: missing coroutine entry dependencies");
        return 0;
    }
    for (uint32_t i = 0; i < desc->coro_entry_count; ++i) {
        const YkCoroEntryReads* entry = desc->coro_entries + i;
        if (!entry->entry || !entry->reads || !entry->count) {
            ykrt_space_set_error(space, "invalid module descriptor: empty coroutine entry dependency");
            return 0;
        }
        for (uint32_t j = 0; j < entry->count; ++j) {
            const YkCoroRead* read = entry->reads + j;
            if (j && !ykrt_coro_read_before(read - 1, read)) {
                ykrt_space_set_error(space, "invalid module descriptor: unordered coroutine read slots");
                return 0;
            }
            if (ykrt_coro_aot_global(desc, read) || (read->kind == YK_CORO_READ_SINGLETON && read->gc_type && read->index < desc->singleton_count) ||
                (read->kind == YK_CORO_READ_IMPORT && !read->gc_type && read->index < desc->import_func_count) || (read->kind == YK_CORO_READ_MODULE && !read->gc_type && read->index < desc->dep_count))
                continue;
            ykrt_space_set_error(space, "invalid module descriptor: invalid coroutine read slot");
            return 0;
        }
    }
    if (desc->value_array_desc_count > 0u && desc->value_array_descs == NULL) {
        ykrt_space_set_error(space, "invalid module descriptor: missing value array descriptor table");
        return 0;
    }
    if ((desc->host_func_count > 0u && desc->host_funcs == NULL) || (desc->func_count > 0u && desc->funcs == NULL)) {
        ykrt_space_set_error(space, "invalid module descriptor: missing export function table");
        return 0;
    }
    /* 宿主条目还须与实际入口的挂起能力相同，不能只依赖两份签名哈希 */
    uint32_t ei = 0u;
    for (uint32_t hi = 0u; hi < desc->host_func_count; ++hi) {
        const YkHostExportFuncDesc* hf = &desc->host_funcs[hi];
        if (!ykrt_main_contract_matches(hf, desc->main_entry != NULL, desc->main_is_suspend, desc->main_ret_kind == YK_VAL_INT)) {
            ykrt_space_set_error(space, "invalid module descriptor: inconsistent main contract");
            return 0;
        }
        if (hf->visibility > 2u || hf->has_hidden_context > 1u || hf->is_suspend > 1u || (hf->visibility == 0u && !hf->has_hidden_context) != (hf->export_symbol_key != NULL)) {
            ykrt_space_set_error(space, "invalid module descriptor: inconsistent host export function flags");
            return 0;
        }
        if (hf->export_symbol_key == NULL) {
            continue;
        }
        while (ei < desc->func_count && desc->funcs[ei].symbol_key && strcmp(desc->funcs[ei].symbol_key, hf->export_symbol_key) != 0) {
            ++ei;
        }
        if (ei == desc->func_count || !desc->funcs[ei].symbol_key || !hf->export_symbol_key[0] || desc->funcs[ei].sig_hash != hf->sig_hash || desc->funcs[ei].param_count != hf->param_count || desc->funcs[ei].is_suspend != hf->is_suspend) {
            ykrt_space_set_error(space, "invalid module descriptor: inconsistent host export function contract");
            return 0;
        }
        ++ei;
    }
    if (desc->test_entry_count > 0u && desc->test_entries == NULL) {
        ykrt_space_set_error(space, "invalid module descriptor: missing unit test entry table");
        return 0;
    }
    if (desc->external_count > 0u) {
        if (desc->externals == NULL) {
            ykrt_space_set_error(space, "invalid module descriptor: missing external import table");
            return 0;
        }
        for (uint32_t i = 0u; i < desc->external_count; ++i) {
            if (desc->externals[i].dll_name == NULL || desc->externals[i].dll_name[0] == '\0' || desc->externals[i].symbol_name == NULL || desc->externals[i].symbol_name[0] == '\0') {
                ykrt_space_set_error(space, "invalid module descriptor: empty external import entry");
                return 0;
            }
        }
    }
    return 1;
}

/* 文件与内存映像共享握手、版本检查和隐藏见证字段校验 */
static int bind_image(YkSpace* space, YkLoadedImage* img, const uint8_t* base, YkGetModuleDescFn get_desc) {
    YkrtImageMetaView meta;
    if (!check_mapped_image_meta(space, base, &meta))
        return 0;

    YkRuntimeApi api;
    fill_runtime_api(&api);
    const YkModuleDesc* desc = get_desc(&api);
    if (!validate_module_desc(space, base, desc, &meta))
        return 0;
    for (uint32_t i = 0; i < desc->type_desc_count; ++i) {
        if (!desc->type_descs || !desc->type_descs[i] || !ykrt_validate_projection(desc->type_descs[i])) {
            ykrt_space_set_error(space, "invalid module descriptor: invalid type projection");
            return 0;
        }
        const YkTypeDesc* td = desc->type_descs[i];
        const uint32_t* offsets = td->context_offsets;
        if (!offsets)
            continue;
        if (td->kind != YK_TYPE_CLASS || td->module_td_index != i || *offsets > td->heap_size / sizeof(YkTypeContext)) {
            ykrt_space_set_error(space, "invalid module descriptor: invalid context field count");
            return 0;
        }
        for (uint32_t j = 1; j <= *offsets; ++j) {
            if (offsets[j] < sizeof(YkObjHeader) || (uint64_t)offsets[j] + sizeof(YkTypeContext) > td->heap_size) {
                ykrt_space_set_error(space, "invalid module descriptor: invalid context field");
                return 0;
            }
        }
    }
    img->desc = desc;
    return 1;
}

static void destroy_image_backing(YkLoadedImage* img) {
    if (img == NULL) {
        return;
    }
    if (img->is_file) {
        if (img->hmodule != NULL) {
            FreeLibrary(img->hmodule);
            img->hmodule = NULL;
        }
    } else {
        if (img->unwind_table != NULL) {
            RtlDeleteFunctionTable(img->unwind_table);
            img->unwind_table = NULL;
        }
        if (img->mem_base != NULL) {
            VirtualFree(img->mem_base, 0u, MEM_RELEASE);
            img->mem_base = NULL;
        }
    }
    free(img);
}

YkStatus ykrt_image_acquire_from_memory(YkSpace* space, const uint8_t* data, size_t size, YkLoadedImage** out_image) {
    if (space == NULL || data == NULL || size == 0u || out_image == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    *out_image = NULL;

    uint8_t hash[32];
    sha256_compute(data, size, hash);

    /* 先查进程级内存映像缓存（同内容字节按 SHA-256 跨空间与跨实例共享，可变状态全部归装载实例） */
    AcquireSRWLockExclusive(&g_image_lock);
    for (uint32_t i = 0u; i < g_image_cap; ++i) {
        YkLoadedImage* existing = g_images[i];
        if (existing != NULL && existing->active && !existing->is_file && existing->raw_size == size && memcmp(existing->sha256, hash, 32u) == 0) {
            ++existing->ref_count;
            ReleaseSRWLockExclusive(&g_image_lock);
            *out_image = existing;
            return YK_OK;
        }
    }
    ReleaseSRWLockExclusive(&g_image_lock);

    YkPeParsed pe;
    if (!parse_and_validate_pe_headers(space, data, size, size, 1, &pe)) {
        return YK_ERR_BAD_MODULE;
    }

    uint8_t* base = (uint8_t*)VirtualAlloc(NULL, pe.size_of_image, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (base == NULL) {
        DWORD err = GetLastError();
        if (err == ERROR_DYNAMIC_CODE_BLOCKED || err == ERROR_ACCESS_DENIED) {
            ykrt_space_set_error(space, "in-memory module loading denied by process dynamic code policy (ACG)");
            return YK_ERR_DENIED;
        }
        ykrt_space_set_error(space, "out of memory allocating module image");
        return YK_ERR_OOM;
    }

    memcpy(base, data, pe.size_of_headers);
    for (uint16_t i = 0u; i < pe.section_count; ++i) {
        const IMAGE_SECTION_HEADER* s = &pe.sections[i];
        if (s->SizeOfRawData > 0u) {
            memcpy(base + s->VirtualAddress, data + s->PointerToRawData, s->SizeOfRawData);
        }
    }

    if (!apply_pe_relocations(space, base, &pe)) {
        VirtualFree(base, 0u, MEM_RELEASE);
        return YK_ERR_BAD_MODULE;
    }

    uint32_t entry_rva = 0u;
    if (!find_export_rva_in_mapped(space, base, &pe, "yk_get_module_desc", &entry_rva)) {
        VirtualFree(base, 0u, MEM_RELEASE);
        return YK_ERR_BAD_MODULE;
    }

    DWORD old_prot = 0u;
    if (!VirtualProtect(base, pe.size_of_headers, PAGE_READONLY, &old_prot)) {
        DWORD err = GetLastError();
        VirtualFree(base, 0u, MEM_RELEASE);
        if (err == ERROR_DYNAMIC_CODE_BLOCKED || err == ERROR_ACCESS_DENIED) {
            ykrt_space_set_error(space, "in-memory module protection denied by process policy");
            return YK_ERR_DENIED;
        }
        ykrt_space_set_error(space, "failed protecting module PE headers");
        return YK_ERR_BAD_MODULE;
    }

    for (uint16_t i = 0u; i < pe.section_count; ++i) {
        const IMAGE_SECTION_HEADER* s = &pe.sections[i];
        size_t sec_sz = (s->Misc.VirtualSize > s->SizeOfRawData) ? (size_t)s->Misc.VirtualSize : (size_t)s->SizeOfRawData;
        if (sec_sz == 0u) {
            continue;
        }
        DWORD prot = PAGE_NOACCESS;
        if ((s->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0u) {
            prot = PAGE_EXECUTE_READ;
        } else if ((s->Characteristics & IMAGE_SCN_MEM_WRITE) != 0u) {
            prot = PAGE_READWRITE;
        } else if ((s->Characteristics & IMAGE_SCN_MEM_READ) != 0u) {
            prot = PAGE_READONLY;
        }
        if (!VirtualProtect(base + s->VirtualAddress, sec_sz, prot, &old_prot)) {
            DWORD err = GetLastError();
            VirtualFree(base, 0u, MEM_RELEASE);
            if (err == ERROR_DYNAMIC_CODE_BLOCKED || err == ERROR_ACCESS_DENIED) {
                ykrt_space_set_error(space, "in-memory module execution denied by process dynamic code policy (ACG)");
                return YK_ERR_DENIED;
            }
            ykrt_space_set_error(space, "failed setting PE section page protection");
            return YK_ERR_BAD_MODULE;
        }
    }

    PRUNTIME_FUNCTION unwind_table = NULL;
    if (pe.exception_dir.VirtualAddress != 0u && pe.exception_dir.Size != 0u) {
        if (pe.exception_dir.VirtualAddress >= pe.size_of_image || pe.exception_dir.Size > pe.size_of_image - pe.exception_dir.VirtualAddress || (pe.exception_dir.Size % sizeof(RUNTIME_FUNCTION)) != 0u) {
            VirtualFree(base, 0u, MEM_RELEASE);
            ykrt_space_set_error(space, "invalid module image: malformed exception unwind table");
            return YK_ERR_BAD_MODULE;
        }
        PRUNTIME_FUNCTION rf = (PRUNTIME_FUNCTION)(base + pe.exception_dir.VirtualAddress);
        DWORD count = (DWORD)(pe.exception_dir.Size / sizeof(RUNTIME_FUNCTION));
        if (!RtlAddFunctionTable(rf, count, (DWORD64)(uintptr_t)base)) {
            VirtualFree(base, 0u, MEM_RELEASE);
            ykrt_space_set_error(space, "failed registering module exception unwind table");
            return YK_ERR_OOM;
        }
        unwind_table = rf;
    }

    FlushInstructionCache(GetCurrentProcess(), base, pe.size_of_image);

    YkLoadedImage* img = (YkLoadedImage*)calloc(1u, sizeof(YkLoadedImage));
    if (img == NULL) {
        if (unwind_table != NULL) {
            RtlDeleteFunctionTable(unwind_table);
        }
        VirtualFree(base, 0u, MEM_RELEASE);
        ykrt_space_set_error(space, "out of memory allocating image record");
        return YK_ERR_OOM;
    }
    img->is_file = 0;
    img->mem_base = base;
    img->mem_size = pe.size_of_image;
    img->unwind_table = unwind_table;
    memcpy(img->sha256, hash, 32u);
    img->raw_size = size;

    AcquireSRWLockExclusive(&g_image_lock);
    /* 双重检查：若并发线程已装入同内容映像则复用之并释放重复映射 */
    for (uint32_t i = 0u; i < g_image_cap; ++i) {
        YkLoadedImage* existing = g_images[i];
        if (existing != NULL && existing->active && !existing->is_file && existing->raw_size == size && memcmp(existing->sha256, hash, 32u) == 0) {
            ++existing->ref_count;
            ReleaseSRWLockExclusive(&g_image_lock);
            destroy_image_backing(img);
            *out_image = existing;
            return YK_OK;
        }
    }

    uint32_t slot_id = 0u;
    if (!allocate_image_slot_locked(&slot_id)) {
        ReleaseSRWLockExclusive(&g_image_lock);
        destroy_image_backing(img);
        ykrt_space_set_error(space, "out of memory expanding process image table");
        return YK_ERR_OOM;
    }

    if (!bind_image(space, img, base, (YkGetModuleDescFn)(uintptr_t)(base + entry_rva))) {
        ReleaseSRWLockExclusive(&g_image_lock);
        destroy_image_backing(img);
        return YK_ERR_BAD_MODULE;
    }

    img->slot_id = slot_id;
    img->ref_count = 1u;
    img->active = 1;
    g_images[slot_id] = img;
    ReleaseSRWLockExclusive(&g_image_lock);

    *out_image = img;
    return YK_OK;
}

YkStatus ykrt_image_acquire_from_file(YkSpace* space, const wchar_t* full_path, YkLoadedImage** out_image) {
    if (space == NULL || full_path == NULL || out_image == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    *out_image = NULL;

    /* 在 LoadLibraryW 前先预检 PE 头与导出表，阻止误装普通系统 DLL 并杜绝执行陌生 DllMain */
    HANDLE hfile = CreateFileW(full_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hfile == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            ykrt_space_set_error(space, "module file not found");
            return YK_ERR_NOT_FOUND;
        }
        ykrt_space_set_error(space, "cannot open module file");
        return YK_ERR_BAD_MODULE;
    }

    LARGE_INTEGER fsz_li;
    if (!GetFileSizeEx(hfile, &fsz_li) || fsz_li.QuadPart < (LONGLONG)sizeof(IMAGE_DOS_HEADER) || fsz_li.QuadPart > (LONGLONG)YKRT_MAX_IMAGE_SIZE) {
        CloseHandle(hfile);
        ykrt_space_set_error(space, "invalid module image: file size out of valid range");
        return YK_ERR_BAD_MODULE;
    }
    size_t file_size = (size_t)fsz_li.QuadPart;

    size_t init_read = (file_size < 4096u) ? file_size : 4096u;
    uint8_t* hdr_buf = (uint8_t*)malloc(init_read);
    if (hdr_buf == NULL) {
        CloseHandle(hfile);
        ykrt_space_set_error(space, "out of memory reading module headers");
        return YK_ERR_OOM;
    }
    DWORD nread = 0u;
    if (!ReadFile(hfile, hdr_buf, (DWORD)init_read, &nread, NULL) || nread != (DWORD)init_read) {
        free(hdr_buf);
        CloseHandle(hfile);
        ykrt_space_set_error(space, "failed reading module headers");
        return YK_ERR_BAD_MODULE;
    }

    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)hdr_buf;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < (LONG)sizeof(IMAGE_DOS_HEADER) || (size_t)dos->e_lfanew > file_size - sizeof(IMAGE_NT_HEADERS64)) {
        free(hdr_buf);
        CloseHandle(hfile);
        ykrt_space_set_error(space, "invalid module image: bad DOS/PE header");
        return YK_ERR_BAD_MODULE;
    }

    size_t need_hdr = (size_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64);
    if (need_hdr > init_read) {
        if (need_hdr > 65536u || need_hdr > file_size) {
            free(hdr_buf);
            CloseHandle(hfile);
            ykrt_space_set_error(space, "invalid module image: PE header offset too large");
            return YK_ERR_BAD_MODULE;
        }
        uint8_t* bigger = (uint8_t*)realloc(hdr_buf, need_hdr);
        if (bigger == NULL) {
            free(hdr_buf);
            CloseHandle(hfile);
            return YK_ERR_OOM;
        }
        hdr_buf = bigger;
        LARGE_INTEGER zero_pos;
        zero_pos.QuadPart = 0;
        if (!SetFilePointerEx(hfile, zero_pos, NULL, FILE_BEGIN) || !ReadFile(hfile, hdr_buf, (DWORD)need_hdr, &nread, NULL) || nread != (DWORD)need_hdr) {
            free(hdr_buf);
            CloseHandle(hfile);
            ykrt_space_set_error(space, "failed reading extended PE header");
            return YK_ERR_BAD_MODULE;
        }
        init_read = need_hdr;
    }

    const IMAGE_NT_HEADERS64* nt_probe = (const IMAGE_NT_HEADERS64*)(hdr_buf + (size_t)dos->e_lfanew);
    if (nt_probe->Signature != IMAGE_NT_SIGNATURE || nt_probe->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        free(hdr_buf);
        CloseHandle(hfile);
        ykrt_space_set_error(space, "invalid module image: bad PE32+ signature");
        return YK_ERR_BAD_MODULE;
    }
    size_t hdr_total = nt_probe->OptionalHeader.SizeOfHeaders;
    if (hdr_total > init_read) {
        if (hdr_total > 1024u * 1024u || hdr_total > file_size) {
            free(hdr_buf);
            CloseHandle(hfile);
            ykrt_space_set_error(space, "invalid module image: SizeOfHeaders out of range");
            return YK_ERR_BAD_MODULE;
        }
        uint8_t* bigger = (uint8_t*)realloc(hdr_buf, hdr_total);
        if (bigger == NULL) {
            free(hdr_buf);
            CloseHandle(hfile);
            return YK_ERR_OOM;
        }
        hdr_buf = bigger;
        LARGE_INTEGER zero_pos;
        zero_pos.QuadPart = 0;
        if (!SetFilePointerEx(hfile, zero_pos, NULL, FILE_BEGIN) || !ReadFile(hfile, hdr_buf, (DWORD)hdr_total, &nread, NULL) || nread != (DWORD)hdr_total) {
            free(hdr_buf);
            CloseHandle(hfile);
            ykrt_space_set_error(space, "failed reading full PE headers");
            return YK_ERR_BAD_MODULE;
        }
        init_read = hdr_total;
    }

    YkPeParsed pe;
    if (!parse_and_validate_pe_headers(space, hdr_buf, init_read, file_size, 0, &pe) || !verify_export_in_raw_file(space, hfile, file_size, &pe, "yk_get_module_desc")) {
        free(hdr_buf);
        CloseHandle(hfile);
        return YK_ERR_BAD_MODULE;
    }

    free(hdr_buf);
    CloseHandle(hfile);

    HMODULE hmod = LoadLibraryW(full_path);
    if (hmod == NULL) {
        DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED || err == ERROR_DYNAMIC_CODE_BLOCKED) {
            ykrt_space_set_error(space, "LoadLibraryW denied for module image");
            return YK_ERR_DENIED;
        }
        ykrt_space_format_error(space, "LoadLibraryW failed for module image (Win32 error %lu)", (unsigned long)err);
        return YK_ERR_BAD_MODULE;
    }

    AcquireSRWLockExclusive(&g_image_lock);
    for (uint32_t i = 0u; i < g_image_cap; ++i) {
        YkLoadedImage* existing = g_images[i];
        if (existing != NULL && existing->active && existing->is_file && existing->hmodule == hmod) {
            ++existing->ref_count;
            ReleaseSRWLockExclusive(&g_image_lock);
            FreeLibrary(hmod);
            *out_image = existing;
            return YK_OK;
        }
    }

    FARPROC proc = GetProcAddress(hmod, "yk_get_module_desc");
    if (proc == NULL) {
        ReleaseSRWLockExclusive(&g_image_lock);
        FreeLibrary(hmod);
        ykrt_space_set_error(space, "invalid module image: GetProcAddress(yk_get_module_desc) failed");
        return YK_ERR_BAD_MODULE;
    }

    uint32_t slot_id = 0u;
    if (!allocate_image_slot_locked(&slot_id)) {
        ReleaseSRWLockExclusive(&g_image_lock);
        FreeLibrary(hmod);
        ykrt_space_set_error(space, "out of memory expanding process image table");
        return YK_ERR_OOM;
    }

    YkLoadedImage* img = (YkLoadedImage*)calloc(1u, sizeof(YkLoadedImage));
    if (img == NULL) {
        ReleaseSRWLockExclusive(&g_image_lock);
        FreeLibrary(hmod);
        ykrt_space_set_error(space, "out of memory allocating image record");
        return YK_ERR_OOM;
    }

    if (!bind_image(space, img, (const uint8_t*)hmod, (YkGetModuleDescFn)(uintptr_t)proc)) {
        ReleaseSRWLockExclusive(&g_image_lock);
        free(img);
        FreeLibrary(hmod);
        return YK_ERR_BAD_MODULE;
    }

    img->slot_id = slot_id;
    img->ref_count = 1u;
    img->active = 1;
    img->is_file = 1;
    img->hmodule = hmod;
    g_images[slot_id] = img;
    ReleaseSRWLockExclusive(&g_image_lock);

    *out_image = img;
    return YK_OK;
}

void ykrt_image_release(YkLoadedImage* image) {
    if (image == NULL) {
        return;
    }
    YkLoadedImage* to_destroy = NULL;
    AcquireSRWLockExclusive(&g_image_lock);
    if (image->ref_count > 0u) {
        --image->ref_count;
    }
    if (image->ref_count == 0u) {
        if (image->slot_id < g_image_cap && g_images[image->slot_id] == image) {
            g_images[image->slot_id] = NULL;
        }
        image->active = 0;
        to_destroy = image;
    }
    ReleaseSRWLockExclusive(&g_image_lock);

    if (to_destroy != NULL) {
        destroy_image_backing(to_destroy);
    }
}

const YkModuleDesc* ykrt_image_desc(const YkLoadedImage* image) {
    return (image != NULL) ? image->desc : NULL;
}
