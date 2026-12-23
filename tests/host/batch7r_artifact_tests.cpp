#include "batch7_common.hpp"
#include "batch7r_tests.h"

/*
 * T02 / B8-11：.ykb 2.x/3.0/4.0/5.0/6.0/7.0/8.0/9.0/10.0 与 ABI 21/22/23/24/25/26/27 映像缺少执行资格、构造状态、完整逻辑泛型契约、无序号捕获身份、未证契约标记、声明级形参归属或共享泛型体局部及传递关系证明，不能证明等价，因而按不兼容处理：
 * 冷装载（文件与字节）与热替换都在读取版本相关内容或执行初始化前拒绝；当前生成端产出 .ykb 11.0 与 ABI 28
 */

namespace {

std::filesystem::path fixtureDir() {
    return std::filesystem::path(YK_HOST_MOD_PATH).parent_path().parent_path() / "fixtures" / "legacy_m6_b7";
}

std::filesystem::path fixtureDirB7r() {
    return std::filesystem::path(YK_HOST_MOD_PATH).parent_path().parent_path() / "fixtures" / "legacy_m6_b7r";
}

std::filesystem::path fixtureDirB8() {
    return std::filesystem::path(YK_HOST_MOD_PATH).parent_path().parent_path() / "fixtures" / "legacy_m6_b8";
}

std::filesystem::path fixtureDirRv6() {
    return std::filesystem::path(YK_HOST_MOD_PATH).parent_path().parent_path() / "fixtures" / "legacy_m6_rv6";
}

std::filesystem::path fixtureDirRv7() {
    return std::filesystem::path(YK_HOST_MOD_PATH).parent_path().parent_path() / "fixtures" / "legacy_m6_rv7";
}

std::filesystem::path fixtureDirRv8() {
    return std::filesystem::path(YK_HOST_MOD_PATH).parent_path().parent_path() / "fixtures" / "legacy_m6_rv8";
}

std::filesystem::path fixtureDirRv9() {
    return std::filesystem::path(YK_HOST_MOD_PATH).parent_path().parent_path() / "fixtures" / "legacy_m6_rv9";
}

std::filesystem::path fixtureDirRv10() {
    return std::filesystem::path(YK_HOST_MOD_PATH).parent_path().parent_path() / "fixtures" / "legacy_m6_rv10";
}

void bindRetryNatives(YkSpace* sp) {
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    B7_REQUIRE(yk_space_bind_native(sp, "audit.save", [](YkSpace*, void*, void*) {}, &saveSig) == YK_OK);
    uint8_t fail = 0u;
    B7_REQUIRE(yk_space_provide_val(sp, "audit.fail", "Boolean", &fail, 1u) == YK_OK);
}

void expectLegacyYkb(const char* file, const char* version) {
    std::string label = std::string("T02 ") + file;
    std::filesystem::path p = fixtureDir() / file;
    B7_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = b7::readBytes(p);
    B7_REQUIRE(bytes.size() > 8u && bytes[0] == 0x0Du && bytes[3] == 0x21u && bytes[4] == 2u);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = b7::newVmSpace();
        bindRetryNatives(sp);
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_BYTECODE, label + (fromFile ? " file" : " bytes") + " cold load rejected");
        B7_EXPECT(err.find(version) != std::string::npos && err.find("11.0") != std::string::npos && err.find("rebuild") != std::string::npos, label + " diagnostic: " + err);
        YkStatus callSt = YK_OK;
        b7::callInt(sp, "retry", "fresh", &callSt);
        B7_EXPECT(callSt == YK_ERR_NOT_FOUND, label + " module not loaded");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    {
        YkSpace* sp = b7::newVmSpace();
        bindRetryNatives(sp);
        std::vector<uint8_t> srcBytes = b7::readBytes(fixtureDir() / "retry.yk");
        std::string src(srcBytes.begin(), srcBytes.end());
        B7_REQUIRE(b7::loadVm(sp, "retry", src) == YK_OK);
        B7_EXPECT(b7::callInt(sp, "retry", "fresh") == 42, label + " current build loads");
        YkStatus st = yk_space_hot_replace_module(sp, bytes.data(), bytes.size());
        B7_EXPECT(st == YK_ERR_BAD_BYTECODE, label + " hot replace rejected");
        B7_EXPECT(b7::lastError(sp).find(version) != std::string::npos, label + " hot replace diagnostic: " + b7::lastError(sp));
        B7_EXPECT(b7::callInt(sp, "retry", "fresh") == 42, label + " active version untouched");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyYkn() {
    std::string label = "T02 retry_abi21_x64.ykn";
    std::filesystem::path p = fixtureDir() / "retry_abi21_x64.ykn";
    B7_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = b7::readBytes(p);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = b7::newAotSpace();
        bindRetryNatives(sp);
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_MODULE, label + (fromFile ? " file" : " bytes") + " rejected before initialization");
        B7_EXPECT(err.find("21") != std::string::npos && err.find("28") != std::string::npos, label + " diagnostic: " + err);
        YkStatus callSt = YK_OK;
        b7::callInt(sp, "retry", "fresh", &callSt);
        B7_EXPECT(callSt == YK_ERR_NOT_FOUND, label + " module not loaded");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void bindLogicalNatives(YkSpace* sp, int* ticks) {
    const char* anyT = "AnyRef";
    const YkHostFuncSig saveSig{0u, 1u, &anyT, "Unit"};
    const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
    B7_REQUIRE(yk_space_set_host_context(sp, ticks, ticks, nullptr) == YK_OK);
    B7_REQUIRE(yk_space_bind_native(sp, "zz.save", [](YkSpace*, void*, void*) {}, &saveSig) == YK_OK);
    B7_REQUIRE(yk_space_bind_native(
                   sp, "zz.tick",
                   [](YkSpace* s, void*, void* ret) {
                       int32_t v = 1;
                       (void)s;
                       std::memcpy(ret, &v, sizeof(v));
                   },
                   &tickSig) == YK_OK);
}

void expectLegacyB7rYkb(const char* file) {
    std::string label = std::string("U01/B8-11 ") + file;
    std::filesystem::path p = fixtureDirB7r() / file;
    B7_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = b7::readBytes(p);
    B7_REQUIRE(bytes.size() > 8u && bytes[0] == 0x0Du && bytes[3] == 0x21u && bytes[4] == 3u && bytes[5] == 0u);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = b7::newVmSpace();
        int ticks = 0;
        bindLogicalNatives(sp, &ticks);
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_BYTECODE, label + (fromFile ? " file" : " bytes") + " cold load rejected");
        B7_EXPECT(err.find("3.0") != std::string::npos && err.find("11.0") != std::string::npos && err.find("rebuild") != std::string::npos, label + " diagnostic: " + err);
        YkStatus callSt = YK_OK;
        b7::callInt(sp, "zz", "isItem", &callSt);
        B7_EXPECT(callSt == YK_ERR_NOT_FOUND, label + " module not loaded");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    {
        YkSpace* sp = b7::newVmSpace();
        int ticks = 0;
        bindLogicalNatives(sp, &ticks);
        std::vector<uint8_t> srcBytes = b7::readBytes(fixtureDirB7r() / "logical_v2.yk");
        std::string src(srcBytes.begin(), srcBytes.end());
        B7_REQUIRE(b7::loadVm(sp, "zz", src) == YK_OK);
        YkStatus st = yk_space_hot_replace_module(sp, bytes.data(), bytes.size());
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_BYTECODE, label + " hot replace rejected");
        B7_EXPECT(err.find("3.0") != std::string::npos && err.find("11.0") != std::string::npos && err.find("rebuild") != std::string::npos, label + " hot replace diagnostic: " + err);
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyB7rYkn(const char* file) {
    std::string label = std::string("U01/B8-11 ") + file;
    std::filesystem::path p = fixtureDirB7r() / file;
    B7_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = b7::readBytes(p);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = b7::newAotSpace();
        int ticks = 0;
        bindLogicalNatives(sp, &ticks);
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_MODULE, label + (fromFile ? " file" : " bytes") + " rejected before initialization");
        B7_EXPECT(err.find("22") != std::string::npos && err.find("28") != std::string::npos, label + " diagnostic: " + err);
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyB8Ykb(const char* file, const char* modName) {
    std::string label = std::string("B8-11 ") + file;
    std::filesystem::path p = fixtureDirB8() / file;
    B7_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = b7::readBytes(p);
    B7_REQUIRE(bytes.size() > 8u && bytes[0] == 0x0Du && bytes[3] == 0x21u && bytes[4] == 4u && bytes[5] == 0u);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = b7::newVmSpace();
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_BYTECODE, label + (fromFile ? " file" : " bytes") + " cold load rejected");
        B7_EXPECT(err.find("4.0") != std::string::npos && err.find("11.0") != std::string::npos && err.find("rebuild") != std::string::npos, label + " diagnostic: " + err);
        YkStatus callSt = YK_OK;
        b7::callInt(sp, modName, "isItem", &callSt);
        B7_EXPECT(callSt == YK_ERR_NOT_FOUND, label + " module not loaded");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    {
        YkSpace* sp = b7::newVmSpace();
        std::string cleanSrc = std::string("namespace ") + modName + "\npublic fun isItem(): Int = 0\n";
        B7_REQUIRE(b7::loadVm(sp, modName, cleanSrc) == YK_OK);
        YkStatus st = yk_space_hot_replace_module(sp, bytes.data(), bytes.size());
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_BYTECODE, label + " hot replace rejected");
        B7_EXPECT(err.find("4.0") != std::string::npos && err.find("11.0") != std::string::npos && err.find("rebuild") != std::string::npos, label + " hot replace diagnostic: " + err);
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyB8Ykn(const char* file) {
    std::string label = std::string("B8-11 ") + file;
    std::filesystem::path p = fixtureDirB8() / file;
    B7_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = b7::readBytes(p);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = b7::newAotSpace();
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_MODULE, label + (fromFile ? " file" : " bytes") + " rejected before initialization");
        B7_EXPECT(err.find("23") != std::string::npos && err.find("28") != std::string::npos, label + " diagnostic: " + err);
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyRv6Ykb(const char* file, const char* modName) {
    std::string label = std::string("RV6/B8-11 ") + file;
    std::filesystem::path p = fixtureDirRv6() / file;
    B7_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = b7::readBytes(p);
    B7_REQUIRE(bytes.size() > 8u && bytes[0] == 0x0Du && bytes[3] == 0x21u && bytes[4] == 5u && bytes[5] == 0u);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = b7::newVmSpace();
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_BYTECODE, label + (fromFile ? " file" : " bytes") + " cold load rejected");
        B7_EXPECT(err.find("5.0") != std::string::npos && err.find("11.0") != std::string::npos && err.find("rebuild") != std::string::npos, label + " diagnostic: " + err);
        YkStatus callSt = YK_OK;
        b7::callInt(sp, modName, "probe", &callSt);
        B7_EXPECT(callSt == YK_ERR_NOT_FOUND, label + " module not loaded");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    {
        YkSpace* sp = b7::newVmSpace();
        std::string cleanSrc = std::string("namespace ") + modName + "\npublic fun probe(): Int = 7\n";
        B7_REQUIRE(b7::loadVm(sp, modName, cleanSrc) == YK_OK);
        YkStatus st = yk_space_hot_replace_module(sp, bytes.data(), bytes.size());
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_BYTECODE, label + " hot replace rejected");
        B7_EXPECT(err.find("5.0") != std::string::npos && err.find("11.0") != std::string::npos && err.find("rebuild") != std::string::npos, label + " hot replace diagnostic: " + err);
        B7_EXPECT(b7::callInt(sp, modName, "probe") == 7, label + " active version untouched");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyRv6Ykn(const char* file) {
    std::string label = std::string("RV6/B8-11 ") + file;
    std::filesystem::path p = fixtureDirRv6() / file;
    B7_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = b7::readBytes(p);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = b7::newAotSpace();
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_MODULE, label + (fromFile ? " file" : " bytes") + " rejected before initialization");
        B7_EXPECT(err.find("24") != std::string::npos && err.find("28") != std::string::npos, label + " diagnostic: " + err);
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyRv7Ykb(const char* file, const char* modName) {
    std::string label = std::string("RV7/B8-11 ") + file;
    std::filesystem::path p = fixtureDirRv7() / file;
    B7_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = b7::readBytes(p);
    B7_REQUIRE(bytes.size() > 8u && bytes[0] == 0x0Du && bytes[3] == 0x21u && bytes[4] == 6u && bytes[5] == 0u);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = b7::newVmSpace();
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_BYTECODE, label + (fromFile ? " file" : " bytes") + " cold load rejected");
        B7_EXPECT(err.find("6.0") != std::string::npos && err.find("11.0") != std::string::npos && err.find("rebuild") != std::string::npos, label + " diagnostic: " + err);
        YkStatus callSt = YK_OK;
        b7::callInt(sp, modName, "probe", &callSt);
        B7_EXPECT(callSt == YK_ERR_NOT_FOUND, label + " module not loaded");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    {
        YkSpace* sp = b7::newVmSpace();
        std::string cleanSrc = std::string("namespace ") + modName + "\npublic fun probe(): Int = 11\n";
        B7_REQUIRE(b7::loadVm(sp, modName, cleanSrc) == YK_OK);
        YkStatus st = yk_space_hot_replace_module(sp, bytes.data(), bytes.size());
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_BYTECODE, label + " hot replace rejected");
        B7_EXPECT(err.find("6.0") != std::string::npos && err.find("11.0") != std::string::npos && err.find("rebuild") != std::string::npos, label + " hot replace diagnostic: " + err);
        B7_EXPECT(b7::callInt(sp, modName, "probe") == 11, label + " active version untouched");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyRv7Ykn(const char* file) {
    std::string label = std::string("RV7/B8-11 ") + file;
    std::filesystem::path p = fixtureDirRv7() / file;
    B7_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = b7::readBytes(p);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = b7::newAotSpace();
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_MODULE, label + (fromFile ? " file" : " bytes") + " rejected before initialization");
        B7_EXPECT(err.find("25") != std::string::npos && err.find("28") != std::string::npos, label + " diagnostic: " + err);
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

// 核对冻结样本确为指定旧主版本，且冷装载与热替换都在头部拒绝并给出两端版本
void expectLegacyRvYkb(const char* tag, const std::filesystem::path& dir, uint8_t major, const char* file, const char* modName) {
    std::string label = std::string(tag) + "/B8-11 " + file;
    const std::string version = std::to_string(major) + ".0";
    std::filesystem::path p = dir / file;
    B7_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = b7::readBytes(p);
    B7_REQUIRE(bytes.size() > 8u && bytes[0] == 0x0Du && bytes[3] == 0x21u && bytes[4] == major && bytes[5] == 0u);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = b7::newVmSpace();
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_BYTECODE, label + (fromFile ? " file" : " bytes") + " cold load rejected");
        B7_EXPECT(err.find(version) != std::string::npos && err.find("11.0") != std::string::npos && err.find("rebuild") != std::string::npos, label + " diagnostic: " + err);
        YkStatus callSt = YK_OK;
        b7::callInt(sp, modName, "probe", &callSt);
        B7_EXPECT(callSt == YK_ERR_NOT_FOUND, label + " module not loaded");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    {
        YkSpace* sp = b7::newVmSpace();
        std::string cleanSrc = std::string("namespace ") + modName + "\npublic fun probe(): Int = 13\n";
        B7_REQUIRE(b7::loadVm(sp, modName, cleanSrc) == YK_OK);
        YkStatus st = yk_space_hot_replace_module(sp, bytes.data(), bytes.size());
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_BYTECODE, label + " hot replace rejected");
        B7_EXPECT(err.find(version) != std::string::npos && err.find("11.0") != std::string::npos && err.find("rebuild") != std::string::npos, label + " hot replace diagnostic: " + err);
        B7_EXPECT(b7::callInt(sp, modName, "probe") == 13, label + " active version untouched");
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyRv8Ykb(const char* file, const char* modName) {
    expectLegacyRvYkb("RV8", fixtureDirRv8(), 7u, file, modName);
}

// Z01：8.0 样本的捕获键与字段键形似合法且不带未证标志，只能凭主版本整体拒绝
void expectLegacyRv9Ykb(const char* file, const char* modName) {
    expectLegacyRvYkb("RV9", fixtureDirRv9(), 8u, file, modName);
}

// R13：9.0 样本不含 YK_YKB_FFLAG_UNPROVEN_BODY 标记，未证共享泛型体改写只能凭主版本整体拒绝
void expectLegacyRv10Ykb(const char* file, const char* modName) {
    expectLegacyRvYkb("RV10", fixtureDirRv10(), 9u, file, modName);
}

void expectLegacyRv9Ykn(const char* file) {
    std::string label = std::string("RV9/B8-11 ") + file;
    std::filesystem::path p = fixtureDirRv9() / file;
    B7_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = b7::readBytes(p);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = b7::newAotSpace();
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_MODULE, label + (fromFile ? " file" : " bytes") + " rejected before initialization");
        B7_EXPECT(err.find("27") != std::string::npos && err.find("28") != std::string::npos, label + " diagnostic: " + err);
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void expectLegacyRv8Ykn(const char* file) {
    std::string label = std::string("RV8/B8-11 ") + file;
    std::filesystem::path p = fixtureDirRv8() / file;
    B7_REQUIRE(std::filesystem::exists(p));
    std::vector<uint8_t> bytes = b7::readBytes(p);
    for (bool fromFile : {true, false}) {
        YkSpace* sp = b7::newAotSpace();
        YkStatus st = fromFile ? yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u) : yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u);
        std::string err = b7::lastError(sp);
        B7_EXPECT(st == YK_ERR_BAD_MODULE, label + (fromFile ? " file" : " bytes") + " rejected before initialization");
        B7_EXPECT(err.find("26") != std::string::npos && err.find("28") != std::string::npos, label + " diagnostic: " + err);
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

} // namespace

int runBatch7rArtifactTests() {
    int before = b7::failures();
    expectLegacyYkb("retry_v2_0.ykb", "2.0");
    expectLegacyYkb("retry_v2_1.ykb", "2.1");
    expectLegacyB7rYkb("logical_v1_v3_0.ykb");
    expectLegacyB7rYkb("logical_v2_v3_0.ykb");
    expectLegacyB8Ykb("inferred_v1_v4_0.ykb", "hot");
    expectLegacyB8Ykb("inferred_v2_v4_0.ykb", "hot");
    expectLegacyB8Ykb("split_v1_v4_0.ykb", "zz");
    expectLegacyB8Ykb("split_v2_v4_0.ykb", "zz");
    expectLegacyRv6Ykb("w01_v1_v5_0.ykb", "zz");
    expectLegacyRv6Ykb("w01_v2_v5_0.ykb", "zz");
    expectLegacyRv6Ykb("w02_v1_v5_0.ykb", "rv6w2");
    expectLegacyRv6Ykb("w02_v2_v5_0.ykb", "rv6w2");
    expectLegacyRv7Ykb("x01_v1_v6_0.ykb", "zz");
    expectLegacyRv7Ykb("x01_v2_v6_0.ykb", "zz");
    expectLegacyRv7Ykb("x03_v1_v6_0.ykb", "zz");
    expectLegacyRv7Ykb("x03_v2_v6_0.ykb", "zz");
    expectLegacyRv8Ykb("y01_v1_v7_0.ykb", "zz");
    expectLegacyRv8Ykb("y01_v2_v7_0.ykb", "zz");
    expectLegacyRv8Ykb("y02_v1_v7_0.ykb", "zz");
    expectLegacyRv8Ykb("y02_v2_v7_0.ykb", "zz");
    for (const char* file : {"z01_when_v1_v8_0.ykb", "z01_when_v2_v8_0.ykb", "z01_owner_v1_v8_0.ykb", "z01_owner_v2_v8_0.ykb", "z01_field_v1_v8_0.ykb", "z01_field_v2_v8_0.ykb"}) {
        expectLegacyRv9Ykb(file, "zz");
    }
    expectLegacyRvYkb("RV13", fixtureDirRv10().parent_path() / "legacy_m6_rv13", 10u, "zz.ykb", "zz");
    for (const char* file : {"closure_v1_v9_0.ykb", "closure_v3_v9_0.ykb", "interface_v1_v9_0.ykb", "interface_v3_v9_0.ykb"}) {
        expectLegacyRv10Ykb(file, "demo");
    }
#if !defined(_M_ARM64) && !defined(__aarch64__)
    expectLegacyYkn();
    expectLegacyB7rYkn("logical_v1_abi22_x64.ykn");
    expectLegacyB7rYkn("logical_v2_abi22_x64.ykn");
    expectLegacyB8Ykn("inferred_v1_abi23_x64.ykn");
    expectLegacyB8Ykn("inferred_v2_abi23_x64.ykn");
    expectLegacyB8Ykn("split_v1_abi23_x64.ykn");
    expectLegacyB8Ykn("split_v2_abi23_x64.ykn");
    expectLegacyRv6Ykn("w01_v1_abi24_x64.ykn");
    expectLegacyRv6Ykn("w01_v2_abi24_x64.ykn");
    expectLegacyRv6Ykn("w02_v1_abi24_x64.ykn");
    expectLegacyRv6Ykn("w02_v2_abi24_x64.ykn");
    expectLegacyRv7Ykn("x01_v1_abi25_x64.ykn");
    expectLegacyRv7Ykn("x01_v2_abi25_x64.ykn");
    expectLegacyRv7Ykn("x03_v1_abi25_x64.ykn");
    expectLegacyRv7Ykn("x03_v2_abi25_x64.ykn");
    expectLegacyRv8Ykn("y01_v1_abi26_x64.ykn");
    expectLegacyRv8Ykn("y01_v2_abi26_x64.ykn");
    expectLegacyRv8Ykn("y02_v1_abi26_x64.ykn");
    expectLegacyRv8Ykn("y02_v2_abi26_x64.ykn");
    for (const char* file : {"z01_when_v1_abi27_x64.ykn", "z01_when_v2_abi27_x64.ykn", "z01_owner_v1_abi27_x64.ykn", "z01_owner_v2_abi27_x64.ykn", "z01_field_v1_abi27_x64.ykn", "z01_field_v2_abi27_x64.ykn"}) {
        expectLegacyRv9Ykn(file);
    }
#endif
    std::vector<uint8_t> cur = b7::compileVm("b7art", "namespace b7art\n\npublic fun one(): Int = 1\n");
    B7_EXPECT(cur.size() > 8u && cur[4] == 11u && cur[5] == 0u && cur[6] == 0u && cur[7] == 0u, "B8-11 current generator writes .ykb 11.0");
    int n = b7::failures() - before;
    std::cerr << "[batch7r] artifact failures: " << n << "\n";
    return n;
}
