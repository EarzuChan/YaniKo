#include "yaniko/runtime.h"

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define YK_HOST_EXIT_USAGE 100
#define YK_HOST_EXIT_PANIC 102
#define YK_CLI_WORKER_STACK_BYTES (16u * 1024u * 1024u)

static void wide_to_utf8_buf(const wchar_t* ws, char* buf, size_t cap) {
    if (cap == 0u) {
        return;
    }
    if (ws == NULL || ws[0] == L'\0') {
        buf[0] = '\0';
        return;
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, buf, (int)cap, NULL, NULL);
    if (n <= 0) {
        buf[0] = '\0';
    }
    buf[cap - 1u] = '\0';
}

static void register_parent_search_dir(YkSpace* space, const wchar_t* file_path) {
    wchar_t full_path[4096];
    DWORD len = GetFullPathNameW(file_path, (DWORD)(sizeof(full_path) / sizeof(full_path[0])), full_path, NULL);
    if (len == 0u || len >= (DWORD)(sizeof(full_path) / sizeof(full_path[0]))) {
        return;
    }
    wchar_t* last_sep = NULL;
    for (wchar_t* p = full_path; *p != L'\0'; ++p) {
        if (*p == L'\\' || *p == L'/') {
            last_sep = p;
        }
    }
    if (last_sep != NULL) {
        if (last_sep == full_path || (last_sep == full_path + 2 && full_path[1] == L':')) {
            last_sep[1] = L'\0';
        } else {
            *last_sep = L'\0';
        }
        char dir_utf8[4096];
        wide_to_utf8_buf(full_path, dir_utf8, sizeof(dir_utf8));
        if (dir_utf8[0] != '\0') {
            yk_space_add_external_search_dir(space, dir_utf8);
        }
    }
}

static const wchar_t* path_basename_w(const wchar_t* p) {
    const wchar_t* base = p;
    for (const wchar_t* cur = p; cur != NULL && *cur != L'\0'; ++cur) {
        if (*cur == L'\\' || *cur == L'/') {
            base = cur + 1;
        }
    }
    return base;
}

static int is_std_module_path_w(const wchar_t* p) {
    const wchar_t* base = path_basename_w(p);
    if (base == NULL) {
        return 0;
    }
    return _wcsicmp(base, L"std.ykb") == 0 || _wcsicmp(base, L"std.ykn") == 0 || _wcsicmp(base, L"std_x64.ykn") == 0 || _wcsicmp(base, L"std_arm64.ykn") == 0 || _wcsicmp(base, L"std.yklib") == 0;
}

static int probe_is_yklib_file(const wchar_t* path) {
    HANDLE hf = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        return 0;
    }
    uint8_t hdr[8] = {0};
    DWORD nread = 0u;
    int is_yklib = 0;
    if (ReadFile(hf, hdr, 8u, &nread, NULL) && nread == 8u) {
        if (hdr[0] == (uint8_t)'Y' && hdr[1] == (uint8_t)'K' && hdr[2] == (uint8_t)'L' && hdr[3] == (uint8_t)'I' && hdr[4] == (uint8_t)'B' && hdr[5] == 0x01u && hdr[6] == 0x07u && hdr[7] == 0x21u) {
            is_yklib = 1;
        }
    }
    CloseHandle(hf);
    return is_yklib;
}

static int probe_is_ykb_file(const wchar_t* path) {
    HANDLE hf = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        return 0;
    }
    uint8_t hdr[4] = {0};
    DWORD nread = 0u;
    int is_ykb = 0;
    if (ReadFile(hf, hdr, 4u, &nread, NULL) && nread == 4u) {
        if (hdr[0] == 0x0Du && hdr[1] == 0x00u && hdr[2] == 0x07u && hdr[3] == 0x21u) {
            is_ykb = 1;
        }
    }
    CloseHandle(hf);
    return is_ykb;
}

