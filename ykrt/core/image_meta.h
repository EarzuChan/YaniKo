#ifndef YKRT_CORE_IMAGE_META_H
#define YKRT_CORE_IMAGE_META_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * .ykn 映像元数据节 .ykmeta（256 字节，由 C11 后端生成）：无需装载或执行映像即可核对运行时 ABI 与模块名
 * 布局：[0,8) 魔数 "YKNMETA1"，[8,12) 元数据版本，[12,16) 运行时 ABI，[16,20) 模块名字节数，[20,20+n) 模块名，其余为零
 */
#define YKRT_IMAGE_META_SECTION ".ykmeta"
#define YKRT_IMAGE_META_SIZE 256u
#define YKRT_IMAGE_META_VERSION 1u
#define YKRT_IMAGE_META_MAX_NAME 235u

typedef struct YkrtImageMetaView {
    uint16_t machine;
    uint32_t abi_version;
    uint32_t name_len;
    char module_name[YKRT_IMAGE_META_MAX_NAME + 1u];
} YkrtImageMetaView;

typedef enum YkrtImageMetaStatus {
    YKRT_IMAGE_META_OK = 0,
    YKRT_IMAGE_META_BAD_PE = 1,
    YKRT_IMAGE_META_MISSING = 2,
    YKRT_IMAGE_META_CORRUPT = 3
} YkrtImageMetaStatus;

static inline uint32_t ykrt_meta_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static inline uint16_t ykrt_meta_le16(const uint8_t* p) {
    return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8u));
}

static inline YkrtImageMetaStatus ykrt_parse_image_meta_block(const uint8_t* m, YkrtImageMetaView* out) {
    if (memcmp(m, "YKNMETA1", 8u) != 0 || ykrt_meta_le32(m + 8u) != YKRT_IMAGE_META_VERSION) {
        return YKRT_IMAGE_META_CORRUPT;
    }
    out->abi_version = ykrt_meta_le32(m + 12u);
    out->name_len = ykrt_meta_le32(m + 16u);
    if (out->name_len == 0u || out->name_len > YKRT_IMAGE_META_MAX_NAME || memchr(m + 20u, 0, out->name_len) != NULL) {
        return YKRT_IMAGE_META_CORRUPT;
    }
    memcpy(out->module_name, m + 20u, out->name_len);
    out->module_name[out->name_len] = '\0';
    return YKRT_IMAGE_META_OK;
}

/* 按文件布局（mapped == 0）或已映射布局（mapped != 0）解析 PE 节表并读取 .ykmeta；只做边界受控的只读解析 */
static inline YkrtImageMetaStatus ykrt_read_image_meta_ex(const uint8_t* pe, size_t size, int mapped, YkrtImageMetaView* out) {
    memset(out, 0, sizeof(*out));
    if (pe == NULL || size < 0x40u || pe[0] != 'M' || pe[1] != 'Z') {
        return YKRT_IMAGE_META_BAD_PE;
    }
    uint32_t nt = ykrt_meta_le32(pe + 0x3Cu);
    if (nt > size || size - nt < 24u || memcmp(pe + nt, "PE\0\0", 4u) != 0) {
        return YKRT_IMAGE_META_BAD_PE;
    }
    out->machine = ykrt_meta_le16(pe + nt + 4u);
    uint32_t nsec = ykrt_meta_le16(pe + nt + 6u);
    uint32_t opt_size = ykrt_meta_le16(pe + nt + 20u);
    size_t sec_table = (size_t)nt + 24u + (size_t)opt_size;
    if (sec_table > size || (size - sec_table) / 40u < (size_t)nsec) {
        return YKRT_IMAGE_META_BAD_PE;
    }
    for (uint32_t i = 0u; i < nsec; ++i) {
        const uint8_t* sh = pe + sec_table + (size_t)i * 40u;
        if (memcmp(sh, YKRT_IMAGE_META_SECTION, 7u) != 0 || sh[7] != 0u) {
            continue;
        }
        uint32_t span = mapped ? ykrt_meta_le32(sh + 8u) : ykrt_meta_le32(sh + 16u);
        uint32_t off = mapped ? ykrt_meta_le32(sh + 12u) : ykrt_meta_le32(sh + 20u);
        if (span < YKRT_IMAGE_META_SIZE || off > size || size - off < YKRT_IMAGE_META_SIZE) {
            return YKRT_IMAGE_META_CORRUPT;
        }
        return ykrt_parse_image_meta_block(pe + off, out);
    }
    return YKRT_IMAGE_META_MISSING;
}

static inline YkrtImageMetaStatus ykrt_read_image_meta(const uint8_t* pe, size_t size, YkrtImageMetaView* out) {
    return ykrt_read_image_meta_ex(pe, size, 0, out);
}

#ifdef __cplusplus
}
#endif

#endif
