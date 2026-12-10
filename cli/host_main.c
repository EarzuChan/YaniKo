#include "yaniko/runtime.h"

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>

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

static int run_host_main(int argc, wchar_t** argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: yani-host <file.ykb|file.ykn>\n");
        return YK_HOST_EXIT_USAGE;
    }
    yk_vm_install();

    char utf8_path[4096];
    wide_to_utf8_buf(argv[1], utf8_path, sizeof(utf8_path));
    if (utf8_path[0] == '\0') {
        fprintf(stderr, "error: invalid module file path\n");
        return YK_HOST_EXIT_USAGE;
    }

    YkSpace* space = yk_space_create();
    if (space == NULL) {
        fprintf(stderr, "error: failed to create runtime space\n");
        return YK_HOST_EXIT_USAGE;
    }
    yk_space_register_std_natives(space);
    yk_space_set_external_enabled(space, 1);
    register_parent_search_dir(space, argv[1]);

    char mod_name[256] = {0};
    YkStatus st = yk_space_load_module_file(space, utf8_path, mod_name, sizeof(mod_name));
    if (st != YK_OK) {
        int code = (st == YK_ERR_PANIC) ? YK_HOST_EXIT_PANIC : YK_HOST_EXIT_USAGE;
        if (st != YK_ERR_PANIC) {
            fprintf(stderr, "error: %s\n", yk_space_last_error(space));
        }
        yk_space_destroy(space);
        return code;
    }

    int32_t exit_code = 0;
    st = yk_space_call_main(space, mod_name, &exit_code);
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
