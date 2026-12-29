#include "core/image_meta.h"
#include "core/space_internal.h"
#include "core/yklib_format.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct YkYklibSectionView {
    uint32_t kind;
    uint32_t arch;
    uint64_t offset;
    uint64_t size;
} YkYklibSectionView;

typedef struct YkYklibParsedView {
    char module_name[128];
    uint32_t section_count;
    YkYklibSectionView sections[YK_YKLIB_MAX_SECTIONS];
    const uint8_t* bytecode_data;
    size_t bytecode_size;
    const uint8_t* aot_x64_data;
    size_t aot_x64_size;
    const uint8_t* aot_arm64_data;
    size_t aot_arm64_size;
} YkYklibParsedView;

static uint32_t read_le_u32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static uint64_t read_le_u64(const uint8_t* p) {
    return (uint64_t)read_le_u32(p) | ((uint64_t)read_le_u32(p + 4u) << 32u);
}

static void format_err_buf(char* err_buf, size_t err_cap, const char* fmt, ...) {
    if (err_buf == NULL || err_cap == 0u) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    vsnprintf(err_buf, err_cap, fmt, args);
    va_end(args);
    err_buf[err_cap - 1u] = '\0';
}

static int is_valid_module_ident(const uint8_t* s, uint32_t len) {
    if (s == NULL || len == 0u || len >= 128u) {
        return 0;
    }
    if (s[0] < (uint8_t)'a' || s[0] > (uint8_t)'z') {
        return 0;
    }
    for (uint32_t i = 0u; i < len; ++i) {
        uint8_t c = s[i];
        int ok = (c >= (uint8_t)'a' && c <= (uint8_t)'z') || (c >= (uint8_t)'0' && c <= (uint8_t)'9') || c == (uint8_t)'_';
        if (!ok) {
            return 0;
        }
    }
    return 1;
}

static uint32_t host_yklib_arch(void) {
#if defined(_M_ARM64) || defined(__aarch64__)
    return YK_YKLIB_ARCH_ARM64;
#else
    return YK_YKLIB_ARCH_X64;
#endif
}

static const char* arch_tag_name(uint32_t arch) {
    return (arch == YK_YKLIB_ARCH_ARM64) ? "arm64" : "x64";
}

/* 外层头不能替代包内产物各自的版本与身份：逐一核对内嵌 .ykb 的格式版本与模块名、内嵌 .ykn 的 .ykmeta 运行时 ABI、模块名与机器类型 */
static YkStatus validate_embedded_artifacts(const YkYklibParsedView* view, uint32_t bc_major, uint32_t bc_minor, char* err_buf, size_t err_cap) {
    size_t name_len = strlen(view->module_name);
    if (view->bytecode_data != NULL) {
        const uint8_t* bc = view->bytecode_data;
        if (view->bytecode_size < 12u) {
            format_err_buf(err_buf, err_cap, "truncated embedded .ykb in .yklib archive");
            return YK_ERR_BAD_MODULE;
        }
        uint32_t major = (uint32_t)bc[4] | ((uint32_t)bc[5] << 8u);
        uint32_t minor = (uint32_t)bc[6] | ((uint32_t)bc[7] << 8u);
        if (major != YK_BYTECODE_MAJOR_VERSION || minor > YK_YKLIB_EXPECTED_YKB_MINOR || major != bc_major || minor != bc_minor) {
            format_err_buf(err_buf, err_cap, "embedded .ykb format version %u.%u in .yklib archive does not match the archive header %u.%u or runtime %u.%u; repack the module with a matching toolchain", (unsigned)major, (unsigned)minor,
                           (unsigned)bc_major, (unsigned)bc_minor, (unsigned)YK_BYTECODE_MAJOR_VERSION, (unsigned)YK_YKLIB_EXPECTED_YKB_MINOR);
            return YK_ERR_BAD_MODULE;
        }
        uint32_t bc_name_len = read_le_u32(bc + 8u);
        if (bc_name_len != name_len || (size_t)bc_name_len > view->bytecode_size - 12u || memcmp(bc + 12u, view->module_name, name_len) != 0) {
            format_err_buf(err_buf, err_cap, "embedded .ykb in .yklib archive does not belong to module '%s'", view->module_name);
            return YK_ERR_BAD_MODULE;
        }
    }
    for (int ai = 0; ai < 2; ++ai) {
        const uint8_t* pe = (ai == 0) ? view->aot_x64_data : view->aot_arm64_data;
        size_t pe_size = (ai == 0) ? view->aot_x64_size : view->aot_arm64_size;
        if (pe == NULL) {
            continue;
        }
        const char* tag = (ai == 0) ? "x64" : "arm64";
        YkrtImageMetaView meta;
        YkrtImageMetaStatus ms = ykrt_read_image_meta(pe, pe_size, &meta);
        if (ms != YKRT_IMAGE_META_OK) {
            format_err_buf(err_buf, err_cap, "embedded %s .ykn in .yklib archive has no valid .ykmeta image metadata (built by an older toolchain); repack the module with a matching toolchain", tag);
            return YK_ERR_BAD_MODULE;
        }
        if (meta.machine != ((ai == 0) ? 0x8664u : 0xAA64u)) {
            format_err_buf(err_buf, err_cap, "embedded %s .ykn machine type does not match its .yklib architecture tag", tag);
            return YK_ERR_BAD_MODULE;
        }
        if (meta.abi_version != YK_RUNTIME_ABI_VERSION) {
            format_err_buf(err_buf, err_cap, "embedded %s .ykn in .yklib archive has runtime ABI version %u, expected %u; repack the module with a matching toolchain", tag, (unsigned)meta.abi_version, (unsigned)YK_RUNTIME_ABI_VERSION);
            return YK_ERR_BAD_MODULE;
        }
        if (strcmp(meta.module_name, view->module_name) != 0) {
            format_err_buf(err_buf, err_cap, "embedded %s .ykn in .yklib archive belongs to module '%s', not '%s'", tag, meta.module_name, view->module_name);
            return YK_ERR_BAD_MODULE;
        }
    }
    return YK_OK;
}

