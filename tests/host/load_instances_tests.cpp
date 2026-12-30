#include "host_groups.h"

#include "yaniko/compiler.h"
#include "yaniko/runtime.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

extern "C" void ykrt_space_debug_version_stats(const YkSpace* space, uint32_t* out_active_aot, uint32_t* out_retired_aot, uint32_t* out_retired_vm);

namespace {

int g_failures = 0;

#define LOAD_EXPECT(cond, label)                                                                                                                                                                                                               \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            ++g_failures;                                                                                                                                                                                                                      \
            std::cerr << "[load_instances] FAIL " << (label) << " (line " << __LINE__ << "): " << #cond << "\n";                                                                                                                               \
        }                                                                                                                                                                                                                                      \
    } while (false)

#define LOAD_REQUIRE(cond)                                                                                                                                                                                                                     \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            std::cerr << "[load_instances] REQUIRE FAILED at line " << __LINE__ << ": " << #cond << "\n";                                                                                                                                      \
            std::exit(1);                                                                                                                                                                                                                      \
        }                                                                                                                                                                                                                                      \
    } while (false)

enum class ReloadMode {
    AotFile,
    AotBytes,
    Vm
};

const char* modeName(ReloadMode m) {
    return m == ReloadMode::AotFile ? "aot-file" : (m == ReloadMode::AotBytes ? "aot-bytes" : "vm");
}

const char* const kRetrySrc = R"(namespace load_retry

@Native("reload.fail")
internal val FAIL: Boolean

@Native("reload.store")
internal fun store(fn: () -> Int)

@Native("reload.store_obj")
internal fun storeObj(o: AnyRef)

public interface Reader {
    internal fun read(): Int
}

internal class Probe : Reader {
    internal override fun read(): Int = code
}

internal object Counter {
    internal var n: Int = 3
}

internal var code: Int = 42
internal val RESULT: Int = setup()

internal fun setup(): Int {
    if (FAIL) {
        store { code }
        store {
            code = 5
            code
        }
        store { if (FAIL) 1 else 2 }
        store { Counter.n }
        val p = Probe()
        store { p.read() }
        storeObj(p)
        panic("first attempt")
    }
    return code
}

public fun result(): Int = RESULT

public fun readAny(x: AnyRef): Int = (x as Reader).read()

internal fun main(): Int = RESULT
)";

struct RetryHost {
    std::vector<YkClosure*> closures;
    std::vector<void*> objects;
};

RetryHost* g_retryHost = nullptr;

void nativeStore(YkSpace* space, void* args, void*) {
    YkClosure* c = nullptr;
    std::memcpy(&c, args, sizeof(c));
    if (g_retryHost != nullptr && c != nullptr) {
        yk_root_add(space, c);
        g_retryHost->closures.push_back(c);
    }
}

void nativeStoreObj(YkSpace* space, void* args, void*) {
    void* o = nullptr;
    std::memcpy(&o, args, sizeof(o));
    if (g_retryHost != nullptr && o != nullptr) {
        yk_root_add(space, o);
        g_retryHost->objects.push_back(o);
    }
}

void bindRetryNatives(YkSpace* sp) {
    static const char* const storeParams[1] = {"Fn()->Int"};
    static const char* const objParams[1] = {"AnyRef"};
    const YkHostFuncSig storeSig{0u, 1u, storeParams, "Unit"};
    const YkHostFuncSig objSig{0u, 1u, objParams, "Unit"};
    LOAD_REQUIRE(yk_space_bind_native(sp, "reload.store", nativeStore, &storeSig) == YK_OK);
    LOAD_REQUIRE(yk_space_bind_native(sp, "reload.store_obj", nativeStoreObj, &objSig) == YK_OK);
}

