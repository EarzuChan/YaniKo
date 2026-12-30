#include "host_support.hpp"
#include "host_groups.h"

/*
 * T02 / B8-11：.ykb 2.x/3.0/4.0/5.0/6.0/7.0/8.0/9.0/10.0 与 ABI 21/22/23/24/25/26/27 映像缺少执行资格、构造状态、完整逻辑泛型契约、无序号捕获身份、未证契约标记、声明级形参归属或共享泛型体局部及传递关系证明，不能证明等价，因而按不兼容处理：
 * .ykb 11.0 与 ABI 28 映像还可能包含按擦除类型放行的接口调用
 * .ykb 13.0 与 ABI 30 缺少统一的挂起契约；同期原型另有独立格式。旧产物冷装载和热替换均须在初始化前拒绝
 * .ykb 14.0 与 ABI 31 的入口只支持同步调用
 */

namespace {

const auto fixtures = std::filesystem::path(YK_HOST_MOD_PATH).parent_path().parent_path() / "fixtures";

const std::string currentBytecode = std::to_string(YK_BYTECODE_MAJOR_VERSION) + ".0";
const std::string currentAbi = std::to_string(YK_RUNTIME_ABI_VERSION);

void bindRetryNatives(YkSpace* sp) {
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    HOST_REQUIRE(yk_space_bind_native(sp, "audit.save", [](YkSpace*, void*, void*) {}, &saveSig) == YK_OK);
    uint8_t fail = 0u;
    HOST_REQUIRE(yk_space_provide_val(sp, "audit.fail", "Boolean", &fail, 1u) == YK_OK);
}

void expectLegacyYkb(const char* file, const char* version) {
    std::string label = std::string("T02 ") + file;
    std::filesystem::path p = fixtures / "ykb2_abi21_retry" / file;
    HOST_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = hosttest::readBytes(p);
    HOST_REQUIRE(bytes.size() > 8u && bytes[0] == 0x0Du && bytes[3] == 0x21u && bytes[4] == 2u);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = hosttest::newVmSpace();
        bindRetryNatives(sp);
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = hosttest::lastError(sp);
        HOST_EXPECT(st == YK_ERR_BAD_BYTECODE, label + (fromFile ? " file" : " bytes") + " cold load rejected");
        HOST_EXPECT(err.find(version) != std::string::npos && err.find(currentBytecode) != std::string::npos && err.find("rebuild") != std::string::npos, label + " diagnostic: " + err);
        YkStatus callSt = YK_OK;
        hosttest::callInt(sp, "retry", "fresh", &callSt);
        HOST_EXPECT(callSt == YK_ERR_NOT_FOUND, label + " module not loaded");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    {
        YkSpace* sp = hosttest::newVmSpace();
        bindRetryNatives(sp);
        std::vector<uint8_t> srcBytes = hosttest::readBytes(fixtures / "ykb2_abi21_retry" / "retry.yk");
        std::string src(srcBytes.begin(), srcBytes.end());
        HOST_REQUIRE(hosttest::loadVm(sp, "retry", src) == YK_OK);
        HOST_EXPECT(hosttest::callInt(sp, "retry", "fresh") == 42, label + " current build loads");
        YkStatus st = yk_space_hot_replace_module(sp, bytes.data(), bytes.size());
        HOST_EXPECT(st == YK_ERR_BAD_BYTECODE, label + " hot replace rejected");
        HOST_EXPECT(hosttest::lastError(sp).find(version) != std::string::npos, label + " hot replace diagnostic: " + hosttest::lastError(sp));
        HOST_EXPECT(hosttest::callInt(sp, "retry", "fresh") == 42, label + " active version untouched");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyYkn() {
    std::string label = "T02 retry_abi21_x64.ykn";
    std::filesystem::path p = fixtures / "ykb2_abi21_retry" / "retry_abi21_x64.ykn";
    HOST_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = hosttest::readBytes(p);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = hosttest::newAotSpace();
        bindRetryNatives(sp);
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = hosttest::lastError(sp);
        HOST_EXPECT(st == YK_ERR_BAD_MODULE, label + (fromFile ? " file" : " bytes") + " rejected before initialization");
        HOST_EXPECT(err.find("21") != std::string::npos && err.find(currentAbi) != std::string::npos, label + " diagnostic: " + err);
        YkStatus callSt = YK_OK;
        hosttest::callInt(sp, "retry", "fresh", &callSt);
        HOST_EXPECT(callSt == YK_ERR_NOT_FOUND, label + " module not loaded");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void bindLogicalNatives(YkSpace* sp, int* ticks) {
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
    HOST_REQUIRE(yk_space_set_host_context(sp, ticks, ticks, nullptr) == YK_OK);
    HOST_REQUIRE(yk_space_bind_native(sp, "zz.save", [](YkSpace*, void*, void*) {}, &saveSig) == YK_OK);
    HOST_REQUIRE(yk_space_bind_native(
                     sp, "zz.tick",
                     [](YkSpace* s, void*, void* ret) {
                         int32_t v = 1;
                         (void)s;
                         std::memcpy(ret, &v, sizeof(v));
                     },
                     &tickSig) == YK_OK);
}

void expectLegacyV3Ykb(const char* file) {
    std::string label = std::string("U01/B8-11 ") + file;
    std::filesystem::path p = fixtures / "ykb3_abi22_logical" / file;
    HOST_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = hosttest::readBytes(p);
    HOST_REQUIRE(bytes.size() > 8u && bytes[0] == 0x0Du && bytes[3] == 0x21u && bytes[4] == 3u && bytes[5] == 0u);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = hosttest::newVmSpace();
        int ticks = 0;
        bindLogicalNatives(sp, &ticks);
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = hosttest::lastError(sp);
        HOST_EXPECT(st == YK_ERR_BAD_BYTECODE, label + (fromFile ? " file" : " bytes") + " cold load rejected");
        HOST_EXPECT(err.find("3.0") != std::string::npos && err.find(currentBytecode) != std::string::npos && err.find("rebuild") != std::string::npos, label + " diagnostic: " + err);
        YkStatus callSt = YK_OK;
        hosttest::callInt(sp, "zz", "isItem", &callSt);
        HOST_EXPECT(callSt == YK_ERR_NOT_FOUND, label + " module not loaded");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    {
        YkSpace* sp = hosttest::newVmSpace();
        int ticks = 0;
        bindLogicalNatives(sp, &ticks);
        std::vector<uint8_t> srcBytes = hosttest::readBytes(fixtures / "ykb3_abi22_logical" / "logical_v2.yk");
        std::string src(srcBytes.begin(), srcBytes.end());
        HOST_REQUIRE(hosttest::loadVm(sp, "zz", src) == YK_OK);
        YkStatus st = yk_space_hot_replace_module(sp, bytes.data(), bytes.size());
        std::string err = hosttest::lastError(sp);
        HOST_EXPECT(st == YK_ERR_BAD_BYTECODE, label + " hot replace rejected");
        HOST_EXPECT(err.find("3.0") != std::string::npos && err.find(currentBytecode) != std::string::npos && err.find("rebuild") != std::string::npos, label + " hot replace diagnostic: " + err);
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyV3Ykn(const char* file) {
    std::string label = std::string("U01/B8-11 ") + file;
    std::filesystem::path p = fixtures / "ykb3_abi22_logical" / file;
    HOST_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = hosttest::readBytes(p);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = hosttest::newAotSpace();
        int ticks = 0;
        bindLogicalNatives(sp, &ticks);
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = hosttest::lastError(sp);
        HOST_EXPECT(st == YK_ERR_BAD_MODULE, label + (fromFile ? " file" : " bytes") + " rejected before initialization");
        HOST_EXPECT(err.find("22") != std::string::npos && err.find(currentAbi) != std::string::npos, label + " diagnostic: " + err);
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyV4Ykb(const char* file, const char* modName) {
    std::string label = std::string("B8-11 ") + file;
    std::filesystem::path p = fixtures / "ykb4_abi23_inference" / file;
    HOST_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = hosttest::readBytes(p);
    HOST_REQUIRE(bytes.size() > 8u && bytes[0] == 0x0Du && bytes[3] == 0x21u && bytes[4] == 4u && bytes[5] == 0u);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = hosttest::newVmSpace();
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = hosttest::lastError(sp);
        HOST_EXPECT(st == YK_ERR_BAD_BYTECODE, label + (fromFile ? " file" : " bytes") + " cold load rejected");
        HOST_EXPECT(err.find("4.0") != std::string::npos && err.find(currentBytecode) != std::string::npos && err.find("rebuild") != std::string::npos, label + " diagnostic: " + err);
        YkStatus callSt = YK_OK;
        hosttest::callInt(sp, modName, "isItem", &callSt);
        HOST_EXPECT(callSt == YK_ERR_NOT_FOUND, label + " module not loaded");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    {
        YkSpace* sp = hosttest::newVmSpace();
        std::string cleanSrc = std::string("namespace ") + modName + "\npublic fun isItem(): Int = 0\n";
        HOST_REQUIRE(hosttest::loadVm(sp, modName, cleanSrc) == YK_OK);
        YkStatus st = yk_space_hot_replace_module(sp, bytes.data(), bytes.size());
        std::string err = hosttest::lastError(sp);
        HOST_EXPECT(st == YK_ERR_BAD_BYTECODE, label + " hot replace rejected");
        HOST_EXPECT(err.find("4.0") != std::string::npos && err.find(currentBytecode) != std::string::npos && err.find("rebuild") != std::string::npos, label + " hot replace diagnostic: " + err);
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyBytecode(const std::filesystem::path& dir, uint16_t major, const char* file, const char* modName, int sentinel = 13, uint16_t minor = 0) {
    const std::string version = std::to_string(major) + "." + std::to_string(minor);
    const std::string label = "Bytecode " + version + " " + file;
    std::filesystem::path p = dir / file;
    HOST_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = hosttest::readBytes(p);
    HOST_REQUIRE(bytes.size() > 8u && bytes[0] == 0x0Du && bytes[3] == 0x21u && (bytes[4] | (bytes[5] << 8u)) == major && (bytes[6] | (bytes[7] << 8u)) == minor);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = hosttest::newVmSpace();
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = hosttest::lastError(sp);
        HOST_EXPECT(st == YK_ERR_BAD_BYTECODE, label + (fromFile ? " file" : " bytes") + " cold load rejected");
        HOST_EXPECT(err.find(version) != std::string::npos && err.find(currentBytecode) != std::string::npos && err.find("rebuild") != std::string::npos, label + " diagnostic: " + err);
        YkStatus callSt = YK_OK;
        hosttest::callInt(sp, modName, "probe", &callSt);
        HOST_EXPECT(callSt == YK_ERR_NOT_FOUND, label + " module not loaded");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    {
        YkSpace* sp = hosttest::newVmSpace();
        std::string cleanSrc = std::string("namespace ") + modName + "\npublic fun probe(): Int = " + std::to_string(sentinel) + "\n";
        HOST_REQUIRE(hosttest::loadVm(sp, modName, cleanSrc) == YK_OK);
        YkStatus st = yk_space_hot_replace_module(sp, bytes.data(), bytes.size());
        std::string err = hosttest::lastError(sp);
        HOST_EXPECT(st == YK_ERR_BAD_BYTECODE, label + " hot replace rejected");
        HOST_EXPECT(err.find(version) != std::string::npos && err.find(currentBytecode) != std::string::npos && err.find("rebuild") != std::string::npos, label + " hot replace diagnostic: " + err);
        HOST_EXPECT(hosttest::callInt(sp, modName, "probe") == sentinel, label + " active version untouched");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyImage(const std::filesystem::path& dir, const std::string& abi, const char* file) {
    std::string label = std::string("B8-11 ") + file;
    std::filesystem::path p = dir / file;
    HOST_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = hosttest::readBytes(p);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = hosttest::newAotSpace();
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = hosttest::lastError(sp);
        HOST_EXPECT(st == YK_ERR_BAD_MODULE, label + (fromFile ? " file" : " bytes") + " rejected before initialization");
        HOST_EXPECT(err.find(abi) != std::string::npos && err.find(currentAbi) != std::string::npos && err.find("rebuild") != std::string::npos, label + " diagnostic: " + err);
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

} // namespace

int runArtifactsTests() {
    int before = hosttest::failures();
    const auto visibility = fixtures / "ykb15_abi32_visibility";
    expectLegacyBytecode(visibility, 15u, "annotated.ykb", "annotated");
    const auto previous = fixtures / "ykb14_abi31_entry";
    expectLegacyBytecode(previous, 14u, "previous.ykb", "previous");
    const auto legacy = fixtures / "ykb13_abi30_suspend";
    expectLegacyBytecode(legacy, 13u, "plain.ykb", "plain");
    expectLegacyBytecode(legacy, 0x4D37u, "paused.ykb", "paused", 13, 5u);
    expectLegacyBytecode(fixtures / "ykb12_abi29_context", 12u, "empty.ykb", "empty");
    expectLegacyBytecode(fixtures / "ykb11_abi28_interface", 11u, "typed.ykb", "typed");
#if !defined(_M_ARM64) && !defined(__aarch64__)
    expectLegacyImage(visibility, "32", "annotated.ykn");
    expectLegacyImage(previous, "31", "previous.ykn");
    expectLegacyImage(legacy, "30", "plain.ykn");
    expectLegacyImage(legacy, std::to_string(0x4D370005u), "paused.ykn");
    expectLegacyImage(fixtures / "ykb12_abi29_context", "29", "empty.ykn");
    expectLegacyImage(fixtures / "ykb11_abi28_interface", "28", "typed.ykn");
#endif
    expectLegacyYkb("retry_v2_0.ykb", "2.0");
    expectLegacyYkb("retry_v2_1.ykb", "2.1");
    expectLegacyV3Ykb("logical_v1_v3_0.ykb");
    expectLegacyV3Ykb("logical_v2_v3_0.ykb");
    expectLegacyV4Ykb("inferred_v1_v4_0.ykb", "hot");
    expectLegacyV4Ykb("inferred_v2_v4_0.ykb", "hot");
    expectLegacyV4Ykb("split_v1_v4_0.ykb", "zz");
    expectLegacyV4Ykb("split_v2_v4_0.ykb", "zz");
    expectLegacyBytecode(fixtures / "ykb5_abi24_storage", 5u, "w01_v1_v5_0.ykb", "zz", 7);
    expectLegacyBytecode(fixtures / "ykb5_abi24_storage", 5u, "w01_v2_v5_0.ykb", "zz", 7);
    expectLegacyBytecode(fixtures / "ykb5_abi24_storage", 5u, "w02_v1_v5_0.ykb", "rv6w2", 7);
    expectLegacyBytecode(fixtures / "ykb5_abi24_storage", 5u, "w02_v2_v5_0.ykb", "rv6w2", 7);
    expectLegacyBytecode(fixtures / "ykb6_abi25_overloads", 6u, "x01_v1_v6_0.ykb", "zz", 11);
    expectLegacyBytecode(fixtures / "ykb6_abi25_overloads", 6u, "x01_v2_v6_0.ykb", "zz", 11);
    expectLegacyBytecode(fixtures / "ykb6_abi25_overloads", 6u, "x03_v1_v6_0.ykb", "zz", 11);
    expectLegacyBytecode(fixtures / "ykb6_abi25_overloads", 6u, "x03_v2_v6_0.ykb", "zz", 11);
    expectLegacyBytecode(fixtures / "ykb7_abi26_capture", 7u, "y01_v1_v7_0.ykb", "zz");
    expectLegacyBytecode(fixtures / "ykb7_abi26_capture", 7u, "y01_v2_v7_0.ykb", "zz");
    expectLegacyBytecode(fixtures / "ykb7_abi26_capture", 7u, "y02_v1_v7_0.ykb", "zz");
    expectLegacyBytecode(fixtures / "ykb7_abi26_capture", 7u, "y02_v2_v7_0.ykb", "zz");
    for (const char* file : {"z01_when_v1_v8_0.ykb", "z01_when_v2_v8_0.ykb", "z01_owner_v1_v8_0.ykb", "z01_owner_v2_v8_0.ykb", "z01_field_v1_v8_0.ykb", "z01_field_v2_v8_0.ykb"}) {
        expectLegacyBytecode(fixtures / "ykb8_abi27_origins", 8u, file, "zz");
    }
    expectLegacyBytecode(fixtures / "ykb10_forwarding", 10u, "zz.ykb", "zz");
    for (const char* file : {"closure_v1_v9_0.ykb", "closure_v3_v9_0.ykb", "interface_v1_v9_0.ykb", "interface_v3_v9_0.ykb"}) {
        expectLegacyBytecode(fixtures / "ykb9_shared_body", 9u, file, "demo");
    }
#if !defined(_M_ARM64) && !defined(__aarch64__)
    expectLegacyYkn();
    expectLegacyV3Ykn("logical_v1_abi22_x64.ykn");
    expectLegacyV3Ykn("logical_v2_abi22_x64.ykn");
    expectLegacyImage(fixtures / "ykb4_abi23_inference", "23", "inferred_v1_abi23_x64.ykn");
    expectLegacyImage(fixtures / "ykb4_abi23_inference", "23", "inferred_v2_abi23_x64.ykn");
    expectLegacyImage(fixtures / "ykb4_abi23_inference", "23", "split_v1_abi23_x64.ykn");
    expectLegacyImage(fixtures / "ykb4_abi23_inference", "23", "split_v2_abi23_x64.ykn");
    expectLegacyImage(fixtures / "ykb5_abi24_storage", "24", "w01_v1_abi24_x64.ykn");
    expectLegacyImage(fixtures / "ykb5_abi24_storage", "24", "w01_v2_abi24_x64.ykn");
    expectLegacyImage(fixtures / "ykb5_abi24_storage", "24", "w02_v1_abi24_x64.ykn");
    expectLegacyImage(fixtures / "ykb5_abi24_storage", "24", "w02_v2_abi24_x64.ykn");
    expectLegacyImage(fixtures / "ykb6_abi25_overloads", "25", "x01_v1_abi25_x64.ykn");
    expectLegacyImage(fixtures / "ykb6_abi25_overloads", "25", "x01_v2_abi25_x64.ykn");
    expectLegacyImage(fixtures / "ykb6_abi25_overloads", "25", "x03_v1_abi25_x64.ykn");
    expectLegacyImage(fixtures / "ykb6_abi25_overloads", "25", "x03_v2_abi25_x64.ykn");
    expectLegacyImage(fixtures / "ykb7_abi26_capture", "26", "y01_v1_abi26_x64.ykn");
    expectLegacyImage(fixtures / "ykb7_abi26_capture", "26", "y01_v2_abi26_x64.ykn");
    expectLegacyImage(fixtures / "ykb7_abi26_capture", "26", "y02_v1_abi26_x64.ykn");
    expectLegacyImage(fixtures / "ykb7_abi26_capture", "26", "y02_v2_abi26_x64.ykn");
    for (const char* file : {"z01_when_v1_abi27_x64.ykn", "z01_when_v2_abi27_x64.ykn", "z01_owner_v1_abi27_x64.ykn", "z01_owner_v2_abi27_x64.ykn", "z01_field_v1_abi27_x64.ykn", "z01_field_v2_abi27_x64.ykn"}) {
        expectLegacyImage(fixtures / "ykb8_abi27_origins", "27", file);
    }
#endif
    std::vector<uint8_t> cur = hosttest::compileVm("host_art", "namespace host_art\n\npublic fun one(): Int = 1\n");
    HOST_EXPECT(cur.size() > 8u && cur[4] == YK_BYTECODE_MAJOR_VERSION && cur[5] == 0u && cur[6] == 0u && cur[7] == 0u, "B8-11 current generator writes .ykb " + currentBytecode);
    int n = hosttest::failures() - before;
    std::cerr << "[host] artifact failures: " << n << "\n";
    return n;
}