static YkStatus parse_and_validate_yklib(const uint8_t* data, size_t size, YkYklibParsedView* out_view, char* err_buf, size_t err_cap) {
    if (err_buf != NULL && err_cap > 0u) {
        err_buf[0] = '\0';
    }
    if (data == NULL || out_view == NULL) {
        format_err_buf(err_buf, err_cap, "null .yklib buffer");
        return YK_ERR_INVALID_ARG;
    }
    memset(out_view, 0, sizeof(*out_view));

    if (size < 8u) {
        format_err_buf(err_buf, err_cap, "truncated .yklib archive (%zu bytes)", size);
        return YK_ERR_BAD_MODULE;
    }
    if (!ykrt_is_yklib_magic(data, size)) {
        format_err_buf(err_buf, err_cap, "invalid .yklib magic");
        return YK_ERR_BAD_MODULE;
    }
    if (size < YK_YKLIB_HEADER_SIZE) {
        format_err_buf(err_buf, err_cap, "truncated .yklib header (%zu bytes, expected at least %u)", size, (unsigned)YK_YKLIB_HEADER_SIZE);
        return YK_ERR_BAD_MODULE;
    }
    if (size > (size_t)YK_YKLIB_MAX_ARCHIVE_BYTES) {
        format_err_buf(err_buf, err_cap, ".yklib archive exceeds maximum size limit");
        return YK_ERR_BAD_MODULE;
    }

    uint32_t fmt_ver = read_le_u32(data + 8u);
    uint32_t comp_abi = read_le_u32(data + 12u);
    uint32_t rt_abi = read_le_u32(data + 16u);
    uint32_t bc_major = read_le_u32(data + 20u);
    uint32_t bc_minor = read_le_u32(data + 24u);
    uint32_t plug_abi = read_le_u32(data + 28u);
    uint32_t sec_count = read_le_u32(data + 32u);
    uint32_t flags = read_le_u32(data + 36u);
    uint64_t total_size = read_le_u64(data + 40u);
    uint64_t expected_checksum = read_le_u64(data + 48u);
    uint64_t reserved = read_le_u64(data + 56u);

    if (fmt_ver != YK_YKLIB_FORMAT_VERSION) {
        format_err_buf(err_buf, err_cap, "unsupported .yklib format version %u (expected %u); repack the module with a matching toolchain", (unsigned)fmt_ver, (unsigned)YK_YKLIB_FORMAT_VERSION);
        return YK_ERR_BAD_MODULE;
    }
    if (comp_abi != YK_YKLIB_EXPECTED_COMPILER_ABI) {
        format_err_buf(err_buf, err_cap, ".yklib compiler ABI version mismatch: archive has %u, expected %u; repack the module with a matching toolchain", (unsigned)comp_abi, (unsigned)YK_YKLIB_EXPECTED_COMPILER_ABI);
        return YK_ERR_BAD_MODULE;
    }
    if (rt_abi != YK_RUNTIME_ABI_VERSION) {
        format_err_buf(err_buf, err_cap, ".yklib runtime ABI version mismatch: archive has %u, expected %u; repack the module with a matching toolchain", (unsigned)rt_abi, (unsigned)YK_RUNTIME_ABI_VERSION);
        return YK_ERR_BAD_MODULE;
    }
    if (bc_major != YK_BYTECODE_MAJOR_VERSION) {
        format_err_buf(err_buf, err_cap, ".yklib bytecode major version mismatch: archive has %u, expected %u; repack the module with a matching toolchain", (unsigned)bc_major, (unsigned)YK_BYTECODE_MAJOR_VERSION);
        return YK_ERR_BAD_MODULE;
    }
    if (bc_minor > YK_YKLIB_EXPECTED_YKB_MINOR) {
        format_err_buf(err_buf, err_cap, ".yklib bytecode minor version %u is newer than supported %u; repack the module with a matching toolchain", (unsigned)bc_minor, (unsigned)YK_YKLIB_EXPECTED_YKB_MINOR);
        return YK_ERR_BAD_MODULE;
    }
    if (plug_abi != YK_YKLIB_EXPECTED_PLUGIN_ABI) {
        format_err_buf(err_buf, err_cap, ".yklib plugin ABI version mismatch: archive has %u, expected %u; repack the module with a matching toolchain", (unsigned)plug_abi, (unsigned)YK_YKLIB_EXPECTED_PLUGIN_ABI);
        return YK_ERR_BAD_MODULE;
    }
    if (flags != 0u || reserved != 0ULL) {
        format_err_buf(err_buf, err_cap, "unsupported .yklib header flags");
        return YK_ERR_BAD_MODULE;
    }
    if (total_size != (uint64_t)size) {
        format_err_buf(err_buf, err_cap, "truncated or size-mismatched .yklib archive (header declares %llu bytes, got %zu)", (unsigned long long)total_size, size);
        return YK_ERR_BAD_MODULE;
    }
    if (sec_count < 2u || sec_count > YK_YKLIB_MAX_SECTIONS) {
        format_err_buf(err_buf, err_cap, "invalid .yklib section count %u", (unsigned)sec_count);
        return YK_ERR_BAD_MODULE;
    }

    size_t table_end = (size_t)YK_YKLIB_HEADER_SIZE + (size_t)sec_count * (size_t)YK_YKLIB_SECTION_ENTRY_SIZE;
    if (size < table_end) {
        format_err_buf(err_buf, err_cap, "truncated .yklib section table");
        return YK_ERR_BAD_MODULE;
    }

    uint64_t actual_checksum = ykrt_yklib_fnv1a64(data + YK_YKLIB_HEADER_SIZE, size - YK_YKLIB_HEADER_SIZE);
    if (actual_checksum != expected_checksum) {
        format_err_buf(err_buf, err_cap, ".yklib payload checksum mismatch (corrupted archive)");
        return YK_ERR_BAD_MODULE;
    }

    out_view->section_count = sec_count;
    const uint8_t* manifest_sec = NULL;
    size_t manifest_sec_size = 0u;
    int seen_manifest = 0;
    int seen_hir = 0;
    int seen_bc = 0;
    int seen_x64 = 0;
    int seen_arm64 = 0;

    for (uint32_t i = 0u; i < sec_count; ++i) {
        const uint8_t* ent = data + YK_YKLIB_HEADER_SIZE + (size_t)i * YK_YKLIB_SECTION_ENTRY_SIZE;
        uint32_t kind = read_le_u32(ent);
        uint32_t arch = read_le_u32(ent + 4u);
        uint64_t off = read_le_u64(ent + 8u);
        uint64_t sz = read_le_u64(ent + 16u);

        if (off < (uint64_t)table_end || off > (uint64_t)size || sz > (uint64_t)size - off) {
            format_err_buf(err_buf, err_cap, "out-of-bounds section %u in .yklib archive", (unsigned)i);
            return YK_ERR_BAD_MODULE;
        }
        for (uint32_t j = 0u; j < i; ++j) {
            uint64_t prev_off = out_view->sections[j].offset;
            uint64_t prev_end = prev_off + out_view->sections[j].size;
            uint64_t cur_end = off + sz;
            if (off < prev_end && prev_off < cur_end) {
                format_err_buf(err_buf, err_cap, "overlapping sections in .yklib archive");
                return YK_ERR_BAD_MODULE;
            }
        }
        out_view->sections[i].kind = kind;
        out_view->sections[i].arch = arch;
        out_view->sections[i].offset = off;
        out_view->sections[i].size = sz;

        if (kind == YK_YKLIB_SEC_MANIFEST_CONTRACT) {
            if (seen_manifest || arch != YK_YKLIB_ARCH_ANY || sz < 8u) {
                format_err_buf(err_buf, err_cap, "malformed manifest contract section in .yklib archive");
                return YK_ERR_BAD_MODULE;
            }
            seen_manifest = 1;
            manifest_sec = data + (size_t)off;
            manifest_sec_size = (size_t)sz;
        } else if (kind == YK_YKLIB_SEC_TYPED_HIR) {
            if (seen_hir || arch != YK_YKLIB_ARCH_ANY || sz < 4u) {
                format_err_buf(err_buf, err_cap, "malformed Typed-HIR section in .yklib archive");
                return YK_ERR_BAD_MODULE;
            }
            uint32_t hir_ver = read_le_u32(data + (size_t)off);
            if (hir_ver != YK_YKLIB_TYPED_HIR_SEC_VERSION) {
                format_err_buf(err_buf, err_cap, "unsupported .yklib Typed-HIR section version %u (expected %u); repack the module with a matching toolchain", (unsigned)hir_ver, (unsigned)YK_YKLIB_TYPED_HIR_SEC_VERSION);
                return YK_ERR_BAD_MODULE;
            }
            seen_hir = 1;
        } else if (kind == YK_YKLIB_SEC_BYTECODE) {
            if (seen_bc || arch != YK_YKLIB_ARCH_ANY || sz < 4u) {
                format_err_buf(err_buf, err_cap, "malformed bytecode section in .yklib archive");
                return YK_ERR_BAD_MODULE;
            }
            const uint8_t* bc_ptr = data + (size_t)off;
            if (bc_ptr[0] != 0x0Du || bc_ptr[1] != 0x00u || bc_ptr[2] != 0x07u || bc_ptr[3] != 0x21u) {
                format_err_buf(err_buf, err_cap, "corrupted embedded .ykb magic in .yklib archive");
                return YK_ERR_BAD_MODULE;
            }
            seen_bc = 1;
            out_view->bytecode_data = bc_ptr;
            out_view->bytecode_size = (size_t)sz;
        } else if (kind == YK_YKLIB_SEC_AOT_IMAGE) {
            if (sz < 64u) {
                format_err_buf(err_buf, err_cap, "malformed embedded .ykn section in .yklib archive");
                return YK_ERR_BAD_MODULE;
            }
            const uint8_t* pe_ptr = data + (size_t)off;
            if (pe_ptr[0] != (uint8_t)'M' || pe_ptr[1] != (uint8_t)'Z') {
                format_err_buf(err_buf, err_cap, "corrupted embedded .ykn PE magic in .yklib archive");
                return YK_ERR_BAD_MODULE;
            }
            if (arch == YK_YKLIB_ARCH_X64) {
                if (seen_x64) {
                    format_err_buf(err_buf, err_cap, "duplicate x64 .ykn section in .yklib archive");
                    return YK_ERR_BAD_MODULE;
                }
                seen_x64 = 1;
                out_view->aot_x64_data = pe_ptr;
                out_view->aot_x64_size = (size_t)sz;
            } else if (arch == YK_YKLIB_ARCH_ARM64) {
                if (seen_arm64) {
                    format_err_buf(err_buf, err_cap, "duplicate arm64 .ykn section in .yklib archive");
                    return YK_ERR_BAD_MODULE;
                }
                seen_arm64 = 1;
                out_view->aot_arm64_data = pe_ptr;
                out_view->aot_arm64_size = (size_t)sz;
            } else {
                format_err_buf(err_buf, err_cap, "unknown architecture tag %u in .yklib AOT section", (unsigned)arch);
                return YK_ERR_BAD_MODULE;
            }
        } else {
            format_err_buf(err_buf, err_cap, "unknown section kind %u in .yklib archive", (unsigned)kind);
            return YK_ERR_BAD_MODULE;
        }
    }

    if (!seen_manifest || !seen_hir) {
        format_err_buf(err_buf, err_cap, ".yklib archive is missing required manifest/contract or Typed-HIR section");
        return YK_ERR_BAD_MODULE;
    }

    uint32_t name_len = read_le_u32(manifest_sec);
    if (name_len == 0u || (size_t)4u + (size_t)name_len + (size_t)4u > manifest_sec_size || !is_valid_module_ident(manifest_sec + 4u, name_len)) {
        format_err_buf(err_buf, err_cap, "invalid module name in .yklib manifest section");
        return YK_ERR_BAD_MODULE;
    }
    memcpy(out_view->module_name, manifest_sec + 4u, name_len);
    out_view->module_name[name_len] = '\0';

    uint32_t ver_len = read_le_u32(manifest_sec + 4u + name_len);
    if ((size_t)12u + (size_t)name_len + (size_t)ver_len > manifest_sec_size) {
        format_err_buf(err_buf, err_cap, "truncated module version in .yklib manifest section");
        return YK_ERR_BAD_MODULE;
    }
    for (uint32_t k = 0u; k < ver_len; ++k) {
        if (manifest_sec[8u + name_len + k] == 0u) {
            format_err_buf(err_buf, err_cap, "embedded NUL byte in .yklib module version");
            return YK_ERR_BAD_MODULE;
        }
    }
    uint32_t manifest_ver = read_le_u32(manifest_sec + 8u + name_len + ver_len);
    if (manifest_ver != YK_YKLIB_MANIFEST_SEC_VERSION) {
        format_err_buf(err_buf, err_cap, "unsupported .yklib manifest contract section version %u (expected %u); repack the module with a matching toolchain", (unsigned)manifest_ver, (unsigned)YK_YKLIB_MANIFEST_SEC_VERSION);
        return YK_ERR_BAD_MODULE;
    }
    return validate_embedded_artifacts(out_view, bc_major, bc_minor, err_buf, err_cap);
}