void writeLf(const std::filesystem::path& p, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    LOAD_REQUIRE(static_cast<bool>(ofs));
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::vector<uint8_t> readBytes(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    LOAD_REQUIRE(static_cast<bool>(ifs));
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

void runYani(const std::string& args) {
    std::string cmd = "\"" + std::string(YK_YANI_EXE_PATH) + "\" " + args;
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    LOAD_REQUIRE(CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi) != 0);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    LOAD_REQUIRE(exitCode == 0);
}

std::vector<uint8_t> compileVm(const std::string& modName, const std::string& src) {
    std::string filePath = modName + ".yk";
    YkCompileOptions opts{};
    opts.module_name = modName.c_str();
    opts.file_path = filePath.c_str();
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* res = yk_compile(&opts);
    LOAD_REQUIRE(res != nullptr);
    if (!yk_compile_succeeded(res)) {
        for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
            std::cerr << "compile diag: " << yk_compile_diag_at(res, i)->message << "\n";
        }
        LOAD_REQUIRE(false);
    }
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(res);
    return out;
}

YkSpace* newSpace(bool aotStd) {
    YkSpace* sp = yk_space_create();
    LOAD_REQUIRE(yk_space_register_std_natives(sp) == YK_OK);
    LOAD_REQUIRE(yk_space_load_module_file(sp, aotStd ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u) == YK_OK);
    return sp;
}

YkStatus provideFail(YkSpace* sp, bool fail) {
    uint8_t v = fail ? 1u : 0u;
    return yk_space_provide_val(sp, "reload.fail", "Boolean", &v, 1u);
}

YkStatus loadRetry(YkSpace* sp, ReloadMode mode, const std::string& yknPath, const std::vector<uint8_t>& yknBytes, const std::vector<uint8_t>& bc) {
    if (mode == ReloadMode::AotFile) {
        return yk_space_load_module_file(sp, yknPath.c_str(), nullptr, 0u);
    }
    if (mode == ReloadMode::AotBytes) {
        return yk_space_load_module(sp, yknBytes.data(), yknBytes.size(), nullptr, 0u);
    }
    return yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u);
}

int32_t callRetryClosure(YkSpace* sp, YkClosure* c, YkStatus* outSt) {
    const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    int32_t out = -1;
    *outSt = yk_closure_call(sp, c, &sig, nullptr, &out);
    return out;
}

YkStatus callReadAny(YkSpace* sp, void* obj, int32_t* out) {
    static const char* const params[1] = {"AnyRef"};
    const YkHostFuncSig sig{0u, 1u, params, "Int"};
    return yk_space_call(sp, "load_retry", "readAny", &sig, &obj, out);
}

void expectAllOldPanic(YkSpace* sp, const RetryHost& host, const std::string& label) {
    for (size_t i = 0; i < host.closures.size(); ++i) {
        YkStatus st = YK_OK;
        int32_t v = callRetryClosure(sp, host.closures[i], &st);
        if (st != YK_ERR_PANIC) {
            std::cerr << "[load_instances]   " << label << " closure#" << i << " status=" << st << " value=" << v << "\n";
        }
        LOAD_EXPECT(st == YK_ERR_PANIC, label + " old closure must panic");
        if (st == YK_ERR_PANIC) {
            LOAD_EXPECT(std::string(yk_space_last_error(sp)).find("failed module 'load_retry'") != std::string::npos, label + " panic names failed module");
        }
    }
}

void releaseHost(YkSpace* sp, RetryHost& host) {
    for (YkClosure* c : host.closures) {
        yk_root_remove(sp, c);
    }
    for (void* o : host.objects) {
        yk_root_remove(sp, o);
    }
    host.closures.clear();
    host.objects.clear();
}

