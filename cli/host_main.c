#include "yaniko/runtime.h"

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>

#define YK_HOST_EXIT_USAGE 100
#define YK_HOST_EXIT_PANIC 102
#define YK_CLI_WORKER_STACK_BYTES (16u * 1024u * 1024u)

#ifdef YK_HOST_WITH_VM
static int read_entire_file(const char* path, uint8_t** out_data, size_t* out_size) {
    FILE* fp = fopen(path, "rb");
    if (fp == NULL) {
        return 0;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return 0;
    }
    long len = ftell(fp);
    if (len < 0) {
        fclose(fp);
        return 0;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }
    size_t sz = (size_t)len;
    uint8_t* buf = (uint8_t*)malloc(sz > 0 ? sz : 1u);
    if (buf == NULL) {
        fclose(fp);
        return 0;
    }
    size_t nread = (sz > 0) ? fread(buf, 1, sz, fp) : 0u;
    fclose(fp);
    if (nread != sz) {
        free(buf);
        return 0;
    }
    *out_data = buf;
    *out_size = sz;
    return 1;
}
#else
extern const YkModuleDesc* const yk_aot_entry_module;
#endif

static int run_host_main(int argc, char** argv) {
#ifdef YK_HOST_WITH_VM
    if (argc != 2) {
        fprintf(stderr, "Usage: yani-host <file.ykb>\n");
        return YK_HOST_EXIT_USAGE;
    }
    yk_vm_install();

    uint8_t* data = NULL;
    size_t size = 0;
    if (!read_entire_file(argv[1], &data, &size)) {
        fprintf(stderr, "error: cannot read bytecode file '%s'\n", argv[1]);
        return YK_HOST_EXIT_USAGE;
    }

    YkSpace* space = yk_space_create();
    if (space == NULL) {
        free(data);
        fprintf(stderr, "error: failed to create runtime space\n");
        return YK_HOST_EXIT_USAGE;
    }
    yk_space_register_std_natives(space);

    char mod_name[256] = {0};
    YkStatus st = yk_space_load_bytecode(space, data, size, mod_name, sizeof(mod_name));
    free(data);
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
#else
    (void)argc;
    (void)argv;

    if (yk_aot_entry_module == NULL) {
        fprintf(stderr, "error: missing AOT entry module\n");
        return YK_HOST_EXIT_USAGE;
    }

    if (yk_register_module(yk_aot_entry_module) != YK_OK) {
        fprintf(stderr, "error: failed to register AOT module\n");
        return YK_HOST_EXIT_USAGE;
    }

    const char* mod_name = yk_module_name(yk_aot_entry_module);
    if (mod_name == NULL) {
        fprintf(stderr, "error: invalid AOT entry module name\n");
        return YK_HOST_EXIT_USAGE;
    }

    YkSpace* space = yk_space_create();
    if (space == NULL) {
        fprintf(stderr, "error: failed to create runtime space\n");
        return YK_HOST_EXIT_USAGE;
    }
    yk_space_register_std_natives(space);

    YkStatus st = yk_space_load_module(space, mod_name);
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
#endif
}

typedef struct YkHostWorkerArgs {
    int argc;
    char** argv;
    int exit_code;
} YkHostWorkerArgs;

static DWORD WINAPI host_worker_proc(LPVOID param) {
    YkHostWorkerArgs* args = (YkHostWorkerArgs*)param;
    args->exit_code = run_host_main(args->argc, args->argv);
    return 0;
}

int main(int argc, char** argv) {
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