YkStatus yk_yklib_validate(const uint8_t* yklib_data, size_t yklib_size, char* out_module_name, size_t out_name_cap, char* err_buf, size_t err_cap) {
    YkYklibParsedView view;
    YkStatus st = parse_and_validate_yklib(yklib_data, yklib_size, &view, err_buf, err_cap);
    if (st != YK_OK) {
        return st;
    }
    if (out_module_name != NULL && out_name_cap > 0u) {
        snprintf(out_module_name, out_name_cap, "%s", view.module_name);
        out_module_name[out_name_cap - 1u] = '\0';
    }
    return YK_OK;
}

YkStatus yk_yklib_extract_bytecode(const uint8_t* yklib_data, size_t yklib_size, const uint8_t** out_ykb_data, size_t* out_ykb_size, char* err_buf, size_t err_cap) {
    if (out_ykb_data != NULL) {
        *out_ykb_data = NULL;
    }
    if (out_ykb_size != NULL) {
        *out_ykb_size = 0u;
    }
    if (out_ykb_data == NULL || out_ykb_size == NULL) {
        format_err_buf(err_buf, err_cap, "null output pointer for yk_yklib_extract_bytecode");
        return YK_ERR_INVALID_ARG;
    }
    YkYklibParsedView view;
    YkStatus st = parse_and_validate_yklib(yklib_data, yklib_size, &view, err_buf, err_cap);
    if (st != YK_OK) {
        return st;
    }
    if (view.bytecode_data == NULL || view.bytecode_size == 0u) {
        format_err_buf(err_buf, err_cap, "precompiled package for module '%s' does not contain bytecode (.ykb)", view.module_name);
        return YK_ERR_NOT_FOUND;
    }
    *out_ykb_data = view.bytecode_data;
    *out_ykb_size = view.bytecode_size;
    return YK_OK;
}