// R02：同一空间、同一路径重装，失败实例的逃逸闭包与对象读写全局、@Native val、单例与接口分派一律确定性 panic
void runSameSpaceReload(ReloadMode mode, const std::string& yknPath, const std::vector<uint8_t>& yknBytes, const std::vector<uint8_t>& bc) {
    std::string label = std::string("R02 ") + modeName(mode);
    RetryHost host;
    g_retryHost = &host;
    YkSpace* sp = newSpace(mode != ReloadMode::Vm);
    bindRetryNatives(sp);

    for (int attempt = 0; attempt < 2; ++attempt) {
        LOAD_REQUIRE(provideFail(sp, true) == YK_OK);
        YkStatus st = loadRetry(sp, mode, yknPath, yknBytes, bc);
        LOAD_EXPECT(st == YK_ERR_PANIC, label + " failing load returns panic");
        yk_gc_collect(sp);
        expectAllOldPanic(sp, host, label + " after failure #" + std::to_string(attempt + 1));
    }
    LOAD_EXPECT(host.closures.size() == 10u && host.objects.size() == 2u, label + " escaped closures/objects captured");

    LOAD_REQUIRE(provideFail(sp, false) == YK_OK);
    YkStatus okSt = loadRetry(sp, mode, yknPath, yknBytes, bc);
    LOAD_EXPECT(okSt == YK_OK, label + " reload succeeds in same space and path");
    if (okSt != YK_OK) {
        std::cerr << "[load_instances]   reload error: " << yk_space_last_error(sp) << "\n";
    }
    yk_gc_collect(sp);
    const YkHostFuncSig resSig{0u, 0u, nullptr, "Int"};
    int32_t res = 0;
    LOAD_EXPECT(yk_space_call(sp, "load_retry", "result", &resSig, nullptr, &res) == YK_OK && res == 42, label + " new instance reads 42");
    int32_t exitCode = 0;
    LOAD_EXPECT(yk_space_call_main(sp, "load_retry", &exitCode) == YK_OK && exitCode == 42, label + " main returns 42");
    expectAllOldPanic(sp, host, label + " after reload");
    for (void* o : host.objects) {
        int32_t v = -1;
        YkStatus st = callReadAny(sp, o, &v);
        if (st != YK_ERR_PANIC) {
            std::cerr << "[load_instances]   " << label << " escaped object dispatch status=" << st << " value=" << v << "\n";
        }
        LOAD_EXPECT(st == YK_ERR_PANIC, label + " escaped object dispatch into failed instance must panic");
    }
    LOAD_EXPECT(yk_space_call(sp, "load_retry", "result", &resSig, nullptr, &res) == YK_OK && res == 42, label + " new instance unaffected by old writes");
    releaseHost(sp, host);
    yk_gc_collect(sp);
    if (mode != ReloadMode::Vm) {
        uint32_t activeAot = 0u;
        uint32_t retiredAot = 0u;
        uint32_t retiredVm = 0u;
        ykrt_space_debug_version_stats(sp, &activeAot, &retiredAot, &retiredVm);
        LOAD_EXPECT(retiredAot == 0u, label + " failed AOT instances reclaimed after unroot + GC");
    }
    yk_space_destroy(sp);
    g_retryHost = nullptr;
}

