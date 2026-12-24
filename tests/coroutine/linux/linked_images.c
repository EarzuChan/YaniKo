#include "linked_images.h"

#include "core/space_internal.h"

#include <stdlib.h>
#include <string.h>

/* 装载入口按 PE 的 MZ 前缀分派映像，引用沿用该前缀后接模块名 */
static const char k_reference_prefix[] = "MZ:linked:";
#define REFERENCE_PREFIX_BYTES (sizeof(k_reference_prefix) - 1u)

struct YkLoadedImage {
    const YkModuleDesc* desc;
};

size_t yk_linked_module_reference(const char* name, uint8_t* out, size_t capacity) {
    size_t name_len = strlen(name);
    if (REFERENCE_PREFIX_BYTES + name_len > capacity) {
        return 0u;
    }
    memcpy(out, k_reference_prefix, REFERENCE_PREFIX_BYTES);
    memcpy(out + REFERENCE_PREFIX_BYTES, name, name_len);
    return REFERENCE_PREFIX_BYTES + name_len;
}

YkStatus ykrt_image_acquire_from_memory(YkSpace* space, const uint8_t* data, size_t size, YkLoadedImage** out_image) {
    if (size <= REFERENCE_PREFIX_BYTES || memcmp(data, k_reference_prefix, REFERENCE_PREFIX_BYTES) != 0) {
        ykrt_space_set_error(space, "only linked AOT modules are available in this verification target");
        return YK_ERR_BAD_MODULE;
    }
    const char* name = (const char*)data + REFERENCE_PREFIX_BYTES;
    size_t name_len = size - REFERENCE_PREFIX_BYTES;
    for (size_t i = 0u; i < g_yk_linked_module_count; ++i) {
        const YkLinkedModule* linked = &g_yk_linked_modules[i];
        if (strlen(linked->name) == name_len && memcmp(linked->name, name, name_len) == 0) {
            YkLoadedImage* image = (YkLoadedImage*)malloc(sizeof(YkLoadedImage));
            if (image == NULL) {
                return YK_ERR_OOM;
            }
            image->desc = linked->desc;
            *out_image = image;
            return YK_OK;
        }
    }
    ykrt_space_set_error(space, "linked AOT module not found");
    return YK_ERR_NOT_FOUND;
}

YkStatus ykrt_image_acquire_from_file(YkSpace* space, const wchar_t* full_path, YkLoadedImage** out_image) {
    (void)full_path;
    (void)out_image;
    ykrt_space_set_error(space, "module files are not supported in this verification target");
    return YK_ERR_BAD_MODULE;
}

void ykrt_image_release(YkLoadedImage* image) {
    free(image);
}

const YkModuleDesc* ykrt_image_desc(const YkLoadedImage* image) {
    return (image != NULL) ? image->desc : NULL;
}

/* ---- 替代 callback_trampoline.c：本目标没有外部 C 代码，不发放原生回调 ---- */

void* yk_callback_alloc(YkSpace* space, YkClosure* closure, const YkCallbackSigDesc* sig, uint8_t try_mode) {
    (void)closure;
    (void)sig;
    if (try_mode != 0u) {
        return NULL;
    }
    yk_panic(space, "native callbacks are not supported in this verification target");
}

int64_t ykrt_callback_address(YkSpace* space, YkCallbackHandle* handle) {
    (void)space;
    (void)handle;
    return 0;
}

uint8_t ykrt_callback_is_closed(const YkCallbackHandle* handle) {
    (void)handle;
    return 1u;
}

void ykrt_callback_close(YkSpace* space, YkCallbackHandle* handle) {
    (void)space;
    (void)handle;
}

void ykrt_callback_sweep_orphan(YkSpace* space, YkCallbackHandle* handle) {
    (void)space;
    (void)handle;
}

void ykrt_callback_destroy_space(YkSpace* space) {
    (void)space;
}
