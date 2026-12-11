#include "yaniko/runtime.h"

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int read_file_bytes(const char* path_utf8, uint8_t** out_data, size_t* out_size) {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, NULL, 0);
    if (wlen <= 0) {
        return 0;
    }
    wchar_t* wpath = (wchar_t*)malloc((size_t)wlen * sizeof(wchar_t));
    if (wpath == NULL) {
        return 0;
    }
    MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, wpath, wlen);
    FILE* fp = NULL;
    if (_wfopen_s(&fp, wpath, L"rb") != 0 || fp == NULL) {
        free(wpath);
        return 0;
    }
    free(wpath);
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return 0;
    }
    long len = ftell(fp);
    if (len <= 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }
    size_t sz = (size_t)len;
    uint8_t* buf = (uint8_t*)malloc(sz);
    if (buf == NULL) {
        fclose(fp);
        return 0;
    }
    size_t nread = fread(buf, 1u, sz, fp);
    fclose(fp);
    if (nread != sz) {
        free(buf);
        return 0;
    }
    *out_data = buf;
    *out_size = sz;
    return 1;
}

static int verify_two_spaces_isolation(int use_memory_bytes, const char* ykn_path, const uint8_t* ykn_bytes, size_t ykn_size, const uint8_t* std_bytes, size_t std_size) {
    YkSpace* s1 = yk_space_create();
    YkSpace* s2 = yk_space_create();
    if (s1 == NULL || s2 == NULL) {
        fprintf(stderr, "failed to create spaces\n");
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 0;
    }

    yk_space_register_std_natives(s1);
    yk_space_register_std_natives(s2);

    YkStatus std_st1 = use_memory_bytes ? yk_space_load_module(s1, std_bytes, std_size, NULL, 0u) : yk_space_load_module_file(s1, YK_STD_YKN_PATH, NULL, 0u);
    YkStatus std_st2 = use_memory_bytes ? yk_space_load_module(s2, std_bytes, std_size, NULL, 0u) : yk_space_load_module_file(s2, YK_STD_YKN_PATH, NULL, 0u);
    if (std_st1 != YK_OK || std_st2 != YK_OK) {
        fprintf(stderr, "failed to preload std (%s): st1=%d(%s) st2=%d(%s)\n", use_memory_bytes ? "memory" : "file", (int)std_st1, yk_space_last_error(s1), (int)std_st2, yk_space_last_error(s2));
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 0;
    }

    char name1[128] = {0};
    YkStatus st1 = use_memory_bytes ? yk_space_load_module(s1, ykn_bytes, ykn_size, name1, sizeof(name1)) : yk_space_load_module_file(s1, ykn_path, name1, sizeof(name1));
    /* out_module_name 允许传 NULL */
    YkStatus st2 = use_memory_bytes ? yk_space_load_module(s2, ykn_bytes, ykn_size, NULL, 0u) : yk_space_load_module_file(s2, ykn_path, NULL, 0u);
    if (st1 != YK_OK || st2 != YK_OK || strcmp(name1, "pure_aot_mod") != 0) {
        fprintf(stderr, "failed to load pure_aot_mod (%s): st1=%d(%s) st2=%d(%s) name='%s'\n", use_memory_bytes ? "memory" : "file", (int)st1, yk_space_last_error(s1), (int)st2, yk_space_last_error(s2), name1);
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 0;
    }

    int32_t r1a = 0;
    int32_t r1b = 0;
    int32_t r2a = 0;
    if (yk_space_call_main(s1, "pure_aot_mod", &r1a) != YK_OK || yk_space_call_main(s1, "pure_aot_mod", &r1b) != YK_OK || yk_space_call_main(s2, "pure_aot_mod", &r2a) != YK_OK) {
        fprintf(stderr, "call_main failed (%s)\n", use_memory_bytes ? "memory" : "file");
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 0;
    }

    /* s1 调用两次后 counter=20；s2 初次调用仍从 10 起步得 15，两者完全隔离 */
    if (r1a != 15 || r1b != 20 || r2a != 15) {
        fprintf(stderr, "space isolation mismatch (%s): r1a=%d r1b=%d r2a=%d\n", use_memory_bytes ? "memory" : "file", r1a, r1b, r2a);
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 0;
    }

    yk_space_destroy(s1);
    yk_space_destroy(s2);
    return 1;
}