// R02：多空间共享同一映像，失败与成功实例互不串绑
void runMultiSpaceShared(ReloadMode mode, const std::string& yknPath, const std::vector<uint8_t>& yknBytes) {
    std::string label = std::string("R02 multi-space ") + modeName(mode);
    RetryHost hostA;
    YkSpace* a = newSpace(true);
    YkSpace* b = newSpace(true);
    bindRetryNatives(a);
    bindRetryNatives(b);
    g_retryHost = &hostA;
    LOAD_REQUIRE(provideFail(a, true) == YK_OK);
    LOAD_EXPECT(loadRetry(a, mode, yknPath, yknBytes, {}) == YK_ERR_PANIC, label + " space A fails");
    RetryHost hostB;
    g_retryHost = &hostB;
    LOAD_REQUIRE(provideFail(b, false) == YK_OK);
    LOAD_EXPECT(loadRetry(b, mode, yknPath, yknBytes, {}) == YK_OK, label + " space B succeeds on shared image");
    g_retryHost = &hostA;
    yk_gc_collect(a);
    yk_gc_collect(b);
    expectAllOldPanic(a, hostA, label + " A closures");
    LOAD_REQUIRE(provideFail(a, false) == YK_OK);
    LOAD_EXPECT(loadRetry(a, mode, yknPath, yknBytes, {}) == YK_OK, label + " space A reloads");
    expectAllOldPanic(a, hostA, label + " A closures after reload");
    const YkHostFuncSig resSig{0u, 0u, nullptr, "Int"};
    int32_t ra = 0;
    int32_t rb = 0;
    LOAD_EXPECT(yk_space_call(a, "load_retry", "result", &resSig, nullptr, &ra) == YK_OK && ra == 42, label + " A result");
    LOAD_EXPECT(yk_space_call(b, "load_retry", "result", &resSig, nullptr, &rb) == YK_OK && rb == 42, label + " B result");
    releaseHost(a, hostA);
    yk_space_destroy(a);
    yk_space_destroy(b);
    g_retryHost = nullptr;
}

// R02 / R07：失败实例最后的逃逸引用解除后，GC 立即归还映像，文件不再被占用
void runFileReleaseAfterGc(const std::filesystem::path& srcYkn, const std::filesystem::path& tmpDir) {
    std::string label = "R02 file release";
    std::filesystem::path copy = tmpDir / "load_retry_release.ykn";
    std::error_code ec;
    std::filesystem::copy_file(srcYkn, copy, std::filesystem::copy_options::overwrite_existing, ec);
    LOAD_REQUIRE(!ec);
    RetryHost host;
    g_retryHost = &host;
    YkSpace* sp = newSpace(true);
    bindRetryNatives(sp);
    LOAD_REQUIRE(provideFail(sp, true) == YK_OK);
    LOAD_EXPECT(yk_space_load_module_file(sp, copy.string().c_str(), nullptr, 0u) == YK_ERR_PANIC, label + " failing load");
    yk_gc_collect(sp);
    LOAD_EXPECT(DeleteFileW(copy.wstring().c_str()) == 0, label + " image stays mapped while escaped closures are rooted");
    expectAllOldPanic(sp, host, label);
    releaseHost(sp, host);
    yk_gc_collect(sp);
    BOOL deleted = DeleteFileW(copy.wstring().c_str());
    if (!deleted) {
        std::cerr << "[load_instances]   DeleteFileW error " << GetLastError() << "\n";
    }
    LOAD_EXPECT(deleted != 0, label + " GC releases failed instance image so the file can be deleted");
    yk_space_destroy(sp);
    g_retryHost = nullptr;
}

std::string churnVersion(int i) {
    // 热替换 B：保留既有 res 顶层变量并仅改写函数体与新增字符串常量（删除既有变量另行验证拒绝）
    std::string s = "namespace load_churn\n\n@Native(\"reload.make_res\")\ninternal fun makeRes(tag: Int): NativeHandle\n\n";
    s += "internal val res: NativeHandle = makeRes(0)\n\n";
    s += "public fun label(): String = \"" + std::string(2048, 'a') + std::to_string(i) + "\"\n\n";
    s += "public fun probe(): Int = " + std::to_string(i) + "\n";
    return s;
}

int g_liveRes = 0;

void nativeMakeRes(YkSpace* space, void* args, void* ret) {
    int32_t tag = 0;
    std::memcpy(&tag, args, sizeof(tag));
    ++g_liveRes;
    YkNativeHandle* h = yk_native_handle_new(space, 0xB207ULL, reinterpret_cast<void*>(static_cast<intptr_t>(tag + 1)), [](void*) { --g_liveRes; });
    std::memcpy(ret, &h, sizeof(h));
}

struct ChurnSample {
    size_t objects = 0;
    size_t bytes = 0;
    uint32_t retiredVm = 0;
    int liveRes = 0;
};

