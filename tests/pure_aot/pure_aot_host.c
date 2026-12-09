#include "yaniko/runtime.h"

#include <stdio.h>

extern const YkModuleDesc yk_module_pure_aot_mod;

/* 仅链接 ykrt_core（不含 ykrt_vm），并验证多空间顶层状态互相隔离 */
int main(void) {
    if (yk_register_module(&yk_module_pure_aot_mod) != YK_OK) {
        fprintf(stderr, "failed to register pure_aot_mod\n");
        return 1;
    }

    YkSpace* s1 = yk_space_create();
    YkSpace* s2 = yk_space_create();
    if (s1 == NULL || s2 == NULL) {
        fprintf(stderr, "failed to create spaces\n");
        return 1;
    }

    yk_space_register_std_natives(s1);
    yk_space_register_std_natives(s2);

    if (yk_space_load_module(s1, "pure_aot_mod") != YK_OK || yk_space_load_module(s2, "pure_aot_mod") != YK_OK) {
        fprintf(stderr, "failed to load module into spaces\n");
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 1;
    }

    int32_t r1a = 0;
    int32_t r1b = 0;
    int32_t r2a = 0;

    if (yk_space_call_main(s1, "pure_aot_mod", &r1a) != YK_OK || yk_space_call_main(s1, "pure_aot_mod", &r1b) != YK_OK || yk_space_call_main(s2, "pure_aot_mod", &r2a) != YK_OK) {
        fprintf(stderr, "call_main failed\n");
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 1;
    }

    /* s1 调用两次后 counter=20；s2 初次调用仍从 10 起步得 15，两者完全隔离 */
    if (r1a != 15 || r1b != 20 || r2a != 15) {
        fprintf(stderr, "space isolation mismatch: r1a=%d r1b=%d r2a=%d\n", r1a, r1b, r2a);
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 1;
    }

    yk_space_destroy(s1);
    yk_space_destroy(s2);
    return 0;
}