static int try_preload_sdk_std(YkSpace* space, int prefer_ykb) {
    wchar_t exe_path[4096];
    DWORD len = GetModuleFileNameW(NULL, exe_path, (DWORD)(sizeof(exe_path) / sizeof(exe_path[0])));
    if (len == 0u || len >= (DWORD)(sizeof(exe_path) / sizeof(exe_path[0]))) {
        return 1;
    }
    wchar_t* last_sep = NULL;
    for (wchar_t* p = exe_path; *p != L'\0'; ++p) {
        if (*p == L'\\' || *p == L'/') {
            last_sep = p;
        }
    }
    if (last_sep == NULL) {
        return 1;
    }
    last_sep[1] = L'\0';

#if defined(_M_ARM64) || defined(__aarch64__)
    const wchar_t* std_ykn_name = L"std_arm64.ykn";
#else
    const wchar_t* std_ykn_name = L"std_x64.ykn";
#endif
    const wchar_t* primary = prefer_ykb ? L"std.ykb" : std_ykn_name;
    const wchar_t* fallback = prefer_ykb ? std_ykn_name : L"std.ykb";

    const wchar_t* candidates[2] = {primary, fallback};
    for (int i = 0; i < 2; ++i) {
        wchar_t cand_path[4096];
        if (swprintf_s(cand_path, sizeof(cand_path) / sizeof(cand_path[0]), L"%ls%ls", exe_path, candidates[i]) <= 0) {
            continue;
        }
        DWORD attrs = GetFileAttributesW(cand_path);
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
            continue;
        }
        char utf8_std[4096];
        wide_to_utf8_buf(cand_path, utf8_std, sizeof(utf8_std));
        char loaded_name[64] = {0};
        YkStatus st = yk_space_load_module_file(space, utf8_std, loaded_name, sizeof(loaded_name));
        if (st != YK_OK) {
            if (st != YK_ERR_PANIC) {
                fprintf(stderr, "error: failed to preload std '%s': %s\n", utf8_std, yk_space_last_error(space));
            }
            return 0;
        }
        return 1;
    }
    return 1;
}

static int run_host_main(int argc, wchar_t** argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: yani-host <mod1> [mod2 ... entry_mod]\n");
        return YK_HOST_EXIT_USAGE;
    }
    yk_vm_install();

    YkSpace* space = yk_space_create();
    if (space == NULL) {
        fprintf(stderr, "error: failed to create runtime space\n");
        return YK_HOST_EXIT_USAGE;
    }
    yk_space_register_std_natives(space);
    yk_space_set_external_enabled(space, 1);

    int has_explicit_std = 0;
    for (int i = 1; i < argc; ++i) {
        register_parent_search_dir(space, argv[i]);
        if (is_std_module_path_w(argv[i])) {
            has_explicit_std = 1;
        }
    }

    int prefer_ykb = probe_is_ykb_file(argv[argc - 1]);
    if (!has_explicit_std) {
        if (!try_preload_sdk_std(space, prefer_ykb)) {
            yk_space_destroy(space);
            return YK_HOST_EXIT_USAGE;
        }
    }

    char entry_mod_name[256] = {0};
    for (int i = 1; i < argc; ++i) {
        char utf8_path[4096];
        wide_to_utf8_buf(argv[i], utf8_path, sizeof(utf8_path));
        if (utf8_path[0] == '\0') {
            fprintf(stderr, "error: invalid module file path\n");
            yk_space_destroy(space);
            return YK_HOST_EXIT_USAGE;
        }
        char mod_name[256] = {0};
        YkStatus st;
        if (probe_is_yklib_file(argv[i])) {
            st = yk_space_load_yklib_file(space, utf8_path, !prefer_ykb, mod_name, sizeof(mod_name));
            if (st == YK_ERR_NOT_FOUND) {
                st = yk_space_load_module_file(space, utf8_path, mod_name, sizeof(mod_name));
            }
        } else {
            st = yk_space_load_module_file(space, utf8_path, mod_name, sizeof(mod_name));
        }
        if (st != YK_OK) {
            int code = (st == YK_ERR_PANIC) ? YK_HOST_EXIT_PANIC : YK_HOST_EXIT_USAGE;
            if (st != YK_ERR_PANIC) {
                fprintf(stderr, "error: %s\n", yk_space_last_error(space));
            }
            yk_space_destroy(space);
            return code;
        }
        if (i == argc - 1) {
            snprintf(entry_mod_name, sizeof(entry_mod_name), "%s", mod_name);
        }
    }

    int32_t exit_code = 0;
    YkStatus st = yk_space_call_main(space, entry_mod_name, &exit_code);
    if (st != YK_OK) {
        int code = (st == YK_ERR_PANIC) ? YK_HOST_EXIT_PANIC : YK_HOST_EXIT_USAGE;
        if (st != YK_ERR_PANIC) {
            fprintf(stderr, "error: %s\n", yk_space_last_error(space));
        }
        yk_space_destroy(space);
        return code;
    }

    yk_space_destroy(space);
    return (int)exit_code;
}

typedef struct YkHostWorkerArgs {
    int argc;
    wchar_t** argv;
    int exit_code;
} YkHostWorkerArgs;

static DWORD WINAPI host_worker_proc(LPVOID param) {
    YkHostWorkerArgs* args = (YkHostWorkerArgs*)param;
    args->exit_code = run_host_main(args->argc, args->argv);
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    YkHostWorkerArgs worker_args;
    worker_args.argc = argc;
    worker_args.argv = argv;
    worker_args.exit_code = YK_HOST_EXIT_USAGE;

    HANDLE thread = CreateThread(NULL, (SIZE_T)YK_CLI_WORKER_STACK_BYTES, host_worker_proc, &worker_args, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (thread == NULL) {
        return run_host_main(argc, argv);
    }
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    return worker_args.exit_code;
}