ChurnSample sampleChurn(YkSpace* sp) {
    yk_gc_collect(sp);
    yk_gc_collect(sp);
    YkGcStats s{};
    yk_gc_stats(sp, &s);
    ChurnSample out;
    out.objects = s.live_objects;
    out.bytes = s.live_bytes;
    uint32_t a = 0u;
    uint32_t r = 0u;
    ykrt_space_debug_version_stats(sp, &a, &r, &out.retiredVm);
    out.liveRes = g_liveRes;
    return out;
}

// R07：无旧引用时反复热替换含 2 KiB 字符串与原生资源的模块，存活对象、字节、退役版本与原生资源均不随版本数线性增长
void runNoReferenceChurn() {
    std::string label = "R07 churn";
    g_liveRes = 0;
    YkSpace* sp = newSpace(false);
    static const char* const resParams[1] = {"Int"};
    const YkHostFuncSig resSig{0u, 1u, resParams, "NativeHandle"};
    LOAD_REQUIRE(yk_space_bind_native(sp, "reload.make_res", nativeMakeRes, &resSig) == YK_OK);
    auto v0 = compileVm("load_churn", churnVersion(0));
    LOAD_REQUIRE(yk_space_load_module(sp, v0.data(), v0.size(), nullptr, 0u) == YK_OK);
    ChurnSample warm{};
    for (int i = 1; i <= 40; ++i) {
        auto bc = compileVm("load_churn", churnVersion(i));
        YkStatus st = yk_space_hot_replace_module(sp, bc.data(), bc.size());
        if (st != YK_OK) {
            std::cerr << "[load_instances]   hot replace " << i << " failed: " << yk_space_last_error(sp) << "\n";
        }
        LOAD_REQUIRE(st == YK_OK);
        if (i % 10 == 0) {
            ChurnSample s = sampleChurn(sp);
            std::cerr << "[load_instances]   R07 round " << i << ": objects=" << s.objects << " bytes=" << s.bytes << " retiredVm=" << s.retiredVm << " liveRes=" << s.liveRes << "\n";
            if (i == 10) {
                warm = s;
            } else {
                LOAD_EXPECT(s.objects <= warm.objects && s.bytes <= warm.bytes, label + " live heap does not grow with version count");
            }
            LOAD_EXPECT(s.retiredVm == 0u, label + " retired versions reclaimed when unreferenced");
            LOAD_EXPECT(s.liveRes <= 1, label + " native resources of dropped versions are finalized");
        }
    }
    // 热替换 B：删除既有顶层变量 res 被静态拒绝
    {
        const std::string delSrc =
            "namespace load_churn\n\n@Native(\"reload.make_res\")\ninternal fun makeRes(tag: Int): NativeHandle\n\ninternal val res99: NativeHandle = makeRes(99)\n\npublic fun label(): String = \"x\"\n\npublic fun probe(): Int = 99\n";
        auto delBc = compileVm("load_churn", delSrc);
        LOAD_EXPECT(yk_space_hot_replace_module(sp, delBc.data(), delBc.size()) == YK_ERR_BAD_MODULE, label + " deleting top-level variable rejected");
    }
    const YkHostFuncSig probeSig{0u, 0u, nullptr, "Int"};
    int32_t p = 0;
    LOAD_EXPECT(yk_space_call(sp, "load_churn", "probe", &probeSig, nullptr, &p) == YK_OK && p == 40, label + " latest version active");
    yk_space_destroy(sp);
}

