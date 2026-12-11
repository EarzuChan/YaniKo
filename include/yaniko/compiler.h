#ifndef YANIKO_COMPILER_H
#define YANIKO_COMPILER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum YkCompileMode {
    YK_COMPILE_BYTECODE = 0,
    YK_COMPILE_C11 = 1
} YkCompileMode;

typedef enum YkTargetArch {
    YK_ARCH_X64 = 0,
    YK_ARCH_ARM64 = 1
} YkTargetArch;

typedef struct YkDiagnostic {
    const char* file;
    uint32_t line;
    uint32_t column;
    int is_error;
    const char* message;
} YkDiagnostic;

typedef struct YkCompileOptions {
    const char* module_name;
    const char* file_path;
    const char* source_utf8;
    size_t source_len;
    YkCompileMode mode;
    YkTargetArch arch;
} YkCompileOptions;

typedef struct YkSourceFile {
    const char* file_path;
    const char* source_utf8;
    size_t source_len;
} YkSourceFile;

typedef struct YkDepModule {
    const char* module_name;
    int is_api;
    const YkSourceFile* files;
    size_t file_count;
} YkDepModule;

typedef struct YkCompileModuleOptions {
    const char* module_name;
    const YkSourceFile* files;
    size_t file_count;
    const YkDepModule* deps;
    size_t dep_count;
    YkCompileMode mode;
    YkTargetArch arch;
} YkCompileModuleOptions;

typedef struct YkCompileResult YkCompileResult;

YkCompileResult* yk_compile(const YkCompileOptions* options);
YkCompileResult* yk_compile_module(const YkCompileModuleOptions* options);
int yk_compile_succeeded(const YkCompileResult* result);
size_t yk_compile_diag_count(const YkCompileResult* result);
const YkDiagnostic* yk_compile_diag_at(const YkCompileResult* result, size_t index);
const uint8_t* yk_compile_output_bytes(const YkCompileResult* result, size_t* out_size);
const char* yk_compile_module_symbol(const YkCompileResult* result);
void yk_compile_result_destroy(YkCompileResult* result);

#ifdef __cplusplus
}
#endif

#endif
