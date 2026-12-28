#ifndef YANIKO_DETAIL_IMAGE_SERVICES_H
#define YANIKO_DETAIL_IMAGE_SERVICES_H

#include "yaniko/aot.h"

/* 映像只列出类中隐藏见证的物理位置。编译器已知的字段表在 AOT 中通常会被裁掉 */
typedef struct YkImageWitnessField {
    uint32_t type_index;
    uint32_t offset;
} YkImageWitnessField;

typedef struct YkImageWitnessTable {
    uint32_t count;
    const YkImageWitnessField* fields;
} YkImageWitnessTable;

/* ABI 29 的可选尾部，以 base.table_size 和 reserved0 联合识别，短表始终只读固定前缀 */
#define YK_IMAGE_SERVICES_TAG 0x594B4E53u
typedef struct YkImageServices {
    YkRuntimeApi base;
#ifndef YK_M6EX2
    const char* (*intern_type_name)(YkSpace* space, const char* name);
#endif
    /* 仅本次握手有效，未提供证据的旧映像留空 */
    const YkImageWitnessTable** witnesses_out;
} YkImageServices;

#endif
