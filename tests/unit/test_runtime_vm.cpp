#include "test_framework.hpp"
#include "vm/ykb_format.h"
#include "yaniko/compiler.h"
#include "yaniko/runtime.h"

#include <string>
#include <vector>

YK_TEST(ykb_magic_and_version_validation) {
    const std::string src = "fun main(): Int = 42";
    YkCompileOptions opts{};
    opts.module_name = "demo";
    opts.file_path = "demo.yk";
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;

    YkCompileResult* res = yk_compile(&opts);
    YK_ASSERT_TRUE(res != nullptr);
    YK_ASSERT_EQ(yk_compile_succeeded(res), 1);

    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    YK_ASSERT_TRUE(sz >= 28);
    // 校验魔数 0D 00 07 21
    YK_ASSERT_EQ(ptr[0], static_cast<uint8_t>(0x0D));
    YK_ASSERT_EQ(ptr[1], static_cast<uint8_t>(0x00));
    YK_ASSERT_EQ(ptr[2], static_cast<uint8_t>(0x07));
    YK_ASSERT_EQ(ptr[3], static_cast<uint8_t>(0x21));

    std::vector<uint8_t> good(ptr, ptr + sz);
    yk_compile_result_destroy(res);

    yk_vm_install();
    YkSpace* space = yk_space_create();
    YK_ASSERT_TRUE(space != nullptr);

    char modName[128] = {0};
    YK_ASSERT_EQ(yk_space_load_bytecode(space, good.data(), good.size(), modName, sizeof(modName)), YK_OK);
    int32_t exitCode = 0;
    YK_ASSERT_EQ(yk_space_call_main(space, modName, &exitCode), YK_OK);
    YK_ASSERT_EQ(exitCode, 42);

    // 破坏魔数应被拒绝
    std::vector<uint8_t> badMagic = good;
    badMagic[0] = 0xFF;
    YK_ASSERT_EQ(yk_space_load_bytecode(space, badMagic.data(), badMagic.size(), modName, sizeof(modName)), YK_ERR_BAD_BYTECODE);

    // 不匹配大版本号应被拒绝
    std::vector<uint8_t> badVer = good;
    badVer[4] = 1;
    YK_ASSERT_EQ(yk_space_load_bytecode(space, badVer.data(), badVer.size(), modName, sizeof(modName)), YK_ERR_BAD_BYTECODE);

    // 截断文件应被拒绝
    YK_ASSERT_EQ(yk_space_load_bytecode(space, good.data(), good.size() / 2, modName, sizeof(modName)), YK_ERR_BAD_BYTECODE);

    yk_space_destroy(space);
}

YK_TEST(vm_div_zero_panic_unwinds_cleanly) {
    const std::string src = R"(
fun boom(x: Int): Int = 10 / x
fun main(): Int = boom(0)
)";
    YkCompileOptions opts{};
    opts.module_name = "div0";
    opts.file_path = "div0.yk";
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;

    YkCompileResult* res = yk_compile(&opts);
    YK_ASSERT_EQ(yk_compile_succeeded(res), 1);
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> bc(ptr, ptr + sz);
    yk_compile_result_destroy(res);

    yk_vm_install();
    YkSpace* space = yk_space_create();
    char modName[128] = {0};
    YK_ASSERT_EQ(yk_space_load_bytecode(space, bc.data(), bc.size(), modName, sizeof(modName)), YK_OK);
    int32_t exitCode = 0;
    YK_ASSERT_EQ(yk_space_call_main(space, modName, &exitCode), YK_ERR_PANIC);
    YK_ASSERT_CONTAINS(yk_space_last_error(space), "division by zero");
    yk_space_destroy(space);
}
