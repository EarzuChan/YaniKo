#include "batch7_common.hpp"
#include "batch7r_tests.h"

/*
 * T04 / B8-8：候选初始化与提交后按同一份执行视图确定调用目标与顶层状态。旧闭包访问已删除的顶层变量或单例在候选期与提交后都 panic，
 * 不回退到旧存储；被调函数已删除或不兼容时两阶段都沿用旧实现，兼容时都进入新实现；回滚恢复旧视图
 */

namespace {

struct ViewCase {
    const char* name;
    std::string oldDecls;
    std::string newDecls;
    std::string oldBody;
    int32_t before;
    int32_t expected;
    bool callBefore = true;
};

std::string viewSrc(const std::string& decls, const std::string& lambda, bool v2, bool observe) {
    std::string s = "namespace b7v\n\n" + decls + "\npublic fun make(): () -> Int {\n    val n = 10\n";
    s += v2 ? "    val m = 20\n    return { m + n }\n}\n" : "    return " + lambda + "\n}\n";
    s += "val held = make()\npublic fun read(): Int = held()\n";
    if (observe) {
        s += "val seen = held()\npublic fun observed(): Int = seen\n";
    }
    return s;
}

void runCase(const ViewCase& c) {
    const int32_t kPanic = -1000 - static_cast<int32_t>(YK_ERR_PANIC);
    for (bool observe : {true, false}) {
        std::string label = std::string("T04 ") + c.name + (observe ? " candidate" : " committed");
        YkSpace* sp = b7::newVmSpace();
        B7_REQUIRE(b7::loadVm(sp, "b7v", viewSrc(c.oldDecls, c.oldBody, false, false)) == YK_OK);
        if (c.callBefore) {
            B7_EXPECT(b7::callInt(sp, "b7v", "read") == c.before, label + " before");
        }
        YkStatus st = b7::hotReplace(sp, "b7v", viewSrc(c.newDecls, c.oldBody, true, observe));
        if (observe) {
            if (c.expected == kPanic) {
                B7_EXPECT(st == YK_ERR_PANIC, label + " old closure in the candidate view panics (replacement fails)");
                if (c.callBefore) {
                    B7_EXPECT(b7::callInt(sp, "b7v", "read") == c.before, label + " rollback restores the old view");
                }
            } else {
                B7_EXPECT(st == YK_OK, label + " replacement: " + b7::lastError(sp));
                B7_EXPECT(b7::callInt(sp, "b7v", "observed") == c.expected, label + " value seen during candidate init");
                B7_EXPECT(b7::callInt(sp, "b7v", "read") == c.expected, label + " same value after commit");
            }
        } else {
            B7_EXPECT(st == YK_OK, label + " replacement: " + b7::lastError(sp));
            B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
            B7_EXPECT(b7::callInt(sp, "b7v", "read") == c.expected, label + " value after commit");
            if (c.expected == kPanic) {
                B7_EXPECT(b7::lastError(sp).find("no longer exists") != std::string::npos, label + " diagnostic: " + b7::lastError(sp));
            }
        }
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void runUnready() {
    std::string label = "T04 unready new state";
    YkSpace* sp = b7::newVmSpace();
    B7_REQUIRE(b7::loadVm(sp, "b7v", "namespace b7v\n\npublic fun read(): Int = 1\n") == YK_OK);
    YkStatus st = b7::hotReplace(sp, "b7v", "namespace b7v\n\npublic fun read(): Int = 2\nval a = getB()\nval b = 2\nfun getB(): Int = b\n");
    B7_EXPECT(st == YK_ERR_PANIC, label + " reading a not-yet-initialized new variable panics");
    B7_EXPECT(b7::lastError(sp).find("before initialization") != std::string::npos, label + " diagnostic: " + b7::lastError(sp));
    B7_EXPECT(b7::callInt(sp, "b7v", "read") == 1, label + " rollback keeps the old version");
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* 旧闭包写已删除的顶层变量：候选期 panic 且不写入旧存储，回滚后旧版本读到的仍是原值 */
void runDeletedWrite() {
    std::string label = "T04 deleted write";
    YkSpace* sp = b7::newVmSpace();
    const std::string oldSrc = viewSrc("var legacy: Int = 9\npublic fun peek(): Int = legacy\n", "{ legacy = legacy + n; legacy }", false, false);
    B7_REQUIRE(b7::loadVm(sp, "b7v", oldSrc) == YK_OK);
    YkStatus st = b7::hotReplace(sp, "b7v", viewSrc("public fun peek(): Int = 0\n", "", true, true));
    B7_EXPECT(st == YK_ERR_PANIC, label + " write through the old closure panics in the candidate view");
    B7_EXPECT(b7::callInt(sp, "b7v", "peek") == 9, label + " old storage untouched");
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

} // namespace

int runBatch7rViewTests() {
    int before = b7::failures();
    const int32_t kPanic = -1000 - static_cast<int32_t>(YK_ERR_PANIC);
    const ViewCase cases[] = {
        {"deleted variable", "var legacy: Int = 9\n", "", "{ n + legacy }", 19, kPanic},
        {"deleted singleton (never initialized)", "object Box {\n    var v: Int = 5\n}\n", "", "{ n + Box.v }", 15, kPanic, false},
        {"deleted function", "fun gone(): Int = 15\n", "", "{ n + gone() }", 25, 25},
        {"incompatible function", "fun shape(): Int = 17\n", "fun shape(): Long = 1L\n", "{ n + shape() }", 27, 27},
        {"compatible function", "fun ver(): Int = 1\n", "fun ver(): Int = 2\n", "{ n + ver() }", 11, 12},
        {"shared variable", "var count: Int = 100\n", "var count: Int = 100\npublic fun bump(): Int {\n    count = count + 1\n    return count\n}\n", "{ n + count }", 110, 110},
    };
    for (const ViewCase& c : cases) {
        runCase(c);
    }
    runUnready();
    runDeletedWrite();
    int n = b7::failures() - before;
    std::cerr << "[batch7r] view failures: " << n << "\n";
    return n;
}
