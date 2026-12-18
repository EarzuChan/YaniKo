#ifndef YK_TESTS_C11_HOST_SUITE_H
#define YK_TESTS_C11_HOST_SUITE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

const char* c11_host_suite_yk_source(void);
const char* c11_host_suite_peer_yk_source(void);

int run_c11_dual_mode_host_suite(const char* std_ykb_path, const char* std_ykn_path, const uint8_t* mod_ykb, size_t mod_ykb_len, const char* mod_ykn_path, const uint8_t* mod_ykn, size_t mod_ykn_len, const uint8_t* peer_ykb,
                                 size_t peer_ykb_len, const uint8_t* peer_ykn, size_t peer_ykn_len);

#ifdef __cplusplus
}
#endif

#endif /* YK_TESTS_C11_HOST_SUITE_H */
