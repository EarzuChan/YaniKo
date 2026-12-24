#include "test_framework.hpp"

#include <exception>
#include <iostream>
#include <string>

// 参数为用例名前缀，任一命中即执行；不带参数执行全部
int main(int argc, char** argv) {
    int passed = 0;
    int failed = 0;
    for (const auto& test : yk::test::registry()) {
        bool selected = (argc <= 1);
        for (int i = 1; i < argc && !selected; ++i) {
            selected = test.name.starts_with(argv[i]);
        }
        if (!selected) {
            continue;
        }
        try {
            test.fn();
            ++passed;
            std::cout << "[pass] " << test.name << std::endl;
        } catch (const std::exception& e) {
            ++failed;
            std::cout << "[FAIL] " << test.name << "\n       " << e.what() << std::endl;
        }
    }
    std::cout << passed << " passed, " << failed << " failed" << std::endl;
    return (failed == 0 && passed > 0) ? 0 : 1;
}
