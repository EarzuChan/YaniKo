#pragma once

#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace yk::test {

struct TestFailure : public std::runtime_error {
    explicit TestFailure(const std::string& msg) : std::runtime_error(msg) {}
};

using TestFn = void (*)();

struct TestCaseEntry {
    std::string name;
    TestFn fn;
};

inline std::vector<TestCaseEntry>& registry() {
    static std::vector<TestCaseEntry> list;
    return list;
}

struct AutoRegister {
    AutoRegister(const char* name, TestFn fn) {
        registry().push_back(TestCaseEntry{name, fn});
    }
};

} // namespace yk::test

#define YK_TEST(name)                                                                                                                                                                                                                          \
    static void ykTestFn_##name();                                                                                                                                                                                                             \
    static yk::test::AutoRegister ykTestReg_##name(#name, &ykTestFn_##name);                                                                                                                                                                   \
    static void ykTestFn_##name()

#define YK_ASSERT_TRUE(cond)                                                                                                                                                                                                                   \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            std::ostringstream oss;                                                                                                                                                                                                            \
            oss << __FILE__ << ":" << __LINE__ << ": assertion failed: " #cond;                                                                                                                                                                \
            throw yk::test::TestFailure(oss.str());                                                                                                                                                                                            \
        }                                                                                                                                                                                                                                      \
    } while (0)

#define YK_ASSERT_FALSE(cond) YK_ASSERT_TRUE(!(cond))

#define YK_ASSERT_EQ(a, b)                                                                                                                                                                                                                     \
    do {                                                                                                                                                                                                                                       \
        auto va = (a);                                                                                                                                                                                                                         \
        auto vb = (b);                                                                                                                                                                                                                         \
        if (!(va == vb)) {                                                                                                                                                                                                                     \
            std::ostringstream oss;                                                                                                                                                                                                            \
            oss << __FILE__ << ":" << __LINE__ << ": expected equal, got '" << va << "' vs '" << vb << "'";                                                                                                                                    \
            throw yk::test::TestFailure(oss.str());                                                                                                                                                                                            \
        }                                                                                                                                                                                                                                      \
    } while (0)

#define YK_ASSERT_CONTAINS(haystack, needle)                                                                                                                                                                                                   \
    do {                                                                                                                                                                                                                                       \
        std::string hStr = (haystack);                                                                                                                                                                                                         \
        std::string nStr = (needle);                                                                                                                                                                                                           \
        if (hStr.find(nStr) == std::string::npos) {                                                                                                                                                                                            \
            std::ostringstream oss;                                                                                                                                                                                                            \
            oss << __FILE__ << ":" << __LINE__ << ": expected '" << hStr << "' to contain '" << nStr << "'";                                                                                                                                   \
            throw yk::test::TestFailure(oss.str());                                                                                                                                                                                            \
        }                                                                                                                                                                                                                                      \
    } while (0)