std::string heldVersion(int i, bool incompatCapture) {
    std::string s = "namespace load_held\n\n@Native(\"reload.unroot_gc\")\ninternal fun unrootAndGc()\n\n";
    s += "internal fun helper(): Int = \"xyz\".length * 100\n\n";
    if (i == 0 || !incompatCapture) {
        s += "public fun makeClo(): () -> Int {\n    val s = \"" + std::string(2048, 'b') + "\"\n    return { s.length + 1 + " + std::to_string(i) + " }\n}\n\n";
        s += "public fun makeSelf(): () -> Int {\n    val k = 1\n    return {\n        unrootAndGc()\n        helper() + k + " + std::to_string(i) + "\n    }\n}\n\n";
    } else {
        s += "public fun makeClo(): () -> Int {\n    val s = \"" + std::string(2048, 'b') + "\"\n    val t = 7\n    return { s.length + t }\n}\n\n";
        s += "public fun makeSelf(): () -> Int {\n    val k = 2\n    val j = 3\n    return {\n        unrootAndGc()\n        helper() + k + j\n    }\n}\n\n";
    }
    s += "public fun gen(): Int = " + std::to_string(i) + "\n";
    return s;
}

YkClosure* g_selfClo = nullptr;
int g_unrootCalls = 0;

void nativeUnrootGc(YkSpace* space, void*, void*) {
    ++g_unrootCalls;
    if (g_selfClo != nullptr) {
        yk_root_remove(space, g_selfClo);
        g_selfClo = nullptr;
    }
    yk_gc_collect(space);
}

// R07（热替换 B）：不兼容闭包捕获修改被静态拒绝并保留 V0；兼容改体后存量闭包迁移至最新版本且无退役版本堆积，自解根 GC 仍安全
void runHeldIncompatibleClosure() {
    std::string label = "R07 held closure";
    YkSpace* sp = newSpace(false);
    const YkHostFuncSig unrootSig{0u, 0u, nullptr, "Unit"};
    LOAD_REQUIRE(yk_space_bind_native(sp, "reload.unroot_gc", nativeUnrootGc, &unrootSig) == YK_OK);
    auto v0 = compileVm("load_held", heldVersion(0, false));
    LOAD_REQUIRE(yk_space_load_module(sp, v0.data(), v0.size(), nullptr, 0u) == YK_OK);
    const YkHostFuncSig makeSig{0u, 0u, nullptr, "Fn()->Int"};
    YkClosure* held = nullptr;
    YkClosure* self = nullptr;
    LOAD_REQUIRE(yk_space_call(sp, "load_held", "makeClo", &makeSig, nullptr, &held) == YK_OK && held != nullptr);
    yk_root_add(sp, held);
    LOAD_REQUIRE(yk_space_call(sp, "load_held", "makeSelf", &makeSig, nullptr, &self) == YK_OK && self != nullptr);
    yk_root_add(sp, self);
    // 反例：改变闭包捕获集合必须被热替换 B 静态拒绝
    {
        auto badBc = compileVm("load_held", heldVersion(1, true));
        LOAD_EXPECT(yk_space_hot_replace_module(sp, badBc.data(), badBc.size()) == YK_ERR_BAD_MODULE, label + " incompatible capture change rejected");
        YkStatus cst = YK_OK;
        LOAD_EXPECT(callRetryClosure(sp, held, &cst) == 2049 && cst == YK_OK, label + " V0 closure intact after rejection");
    }
    // 正例：兼容改体多代替换后存量闭包跟随新版执行，不保留多余退役版本
    for (int i = 1; i <= 6; ++i) {
        auto bc = compileVm("load_held", heldVersion(i, false));
        YkStatus st = yk_space_hot_replace_module(sp, bc.data(), bc.size());
        if (st != YK_OK) {
            std::cerr << "[load_instances]   held hot replace " << i << " failed: " << yk_space_last_error(sp) << "\n";
        }
        LOAD_REQUIRE(st == YK_OK);
        yk_gc_collect(sp);
        uint32_t a = 0u;
        uint32_t r = 0u;
        uint32_t retiredVm = 0u;
        ykrt_space_debug_version_stats(sp, &a, &r, &retiredVm);
        LOAD_EXPECT(retiredVm == 0u, label + " compatible closure migration leaves zero retired versions");
        YkStatus cst = YK_OK;
        int32_t v = callRetryClosure(sp, held, &cst);
        LOAD_EXPECT(cst == YK_OK && v == 2049 + i, label + " compatible closure runs latest body");
    }
    g_selfClo = self;
    g_unrootCalls = 0;
    YkStatus sst = YK_OK;
    int32_t sv = callRetryClosure(sp, self, &sst);
    LOAD_EXPECT(sst == YK_OK && sv == 307 && g_unrootCalls == 1, label + " self-unroot mid execution then GC stays memory safe");
    yk_root_remove(sp, held);
    yk_gc_collect(sp);
    uint32_t a = 0u;
    uint32_t r = 0u;
    uint32_t retiredVm = 99u;
    ykrt_space_debug_version_stats(sp, &a, &r, &retiredVm);
    LOAD_EXPECT(retiredVm == 0u, label + " zero retired versions after last reference released");
    const YkHostFuncSig genSig{0u, 0u, nullptr, "Int"};
    int32_t g = 0;
    LOAD_EXPECT(yk_space_call(sp, "load_held", "gen", &genSig, nullptr, &g) == YK_OK && g == 6, label + " current version active");
    yk_space_destroy(sp);
}

