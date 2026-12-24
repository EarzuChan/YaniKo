// 构建期工具：把标准库与协程夹具编译为 C11，并生成静态链接模块表
#include "fixture_modules.hpp"
#include "linked_images.h"

#include <fstream>
#include <iostream>

// 生成器自身复用运行时库，但不携带任何 AOT 模块
extern "C" {
const YkLinkedModule g_yk_linked_modules[1] = {{nullptr, nullptr}};
const size_t g_yk_linked_module_count = 0u;
}

namespace {

bool writeFile(const std::string& path, const std::string& content) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    return static_cast<bool>(ofs);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "usage: aot_module_gen <fixture-dir> <out-dir>\n";
        return 2;
    }
    const std::string outDir = argv[2];
    std::string externs;
    std::string entries;
    try {
        for (const auto& unit : yk::test::loadFixtureModules(argv[1])) {
            const yk::test::CompiledFixture out = yk::test::compileFixture(unit, YK_COMPILE_C11);
            externs += "extern const YkModuleDesc " + out.descSymbol + ";\n";
            entries += "    {\"" + unit.name + "\", &" + out.descSymbol + "},\n";
            // 每个生成文件都定义同名的映像入口指针，静态链接多个模块时须各自改名；映像模式之外内存函数来自标准头
            const std::string prologue = "#include <string.h>\n#define ykc_image_module_desc ykc_image_module_desc_" + unit.name + "\n";
            if (!writeFile(outDir + "/" + unit.name + ".aot.c", prologue + std::string(out.bytes.begin(), out.bytes.end()))) {
                std::cerr << "error: cannot write generated module '" << unit.name << "'\n";
                return 1;
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
    const std::string table =
        "#include \"linked_images.h\"\n\n" + externs + "\nconst YkLinkedModule g_yk_linked_modules[] = {\n" + entries + "};\nconst size_t g_yk_linked_module_count = sizeof(g_yk_linked_modules) / sizeof(g_yk_linked_modules[0]);\n";
    return writeFile(outDir + "/linked_modules.c", table) ? 0 : 1;
}