YkStatus yk_yklib_extract_aot(const uint8_t* yklib_data, size_t yklib_size, YkRuntimeArch arch, const uint8_t** out_ykn_data, size_t* out_ykn_size, char* err_buf, size_t err_cap) {
    if (out_ykn_data != NULL) {
        *out_ykn_data = NULL;
    }
    if (out_ykn_size != NULL) {
        *out_ykn_size = 0u;
    }
    if (out_ykn_data == NULL || out_ykn_size == NULL) {
        format_err_buf(err_buf, err_cap, "null output pointer for yk_yklib_extract_aot");
        return YK_ERR_INVALID_ARG;
    }
    uint32_t target_arch = 0u;
    if (arch == YK_RT_ARCH_X64) {
        target_arch = YK_YKLIB_ARCH_X64;
    } else if (arch == YK_RT_ARCH_ARM64) {
        target_arch = YK_YKLIB_ARCH_ARM64;
    } else if (arch == YK_RT_ARCH_HOST) {
        target_arch = host_yklib_arch();
    } else {
        format_err_buf(err_buf, err_cap, "invalid target architecture enum %d", (int)arch);
        return YK_ERR_INVALID_ARG;
    }

    YkYklibParsedView view;
    YkStatus st = parse_and_validate_yklib(yklib_data, yklib_size, &view, err_buf, err_cap);
    if (st != YK_OK) {
        return st;
    }
    const uint8_t* ptr = (target_arch == YK_YKLIB_ARCH_ARM64) ? view.aot_arm64_data : view.aot_x64_data;
    size_t sz = (target_arch == YK_YKLIB_ARCH_ARM64) ? view.aot_arm64_size : view.aot_x64_size;
    if (ptr == NULL || sz == 0u) {
        format_err_buf(err_buf, err_cap, "precompiled package for module '%s' does not contain a native AOT image (.ykn) for target architecture '%s'", view.module_name, arch_tag_name(target_arch));
        return YK_ERR_NOT_FOUND;
    }
    *out_ykn_data = ptr;
    *out_ykn_size = sz;
    return YK_OK;
}

