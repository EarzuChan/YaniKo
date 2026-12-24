#ifndef YK_TESTS_COROUTINE_LINKED_IMAGES_H
#define YK_TESTS_COROUTINE_LINKED_IMAGES_H

#include "yaniko/aot.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 替代 pe_loader.c：AOT 模块由 ykc 输出的 C11 静态链接进验证程序，装载时按名称取描述符；
 * 绕过的只有 PE 映像的映射、校验与函数表交付；实例化、契约绑定、初始化与调用都走真实运行时
 */
typedef struct YkLinkedModule {
    const char* name;
    const YkModuleDesc* desc;
} YkLinkedModule;

extern const YkLinkedModule g_yk_linked_modules[];
extern const size_t g_yk_linked_module_count;

/* 生成供 yk_space_load_module 识别的映像引用；返回写入的字节数，容量不足返回 0 */
size_t yk_linked_module_reference(const char* name, uint8_t* out, size_t capacity);

#ifdef __cplusplus
}
#endif

#endif