int runSelfChild(const std::string& exePath, const std::string& args) {
    std::string cmd = "\"" + exePath + "\" " + args;
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    LOAD_REQUIRE(CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi) != 0);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exitCode);
}

} // namespace

int runLoadAcgChild(const char* yknPath) {
    PROCESS_MITIGATION_DYNAMIC_CODE_POLICY policy{};
    policy.ProhibitDynamicCode = 1;
    if (!SetProcessMitigationPolicy(ProcessDynamicCodePolicy, &policy, sizeof(policy))) {
        std::cerr << "SetProcessMitigationPolicy failed: " << GetLastError() << "\n";
        return 2;
    }
    g_failures = 0;
    runSameSpaceReload(ReloadMode::AotFile, yknPath, {}, {});
    return g_failures == 0 ? 0 : 3;
}

int runLoadInstancesTests(const char* selfExe) {
    g_failures = 0;
    std::error_code ec;
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path(ec) / ("yk_load_instances_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);
    writeLf(tmpDir / "load_retry" / "yaniko.module.yaml", "name: load_retry\n");
    writeLf(tmpDir / "load_retry" / "src" / "Retry.yk", kRetrySrc);
    std::filesystem::path outDir = tmpDir / "out";
    std::filesystem::create_directories(outDir, ec);
    runYani("build --aot \"" + (tmpDir / "load_retry").string() + "\" --out \"" + outDir.string() + "\"");
    std::filesystem::path ykn = outDir / "load_retry.ykn";
    LOAD_REQUIRE(std::filesystem::exists(ykn));
    std::vector<uint8_t> yknBytes = readBytes(ykn);
    std::vector<uint8_t> bc = compileVm("load_retry", kRetrySrc);

    for (ReloadMode mode : {ReloadMode::AotFile, ReloadMode::AotBytes, ReloadMode::Vm}) {
        runSameSpaceReload(mode, ykn.string(), yknBytes, bc);
    }
    runMultiSpaceShared(ReloadMode::AotFile, ykn.string(), yknBytes);
    runMultiSpaceShared(ReloadMode::AotBytes, ykn.string(), yknBytes);
    runFileReleaseAfterGc(ykn, tmpDir);
    int acgRc = runSelfChild(selfExe, "--child-load-acg \"" + ykn.string() + "\"");
    LOAD_EXPECT(acgRc == 0, std::string("R02 ACG child file reload"));
    runNoReferenceChurn();
    runHeldIncompatibleClosure();

    std::filesystem::remove_all(tmpDir, ec);
    std::cerr << "[load_instances] R02/R07 regression failures: " << g_failures << "\n";
    return g_failures;
}