YkStatus ykrt_yklib_select_runtime_payload(const uint8_t* yklib_data, size_t yklib_size, int prefer_aot, int allow_fallback, int vm_available, const uint8_t** out_payload, size_t* out_payload_size, char* err_buf, size_t err_cap) {
    if (out_payload == NULL || out_payload_size == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    *out_payload = NULL;
    *out_payload_size = 0u;

    YkYklibParsedView view;
    YkStatus st = parse_and_validate_yklib(yklib_data, yklib_size, &view, err_buf, err_cap);
    if (st != YK_OK) {
        return st;
    }
    uint32_t host_arch = host_yklib_arch();
    const uint8_t* aot_ptr = (host_arch == YK_YKLIB_ARCH_ARM64) ? view.aot_arm64_data : view.aot_x64_data;
    size_t aot_sz = (host_arch == YK_YKLIB_ARCH_ARM64) ? view.aot_arm64_size : view.aot_x64_size;

    if (prefer_aot) {
        if (aot_ptr != NULL && aot_sz > 0u) {
            *out_payload = aot_ptr;
            *out_payload_size = aot_sz;
            return YK_OK;
        }
        if (allow_fallback && vm_available && view.bytecode_data != NULL && view.bytecode_size > 0u) {
            *out_payload = view.bytecode_data;
            *out_payload_size = view.bytecode_size;
            return YK_OK;
        }
        format_err_buf(err_buf, err_cap, "precompiled package for module '%s' does not contain a native AOT image (.ykn) for target architecture '%s'", view.module_name, arch_tag_name(host_arch));
        return YK_ERR_NOT_FOUND;
    }

    if (view.bytecode_data != NULL && view.bytecode_size > 0u) {
        *out_payload = view.bytecode_data;
        *out_payload_size = view.bytecode_size;
        return YK_OK;
    }
    if (allow_fallback && aot_ptr != NULL && aot_sz > 0u) {
        *out_payload = aot_ptr;
        *out_payload_size = aot_sz;
        return YK_OK;
    }
    format_err_buf(err_buf, err_cap, "precompiled package for module '%s' does not contain bytecode (.ykb)", view.module_name);
    return YK_ERR_NOT_FOUND;
}