/* 仅链接 ykrt_core（不含 ykrt_vm），验证 .ykn 双路径装载、多空间隔离、卸载回收与未装 VM 时的 .ykb 报错 */
int main(void) {
    uint8_t* ykn_bytes = NULL;
    size_t ykn_size = 0u;
    if (!read_file_bytes(YK_PURE_AOT_YKN_PATH, &ykn_bytes, &ykn_size)) {
        fprintf(stderr, "failed to read %s\n", YK_PURE_AOT_YKN_PATH);
        return 1;
    }
    uint8_t* std_bytes = NULL;
    size_t std_size = 0u;
    if (!read_file_bytes(YK_STD_YKN_PATH, &std_bytes, &std_size)) {
        fprintf(stderr, "failed to read %s\n", YK_STD_YKN_PATH);
        free(ykn_bytes);
        return 1;
    }

    /* 1. 文件路径多空间装载与隔离 */
    if (!verify_two_spaces_isolation(0, YK_PURE_AOT_YKN_PATH, ykn_bytes, ykn_size, std_bytes, std_size)) {
        free(std_bytes);
        free(ykn_bytes);
        return 1;
    }

    /* 2. 内存字节路径多空间装载、立即释放调用方缓冲与隔离 */
    uint8_t* temp_copy = (uint8_t*)malloc(ykn_size);
    if (temp_copy == NULL) {
        free(std_bytes);
        free(ykn_bytes);
        return 1;
    }
    memcpy(temp_copy, ykn_bytes, ykn_size);
    YkSpace* mem_s1 = yk_space_create();
    YkSpace* mem_s2 = yk_space_create();
    yk_space_register_std_natives(mem_s1);
    yk_space_register_std_natives(mem_s2);
    if (yk_space_load_module(mem_s1, std_bytes, std_size, NULL, 0u) != YK_OK || yk_space_load_module(mem_s2, std_bytes, std_size, NULL, 0u) != YK_OK || yk_space_load_module(mem_s1, temp_copy, ykn_size, NULL, 0u) != YK_OK ||
        yk_space_load_module(mem_s2, temp_copy, ykn_size, NULL, 0u) != YK_OK) {
        fprintf(stderr, "memory load failed: %s\n", yk_space_last_error(mem_s1));
        free(temp_copy);
        free(std_bytes);
        free(ykn_bytes);
        yk_space_destroy(mem_s1);
        yk_space_destroy(mem_s2);
        return 1;
    }
    /* 返回后调用方立即覆写并释放源缓冲区 */
    memset(temp_copy, 0xCC, ykn_size);
    free(temp_copy);

    int32_t m1 = 0;
    int32_t m2 = 0;
    if (yk_space_call_main(mem_s1, "pure_aot_mod", &m1) != YK_OK || yk_space_call_main(mem_s2, "pure_aot_mod", &m2) != YK_OK || m1 != 15 || m2 != 15) {
        fprintf(stderr, "post-free memory image execution failed: m1=%d m2=%d\n", m1, m2);
        free(std_bytes);
        free(ykn_bytes);
        yk_space_destroy(mem_s1);
        yk_space_destroy(mem_s2);
        return 1;
    }
    yk_space_destroy(mem_s1);
    yk_space_destroy(mem_s2);

    /* 3. 验证纯 AOT 宿主未安装 VM 时传入 .ykb 魔数返回 YK_ERR_BAD_BYTECODE */
    YkSpace* vm_check = yk_space_create();
    const uint8_t fake_ykb[8] = {0x0Du, 0x00u, 0x07u, 0x21u, 0x00u, 0x00u, 0x00u, 0x00u};
    YkStatus ykb_st = yk_space_load_module(vm_check, fake_ykb, sizeof(fake_ykb), NULL, 0u);
    if (ykb_st != YK_ERR_BAD_BYTECODE || strstr(yk_space_last_error(vm_check), "VM") == NULL) {
        fprintf(stderr, "expected YK_ERR_BAD_BYTECODE without VM, got %d (%s)\n", (int)ykb_st, yk_space_last_error(vm_check));
        yk_space_destroy(vm_check);
        free(std_bytes);
        free(ykn_bytes);
        return 1;
    }
    yk_space_destroy(vm_check);

    /* 4. 验证全部关联空间销毁后，文件装载的 .ykn 已通过 FreeLibrary 干净卸载（临时文件可被立即删除） */
    wchar_t tmp_dir[MAX_PATH];
    wchar_t tmp_file[MAX_PATH];
    if (GetTempPathW(MAX_PATH, tmp_dir) > 0u && GetTempFileNameW(tmp_dir, L"ykn", 0u, tmp_file) != 0u) {
        FILE* fp = NULL;
        if (_wfopen_s(&fp, tmp_file, L"wb") == 0 && fp != NULL) {
            fwrite(ykn_bytes, 1u, ykn_size, fp);
            fclose(fp);
            char tmp_utf8[1024] = {0};
            WideCharToMultiByte(CP_UTF8, 0, tmp_file, -1, tmp_utf8, (int)sizeof(tmp_utf8), NULL, NULL);
            if (!verify_two_spaces_isolation(0, tmp_utf8, ykn_bytes, ykn_size, std_bytes, std_size)) {
                DeleteFileW(tmp_file);
                free(std_bytes);
                free(ykn_bytes);
                return 1;
            }
            if (!DeleteFileW(tmp_file)) {
                fprintf(stderr, "expected temp .ykn to be deletable after all spaces destroyed (FreeLibrary leak?)\n");
                free(std_bytes);
                free(ykn_bytes);
                return 1;
            }
        }
    }

    free(std_bytes);
    free(ykn_bytes);
    return 0;
}
