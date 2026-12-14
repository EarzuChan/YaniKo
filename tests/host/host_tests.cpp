#include "yaniko/aot.h"
#include "yaniko/bind.hpp"
#include "yaniko/compiler.h"
#include "yaniko/runtime.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

enum class LoadMode {
    AotFile,
    AotBytes,
    VmBytes
};

struct HostPoint {
    int32_t x;
    int32_t y;
};

int32_t cppAdd(int32_t a, int32_t b) {
    return a + b;
}

int32_t cppMul(int32_t a, int32_t b) {
    return a * b;
}

HostPoint cppFlipPoint(HostPoint p, int32_t scale) {
    return HostPoint{p.y * scale, p.x * scale};
}

std::string cppGreet(YkSpace* /*space*/, std::string_view name, int32_t count) {
    return "hi " + std::string(name) + " #" + std::to_string(count);
}

void cppCallYkPanic(YkSpace* space) {
    yk_panic(space, "panic inside native callback");
}

int32_t cppReenterAndPanic(YkSpace* space) {
    int32_t dummy = 0;
    YkStatus st = yk_space_call(space, "host_mod", "triggerPanic", nullptr, &dummy);
    if (st == YK_ERR_PANIC) {
        return -777;
    }
    return 0;
}

YkString* cppOptStrEcho(YkSpace* space, const YkString* s, int32_t color) {
    if (s == nullptr) {
        return nullptr;
    }
    std::string out = std::string(yk_string_data(s), yk_string_len(s)) + ":" + std::to_string(color);
    return yk_string_new(space, out.data(), static_cast<uint32_t>(out.size()));
}

void* cppInspectNode(void* node, bool returnNil) {
    if (returnNil || node == nullptr) {
        return nullptr;
    }
    return node;
}

bool cppCheckAlign64(void* obj) {
    return obj != nullptr && (reinterpret_cast<uintptr_t>(obj) % 64u) == 0u;
}

bool cppCheckObjAlign(void* obj, int32_t align) {
    return obj != nullptr && align > 0 && (reinterpret_cast<uintptr_t>(obj) % static_cast<uintptr_t>(align)) == 0u;
}

bool cppCheckClosureEnvAlign(YkClosure* clo, int32_t align) {
    return clo != nullptr && clo->env != nullptr && align > 0 && (reinterpret_cast<uintptr_t>(clo->env) % static_cast<uintptr_t>(align)) == 0u;
}

void rawCheckAlign64Arg(YkSpace* /*space*/, void* args, void* ret) {
    int32_t vals[2] = {0, 0};
    bool ok = args != nullptr && (reinterpret_cast<uintptr_t>(args) % 64u) == 0u;
    if (ok) {
        std::memcpy(vals, args, sizeof(vals));
        ok = (vals[0] == 11 && vals[1] == 22);
    }
    if (ret != nullptr) {
        uint8_t b = ok ? 1u : 0u;
        std::memcpy(ret, &b, sizeof(b));
    }
}

int32_t cppThrowException() {
    throw std::runtime_error("host cpp exception");
}

int32_t cppCallClosure(YkSpace* space, YkClosure* cb, int32_t x) {
    int32_t res = 0;
    YkStatus st = yk_closure_call(space, cb, &x, &res);
    if (st != YK_OK) {
        std::cerr << "cppCallClosure failed: " << static_cast<int>(st) << "\n";
        std::exit(1);
    }
    return res;
}

int32_t cppCallClosureCatch(YkSpace* space, YkClosure* cb, int32_t x) {
    int32_t res = 0;
    YkStatus st = yk_closure_call(space, cb, &x, &res);
    if (st == YK_ERR_PANIC) {
        return -7777;
    }
    return res;
}

struct CapturedPanic {
    std::string message;
    std::vector<std::string> frames;
};

void testPanicHook(YkSpace* /*space*/, const char* message, const YkStackFrameInfo* frames, uint32_t frameCount, void* userData) {
    auto* cap = static_cast<CapturedPanic*>(userData);
    cap->message = (message != nullptr) ? message : "";
    cap->frames.clear();
    for (uint32_t i = 0; i < frameCount; ++i) {
        std::string entry = std::string(frames[i].func_name ? frames[i].func_name : "") + ":" + std::to_string(frames[i].line);
        cap->frames.push_back(std::move(entry));
    }
}

void registerAllTestNatives(YkSpace* space, bool useMulForAdd = false) {
    yk_space_register_std_natives(space);
    (void)yk_space_load_module_file(space, YK_STD_YKN_PATH, nullptr, 0u);
    yk_space_register_native(space, "host.add_i32", useMulForAdd ? yk_bind<&cppMul>() : yk_bind<&cppAdd>());
    yk_space_register_native(space, "host.flip_point", yk_bind<&cppFlipPoint>());
    yk_space_register_native(space, "host.greet", yk_bind<&cppGreet>());
    yk_space_register_native(space, "host.call_yk_panic", yk_bind<&cppCallYkPanic>());
    yk_space_register_native(space, "host.reenter_and_panic", yk_bind<&cppReenterAndPanic>());
    yk_space_register_native(space, "host.opt_str_echo", yk_bind<&cppOptStrEcho>());
    yk_space_register_native(space, "host.node_opt", yk_bind<&cppInspectNode>());
    yk_space_register_native(space, "host.call_closure", yk_bind<&cppCallClosure>());
    yk_space_register_native(space, "host.call_closure_catch", yk_bind<&cppCallClosureCatch>());
    yk_space_register_native(space, "host.check_align64", yk_bind<&cppCheckAlign64>());
    yk_space_register_native(space, "host.check_align64_arg", &rawCheckAlign64Arg);
    yk_space_register_native(space, "host.throw_cpp_ex", yk_bind<&cppThrowException>());
}

std::vector<uint8_t> readFileBytes(const char* path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        std::cerr << "failed to read file: " << path << "\n";
        std::exit(1);
    }
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

std::vector<uint8_t> compileHostModBytecode() {
    std::ifstream ifs(YK_HOST_MOD_PATH, std::ios::binary);
    if (!ifs) {
        std::cerr << "failed to read " << YK_HOST_MOD_PATH << "\n";
        std::exit(1);
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    std::string src = ss.str();

    YkCompileOptions opts{};
    opts.module_name = "host_mod";
    opts.file_path = "host_mod.yk";
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;

    YkCompileResult* res = yk_compile(&opts);
    if (res == nullptr || !yk_compile_succeeded(res)) {
        std::cerr << "failed to compile host_mod.yk to bytecode\n";
        std::exit(1);
    }
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(res);
    return out;
}

YkStatus loadHostMod(YkSpace* sp, LoadMode mode, const std::vector<uint8_t>& yknBytes, const std::vector<uint8_t>& bcBytes, char* outName = nullptr, size_t outCap = 0) {
    if (mode == LoadMode::AotFile) {
        return yk_space_load_module_file(sp, YK_HOST_MOD_YKN_PATH, outName, outCap);
    }
    if (mode == LoadMode::AotBytes) {
        return yk_space_load_module(sp, yknBytes.data(), yknBytes.size(), outName, outCap);
    }
    return yk_space_load_module(sp, bcBytes.data(), bcBytes.size(), outName, outCap);
}

#define CHECK(cond)                                                                                                                                                                                                                            \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            std::cerr << "CHECK FAILED at line " << __LINE__ << ": " << #cond << "\n";                                                                                                                                                         \
            std::exit(1);                                                                                                                                                                                                                      \
        }                                                                                                                                                                                                                                      \
    } while (false)

struct SubprocResult {
    int exitCode = -1;
    std::string stderrText;
};

SubprocResult runSelfMode(const std::string& exePath, const std::string& flag) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE errRead = nullptr;
    HANDLE errWrite = nullptr;
    CHECK(CreatePipe(&errRead, &errWrite, &sa, 0) != 0);
    SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, exePath.c_str(), -1, nullptr, 0);
    std::wstring wexe(static_cast<size_t>(wlen - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, exePath.c_str(), -1, wexe.data(), wlen);

    int flen = MultiByteToWideChar(CP_UTF8, 0, flag.c_str(), -1, nullptr, 0);
    std::wstring wflag(static_cast<size_t>(flen - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, flag.c_str(), -1, wflag.data(), flen);

    cmd = L"\"" + wexe + L"\" " + wflag;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = errWrite;

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(wexe.c_str(), cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    CloseHandle(errWrite);
    CHECK(ok != 0);

    std::string errOut;
    char buf[1024];
    DWORD nread = 0;
    while (ReadFile(errRead, buf, sizeof(buf), &nread, nullptr) && nread > 0) {
        errOut.append(buf, nread);
    }
    CloseHandle(errRead);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return SubprocResult{static_cast<int>(code), std::move(errOut)};
}

void runSpaceTests(LoadMode mode, const std::vector<uint8_t>& ykn, const std::vector<uint8_t>& bc) {
    bool isVm = (mode == LoadMode::VmBytes);
    YkSpace* s1 = yk_space_create();
    YkSpace* s2 = yk_space_create();
    CHECK(s1 != nullptr && s2 != nullptr);

    registerAllTestNatives(s1, false);
    registerAllTestNatives(s2, true);

    char m1[64] = {0};
    char m2[64] = {0};
    CHECK(loadHostMod(s1, mode, ykn, bc, m1, sizeof(m1)) == YK_OK);
    CHECK(loadHostMod(s2, mode, ykn, bc, m2, sizeof(m2)) == YK_OK);
    CHECK(std::string(m1) == "host_mod" && std::string(m2) == "host_mod");

    // 1. 多空间顶层变量与原生表互不干扰
    int32_t d1 = 5;
    int32_t d2 = 10;
    int32_t d3 = 1;
    int32_t r1 = 0, r2 = 0, r3 = 0;
    CHECK(yk_space_call(s1, "host_mod", "stepCounter", &d1, &r1) == YK_OK);
    CHECK(yk_space_call(s2, "host_mod", "stepCounter", &d2, &r2) == YK_OK);
    CHECK(yk_space_call(s1, "host_mod", "stepCounter", &d3, &r3) == YK_OK);
    CHECK(r1 == 15 && r2 == 20 && r3 == 16);

    struct {
        int32_t a;
        int32_t b;
    } addArgs = {3, 4};
    int32_t nat1 = 0, nat2 = 0;
    CHECK(yk_space_call(s1, "host_mod", "computeNative", &addArgs, &nat1) == YK_OK);
    CHECK(yk_space_call(s2, "host_mod", "computeNative", &addArgs, &nat2) == YK_OK);
    CHECK(nat1 == 8 && nat2 == 13);

    // 2. yk_bind struct 与 String 往返
    struct {
        int32_t x;
        int32_t y;
        int32_t scale;
    } ptArgs = {2, 5, 3};
    HostPoint ptRet{};
    CHECK(yk_space_call(s1, "host_mod", "transformPoint", &ptArgs, &ptRet) == YK_OK);
    CHECK(ptRet.x == 15 && ptRet.y == 6);

    YkString* nameStr = yk_string_from_cstr(s1, "YaniKo");
    yk_root_add(s1, nameStr);
    struct {
        YkString* name;
        int32_t count;
    } greetArgs = {nameStr, 7};
    YkString* greetRet = nullptr;
    CHECK(yk_space_call(s1, "host_mod", "roundtripText", &greetArgs, &greetRet) == YK_OK);
    yk_root_remove(s1, nameStr);
    CHECK(greetRet != nullptr);
    CHECK(std::string(yk_string_data(greetRet)) == "hi YaniKo #7");

    // 3. panic 拦截、panic_hook 调用栈与空间续用
    CapturedPanic cap;
    yk_space_set_panic_hook(s1, testPanicHook, &cap);
    int32_t panicRet = 0;
    CHECK(yk_space_call(s1, "host_mod", "triggerPanic", nullptr, &panicRet) == YK_ERR_PANIC);
    CHECK(cap.message.find("division by zero") != std::string::npos);
    CHECK(cap.frames.size() >= 2);
    CHECK(cap.frames[0].find("boomHelper") != std::string::npos);
    CHECK(cap.frames[1].find("triggerPanic") != std::string::npos);

    int32_t postPanicArg = 2;
    int32_t postPanicRet = 0;
    CHECK(yk_space_call(s1, "host_mod", "stepCounter", &postPanicArg, &postPanicRet) == YK_OK);
    CHECK(postPanicRet == 18);

    // 4. @Native 内部重入 yk_space_call 并拦截 panic
    int32_t reenterRet = 0;
    CHECK(yk_space_call(s1, "host_mod", "triggerReenterPanic", nullptr, &reenterRet) == YK_OK);
    CHECK(reenterRet == -777);

    // 5. panic("...") 内建原语在双模下正常回卷且不破坏 native_depth
    cap.message.clear();
    cap.frames.clear();
    int32_t userPanicRet = 0;
    CHECK(yk_space_call(s1, "host_mod", "triggerUserPanic", nullptr, &userPanicRet) == YK_ERR_PANIC);
    CHECK(cap.message == "user panic primitive");
    CHECK(!cap.frames.empty());
    CHECK(cap.frames[0].find("triggerUserPanic") != std::string::npos);

    // 6. 深度递归在双模下前置检测为 stack overflow panic（不触发 OS 0xC00000FD），且空间可续用
    cap.message.clear();
    cap.frames.clear();
    int32_t deepArg = 200000;
    int32_t deepRet = 0;
    CHECK(yk_space_call(s1, "host_mod", "deepDown", &deepArg, &deepRet) == YK_ERR_PANIC);
    CHECK(cap.message.find("stack overflow") != std::string::npos);
    CHECK(!cap.frames.empty());
    CHECK(cap.frames[0].find("deepDown") != std::string::npos);

    int32_t postOverflowArg = 3;
    int32_t postOverflowRet = 0;
    CHECK(yk_space_call(s1, "host_mod", "stepCounter", &postOverflowArg, &postOverflowRet) == YK_OK);
    CHECK(postOverflowRet == 21);

    if (isVm) {
        yk_space_set_vm_max_frames(s1, 64u);
        int32_t smallN = 30;
        int32_t smallRes = 0;
        CHECK(yk_space_call(s1, "host_mod", "deepDown", &smallN, &smallRes) == YK_OK);
        CHECK(smallRes == 30);

        int32_t overN = 200;
        int32_t overRes = 0;
        CHECK(yk_space_call(s1, "host_mod", "deepDown", &overN, &overRes) == YK_ERR_PANIC);

        yk_space_set_vm_max_frames(s1, 0u);
        CHECK(yk_space_call(s1, "host_mod", "deepDown", &overN, &overRes) == YK_OK);
        CHECK(overRes == 200);
    }

    // 7. 缺失原生函数时加载失败且报缺名
    YkSpace* badSp = yk_space_create();
    yk_space_register_std_natives(badSp);
    CHECK(yk_space_load_module_file(badSp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
    yk_space_register_native(badSp, "host.add_i32", yk_bind<&cppAdd>());
    yk_space_register_native(badSp, "host.flip_point", yk_bind<&cppFlipPoint>());
    // 故意漏注册 host.greet
    yk_space_register_native(badSp, "host.call_yk_panic", yk_bind<&cppCallYkPanic>());
    yk_space_register_native(badSp, "host.reenter_and_panic", yk_bind<&cppReenterAndPanic>());
    yk_space_register_native(badSp, "host.opt_str_echo", yk_bind<&cppOptStrEcho>());
    yk_space_register_native(badSp, "host.node_opt", yk_bind<&cppInspectNode>());

    CHECK(loadHostMod(badSp, mode, ykn, bc) == YK_ERR_NOT_FOUND);
    CHECK(std::string(yk_space_last_error(badSp)).find("host.greet") != std::string::npos);

    yk_space_destroy(badSp);
    yk_space_destroy(s2);
    yk_space_destroy(s1);
}

static YkSpace* g_badFinalizerSpace = nullptr;

void badAllocFinalizer(void* /*nativePtr*/) {
    if (g_badFinalizerSpace != nullptr) {
        (void)yk_string_from_cstr(g_badFinalizerSpace, "forbidden");
    }
}

void noopFinalizer(void* nativePtr) {
    auto* cnt = static_cast<int*>(nativePtr);
    if (cnt != nullptr) {
        ++(*cnt);
    }
}

void runGcHostTests(LoadMode mode, const std::vector<uint8_t>& ykn, const std::vector<uint8_t>& bc) {
    bool isVm = (mode == LoadMode::VmBytes);
    YkSpace* sp = yk_space_create();
    CHECK(sp != nullptr);
    registerAllTestNatives(sp);
    CHECK(loadHostMod(sp, mode, ykn, bc) == YK_OK);

    yk_gc_collect(sp);
    YkGcStats baseline{};
    yk_gc_stats(sp, &baseline);

    // 循环构造大量不可达字符串 + struct mutating fun 中途分配，验证压力回收后内存回落基线且结果完整
    int32_t iters = 200;
    YkString* outStr = nullptr;
    CHECK(yk_space_call(sp, "host_mod", "churnStringsWithMutating", &iters, &outStr) == YK_OK);
    CHECK(outStr != nullptr);
    yk_root_add(sp, outStr);
    CHECK(std::string(yk_string_data(outStr)) == "seed!");

    int finalizerCalls = 0;
    for (int i = 0; i < 64; ++i) {
        (void)yk_native_wrapper_new(sp, &finalizerCalls, noopFinalizer);
    }
    yk_root_remove(sp, outStr);

    yk_gc_collect(sp);
    YkGcStats afterGc{};
    yk_gc_stats(sp, &afterGc);
    CHECK(finalizerCalls == 64);
    CHECK(afterGc.live_objects == baseline.live_objects);
    CHECK(afterGc.live_bytes == baseline.live_bytes);
    CHECK(afterGc.heap_blocks_bytes == baseline.heap_blocks_bytes);

    // 大栈帧（40 KB 局部 InlineArray）在 AOT 下触发前置 stack overflow 保护而不直接崩溃
    if (!isVm) {
        int32_t deepArg = 2000;
        int64_t deepRet = 0;
        CHECK(yk_space_call(sp, "host_mod", "largeFrameDown", &deepArg, &deepRet) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("stack overflow") != std::string::npos);

        int32_t okArg = 5;
        int64_t okRet = 0;
        CHECK(yk_space_call(sp, "host_mod", "largeFrameDown", &okArg, &okRet) == YK_OK);
        CHECK(okRet == 8);
    }

    yk_space_destroy(sp);
}

void runOopPhase2HostTests(LoadMode mode, const std::vector<uint8_t>& ykn, const std::vector<uint8_t>& bc) {
    auto loadInto = [&](YkSpace* sp) {
        registerAllTestNatives(sp);
        CHECK(loadHostMod(sp, mode, ykn, bc) == YK_OK);
    };

    // 1. 两个空间各自 object 单例完全隔离
    YkSpace* spA = yk_space_create();
    YkSpace* spB = yk_space_create();
    loadInto(spA);
    loadInto(spB);

    int32_t cA1 = 0, cA2 = 0, cB1 = 0;
    CHECK(yk_space_call(spA, "host_mod", "bumpSpaceCounter", nullptr, &cA1) == YK_OK);
    CHECK(yk_space_call(spA, "host_mod", "bumpSpaceCounter", nullptr, &cA2) == YK_OK);
    CHECK(yk_space_call(spB, "host_mod", "bumpSpaceCounter", nullptr, &cB1) == YK_OK);
    CHECK(cA1 == 1 && cA2 == 2 && cB1 == 1);

    // 2. object 初始化 panic 后该空间内永久失败，再次访问仍 panic("initialization of object 'FailOnce' failed")
    int32_t fv = 0;
    CHECK(yk_space_call(spA, "host_mod", "accessFailOnce", nullptr, &fv) == YK_ERR_PANIC);
    CHECK(yk_space_call(spA, "host_mod", "accessFailOnce", nullptr, &fv) == YK_ERR_PANIC);
    CHECK(std::string(yk_space_last_error(spA)).find("initialization of object 'FailOnce' failed") != std::string::npos);

    YkString* hMsg = nullptr;
    CHECK(yk_space_call(spA, "host_mod", "accessHealthyObj", nullptr, &hMsg) == YK_OK);
    CHECK(hMsg != nullptr && std::string(yk_string_data(hMsg)) == "healthy");

    // 3. 循环引用 class 图在 GC 与压力模式下 100% 回收，堆指标回落基线
    yk_gc_collect(spB);
    YkGcStats base{};
    yk_gc_stats(spB, &base);

    int32_t iters = 500;
    int32_t lenOut = 0;
    CHECK(yk_space_call(spB, "host_mod", "churnCycleNodes", &iters, &lenOut) == YK_OK);
    CHECK(lenOut > 0);

    yk_gc_collect(spB);
    YkGcStats after{};
    yk_gc_stats(spB, &after);
    CHECK(after.live_objects == base.live_objects);
    CHECK(after.live_bytes == base.live_bytes);

    yk_space_destroy(spA);
    yk_space_destroy(spB);
}

void runPhase3HostTests(LoadMode mode, const std::vector<uint8_t>& ykn, const std::vector<uint8_t>& bc) {
    YkSpace* sp = yk_space_create();
    registerAllTestNatives(sp);
    CHECK(loadHostMod(sp, mode, ykn, bc) == YK_OK);

    int32_t m0 = 0;
    YkString* r0 = nullptr;
    CHECK(yk_space_call(sp, "host_mod", "testPhase3HostBridge", &m0, &r0) == YK_OK);
    CHECK(r0 != nullptr && std::string(yk_string_data(r0), yk_string_len(r0)) == "yk:1|Green|7:n7");

    int32_t m1 = 1;
    YkString* r1 = nullptr;
    CHECK(yk_space_call(sp, "host_mod", "testPhase3HostBridge", &m1, &r1) == YK_OK);
    CHECK(r1 != nullptr && std::string(yk_string_data(r1), yk_string_len(r1)) == "null|Blue|nil");

    yk_space_destroy(sp);
}

std::vector<uint8_t> compilePeerVmBytecode() {
    std::ifstream hifs(YK_HOST_MOD_PATH, std::ios::binary);
    CHECK(static_cast<bool>(hifs));
    std::ostringstream hss;
    hss << hifs.rdbuf();
    std::string hostSrc = hss.str();

    const std::string peerSrc = R"yk(
import host_mod.PeerWorker
import host_mod.SamCompute

fun makeVmLeaf(bias: Int): (Int) -> Int {
    var acc = bias
    return { d ->
        if (d < 0) panic("boom-vm-leaf")
        val s = "leaf_${d}"
        acc += d + s.length
        acc
    }
}

fun makeVmClosure(seed: Int, inner: (Int) -> Int): (Int) -> Int {
    var vmAcc = seed
    return { delta ->
        val s = "v_${delta}"
        val innerRes = inner(delta)
        vmAcc += innerRes + s.length
        vmAcc
    }
}

fun driveVmClosureChurn(cb: (Int) -> Int, iters: Int): Int {
    var total = 0
    var i = 0
    while (i < iters) {
        val tmp = "vm_${i}"
        total += cb((i % 3) + 1) + (tmp.length % 2)
        i += 1
    }
    return total
}

class VmPeerImpl(val scale: Int, override val label: String) : PeerWorker {
    override fun work(cb: (Int) -> Int, x: Int): Int = cb(x * scale) + label.length
    fun toString(): String = "VmPeer($label,$scale)"
    fun hashCode(): Int = scale * 97 + label.hashCode()
    fun equals(other: VmPeerImpl): Boolean = scale == other.scale && label == other.label
}

fun deepVmRec(n: Int): Int {
    val a = n
    val b = n + 1
    val c = n + 2
    val d = n + 3
    if (n <= 0) return a + b - c - d + 1
    return deepVmRec(n - 1) + ((a + b + c + d) % 3)
}

fun makeDeepVmCb(): (Int) -> Int = { depth -> deepVmRec(depth) }
fun makeVmWorker(scale: Int, label: String): PeerWorker = VmPeerImpl(scale, label)
fun vmCallViaInterface(w: PeerWorker, cb: (Int) -> Int, x: Int): Int = w.work(cb, x) + w.label.length
fun makeVmSam(k: Int): SamCompute = SamCompute { it * k + 7 }
fun vmCallViaSam(s: SamCompute, x: Int): Int = s.calc(x)
fun vmInspectAnyPair(a: AnyRef, b: AnyRef): String = "${a.toString()}|${a.hashCode()}|${a == b}"
)yk";
    YkSourceFile peerFile{"vm_peer.yk", peerSrc.data(), peerSrc.size()};
    YkSourceFile hostFile{"host_mod.yk", hostSrc.data(), hostSrc.size()};
    YkDepModule hostDep{"host_mod", 1, &hostFile, 1u};
    YkCompileModuleOptions opts{};
    opts.module_name = "vm_peer";
    opts.files = &peerFile;
    opts.file_count = 1u;
    opts.deps = &hostDep;
    opts.dep_count = 1u;
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* res = yk_compile_module(&opts);
    CHECK(res != nullptr);
    CHECK(yk_compile_succeeded(res) == 1);
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(res);
    return out;
}

void runMixedAotVmTest(LoadMode aotMode, const std::vector<uint8_t>& hostYkn, const std::vector<uint8_t>& peerBc) {
    YkSpace* sp = yk_space_create();
    registerAllTestNatives(sp);
    CHECK(loadHostMod(sp, aotMode, hostYkn, {}) == YK_OK);
    char peerMn[64] = {0};
    CHECK(yk_space_load_module(sp, peerBc.data(), peerBc.size(), peerMn, sizeof(peerMn)) == YK_OK);
    CHECK(std::string(peerMn) == "vm_peer");

    YkGcStats baseStats{};
    yk_gc_collect(sp);
    yk_gc_stats(sp, &baseStats);

    int32_t leafBias = 10;
    YkClosure* vmLeaf = nullptr;
    CHECK(yk_space_call(sp, "vm_peer", "makeVmLeaf", &leafBias, &vmLeaf) == YK_OK);
    CHECK(vmLeaf != nullptr);
    yk_root_add(sp, vmLeaf);

    struct WrapArgs {
        int32_t seed;
        YkClosure* inner;
    };
    WrapArgs aotArgs{100, vmLeaf};
    YkClosure* aotMid = nullptr;
    CHECK(yk_space_call(sp, "host_mod", "makeAotClosure", &aotArgs, &aotMid) == YK_OK);
    CHECK(aotMid != nullptr);
    yk_root_add(sp, aotMid);

    WrapArgs vmArgs{1000, aotMid};
    YkClosure* vmOuter = nullptr;
    CHECK(yk_space_call(sp, "vm_peer", "makeVmClosure", &vmArgs, &vmOuter) == YK_OK);
    CHECK(vmOuter != nullptr);
    yk_root_add(sp, vmOuter);

    struct ChurnArgs {
        YkClosure* cb;
        int32_t iters;
    };
    ChurnArgs aotChurn{vmOuter, 120};
    int32_t aotSum = 0;
    CHECK(yk_space_call(sp, "host_mod", "driveClosureChurn", &aotChurn, &aotSum) == YK_OK);
    CHECK(aotSum > 1000);

    ChurnArgs vmChurn{aotMid, 120};
    int32_t vmSum = 0;
    CHECK(yk_space_call(sp, "vm_peer", "driveVmClosureChurn", &vmChurn, &vmSum) == YK_OK);
    CHECK(vmSum > 1000);

    // 跨 .ykn / .ykb 闭包 panic 展开（VM vmOuter -> AOT aotMid -> VM vmLeaf(-1) -> panic）
    CapturedPanic cap{};
    yk_space_set_panic_hook(sp, testPanicHook, &cap);
    int32_t neg = -1;
    int32_t panicRet = 0;
    CHECK(yk_closure_call(sp, vmOuter, &neg, &panicRet) == YK_ERR_PANIC);
    CHECK(cap.message == "boom-vm-leaf");
    bool sawVmLeaf = false;
    bool sawAotMid = false;
    bool sawVmOuter = false;
    for (const auto& f : cap.frames) {
        if (f.find("makeVmLeaf") != std::string::npos) {
            sawVmLeaf = true;
        }
        if (f.find("makeAotClosure") != std::string::npos) {
            sawAotMid = true;
        }
        if (f.find("makeVmClosure") != std::string::npos) {
            sawVmOuter = true;
        }
    }
    CHECK(sawVmLeaf && sawAotMid && sawVmOuter);
    yk_space_set_panic_hook(sp, nullptr, nullptr);

    int32_t pos = 2;
    int32_t postRet = 0;
    CHECK(yk_closure_call(sp, vmOuter, &pos, &postRet) == YK_OK);
    CHECK(postRet > 0);

    yk_root_remove(sp, vmOuter);
    yk_root_remove(sp, aotMid);
    yk_root_remove(sp, vmLeaf);
    yk_gc_collect(sp);
    YkGcStats endStats{};
    yk_gc_stats(sp, &endStats);
    CHECK(endStats.live_objects == baseStats.live_objects);

    // .ykn <-> .ykb 双向 interface / SAM / AnyRef 多态与 reg_stack realloc 重入压力测试
    {
        struct WorkerArgs {
            int32_t k;
            YkString* label;
        };
        YkString* vmLbl = yk_string_new(sp, "vmL", 3u);
        yk_root_add(sp, vmLbl);
        WorkerArgs wVmArgs{5, vmLbl};
        void* vmWorker1 = nullptr;
        CHECK(yk_space_call(sp, "vm_peer", "makeVmWorker", &wVmArgs, &vmWorker1) == YK_OK);
        yk_root_add(sp, vmWorker1);

        void* vmWorker2 = nullptr;
        CHECK(yk_space_call(sp, "vm_peer", "makeVmWorker", &wVmArgs, &vmWorker2) == YK_OK);
        yk_root_add(sp, vmWorker2);

        YkString* aotLbl = yk_string_new(sp, "aotL", 4u);
        yk_root_add(sp, aotLbl);
        WorkerArgs wAotArgs{4, aotLbl};
        void* aotWorker1 = nullptr;
        CHECK(yk_space_call(sp, "host_mod", "makeAotWorker", &wAotArgs, &aotWorker1) == YK_OK);
        yk_root_add(sp, aotWorker1);

        void* aotWorker2 = nullptr;
        CHECK(yk_space_call(sp, "host_mod", "makeAotWorker", &wAotArgs, &aotWorker2) == YK_OK);
        yk_root_add(sp, aotWorker2);

        YkClosure* deepCb = nullptr;
        CHECK(yk_space_call(sp, "vm_peer", "makeDeepVmCb", nullptr, &deepCb) == YK_OK);
        yk_root_add(sp, deepCb);

        struct VCallArgs {
            void* obj;
            YkClosure* cb;
            int32_t x;
        };
        int32_t deepDepth = 160;
        int32_t expectedDeep160 = 0;
        CHECK(yk_space_call(sp, "vm_peer", "deepVmRec", &deepDepth, &expectedDeep160) == YK_OK);
        VCallArgs aot2vm{vmWorker1, deepCb, 32};
        int32_t aot2vmRes = 0;
        CHECK(yk_space_call(sp, "host_mod", "callViaInterface", &aot2vm, &aot2vmRes) == YK_OK);
        CHECK(aot2vmRes == expectedDeep160 + 3 + 3);

        int32_t samK = 6;
        void* vmSam = nullptr;
        CHECK(yk_space_call(sp, "vm_peer", "makeVmSam", &samK, &vmSam) == YK_OK);
        yk_root_add(sp, vmSam);
        struct SamCallArgs {
            void* sam;
            int32_t x;
        };
        SamCallArgs aotSamArgs{vmSam, 8};
        int32_t aotSamRes = 0;
        CHECK(yk_space_call(sp, "host_mod", "callViaSam", &aotSamArgs, &aotSamRes) == YK_OK);
        CHECK(aotSamRes == 55);

        struct PairArgs {
            void* a;
            void* b;
        };
        PairArgs inspectVmFromAot{vmWorker1, vmWorker2};
        YkString* vmAnyStr = nullptr;
        CHECK(yk_space_call(sp, "host_mod", "inspectAnyPair", &inspectVmFromAot, &vmAnyStr) == YK_OK);
        CHECK(vmAnyStr != nullptr && std::string(yk_string_data(vmAnyStr), yk_string_len(vmAnyStr)).rfind("VmPeer(vmL,5)|", 0) == 0);
        CHECK(std::string(yk_string_data(vmAnyStr), yk_string_len(vmAnyStr)).rfind("|true") != std::string::npos);

        VCallArgs vm2aot{aotWorker1, deepCb, 156};
        int32_t vm2aotRes = 0;
        CHECK(yk_space_call(sp, "vm_peer", "vmCallViaInterface", &vm2aot, &vm2aotRes) == YK_OK);
        CHECK(vm2aotRes == expectedDeep160 + 4 + 4);

        int32_t aotSamK = 5;
        void* aotSam = nullptr;
        CHECK(yk_space_call(sp, "host_mod", "makeAotSam", &aotSamK, &aotSam) == YK_OK);
        yk_root_add(sp, aotSam);
        SamCallArgs vmSamArgs{aotSam, 9};
        int32_t vmSamRes = 0;
        CHECK(yk_space_call(sp, "vm_peer", "vmCallViaSam", &vmSamArgs, &vmSamRes) == YK_OK);
        CHECK(vmSamRes == 48);

        struct ReenterAnyArgs {
            YkClosure* cb;
            YkString* tag;
        };
        YkString* rTag = yk_string_new(sp, "rt", 2u);
        yk_root_add(sp, rTag);
        ReenterAnyArgs raArgs{deepCb, rTag};
        void* reA = nullptr;
        void* reB = nullptr;
        CHECK(yk_space_call(sp, "host_mod", "makeAotReenterAny", &raArgs, &reA) == YK_OK);
        yk_root_add(sp, reA);
        CHECK(yk_space_call(sp, "host_mod", "makeAotReenterAny", &raArgs, &reB) == YK_OK);
        yk_root_add(sp, reB);
        PairArgs inspectReFromVm{reA, reB};
        YkString* reOut = nullptr;
        CHECK(yk_space_call(sp, "vm_peer", "vmInspectAnyPair", &inspectReFromVm, &reOut) == YK_OK);
        CHECK(reOut != nullptr);
        std::string reOutStr(yk_string_data(reOut), yk_string_len(reOut));
        CHECK(reOutStr.rfind("Reenter(rt,", 0) == 0);
        CHECK(reOutStr.rfind("|true") != std::string::npos);

        YkClosure* aotBomb = nullptr;
        int32_t seedZero = 0;
        struct MakeAotClosArgs {
            int32_t seed;
            YkClosure* inner;
        };
        YkClosure* vmLeafNeg = nullptr;
        int32_t biasZero = 0;
        CHECK(yk_space_call(sp, "vm_peer", "makeVmLeaf", &biasZero, &vmLeafNeg) == YK_OK);
        yk_root_add(sp, vmLeafNeg);
        MakeAotClosArgs mcArgs{seedZero, vmLeafNeg};
        CHECK(yk_space_call(sp, "host_mod", "makeAotClosure", &mcArgs, &aotBomb) == YK_OK);
        yk_root_add(sp, aotBomb);
        VCallArgs panicCall{aotWorker1, aotBomb, -5};
        int32_t pDummy = 0;
        CHECK(yk_space_call(sp, "vm_peer", "vmCallViaInterface", &panicCall, &pDummy) == YK_ERR_PANIC);

        yk_root_remove(sp, vmLeafNeg);
        yk_root_remove(sp, aotBomb);
        yk_root_remove(sp, reB);
        yk_root_remove(sp, reA);
        yk_root_remove(sp, rTag);
        yk_root_remove(sp, aotSam);
        yk_root_remove(sp, vmSam);
        yk_root_remove(sp, deepCb);
        yk_root_remove(sp, aotWorker2);
        yk_root_remove(sp, aotWorker1);
        yk_root_remove(sp, aotLbl);
        yk_root_remove(sp, vmWorker2);
        yk_root_remove(sp, vmWorker1);
        yk_root_remove(sp, vmLbl);
    }

    yk_space_destroy(sp);
}

void runPhase4HostTests(const std::vector<uint8_t>& hostYkn, const std::vector<uint8_t>& initPanicYkn, const std::vector<uint8_t>& hostBc, const std::vector<uint8_t>& peerBc) {
    const LoadMode allModes[3] = {LoadMode::AotFile, LoadMode::AotBytes, LoadMode::VmBytes};

    // 1. 验证三路径下 @Native 回调内 yk_closure_call 及不跨 C++ 帧的 panic 捕获
    for (LoadMode mode : allModes) {
        YkSpace* sp = yk_space_create();
        registerAllTestNatives(sp);
        CHECK(loadHostMod(sp, mode, hostYkn, hostBc) == YK_OK);
        int32_t res = 0;
        CHECK(yk_space_call(sp, "host_mod", "testPhase4NativeClosureBridge", nullptr, &res) == YK_OK);
        CHECK(res == 101535);
        yk_space_destroy(sp);
    }

    // 2. 同 Space 下 .ykn（分别走文件装载与字节自装载）与 .ykb 双向闭包/接口/SAM/AnyRef 高频混跑
    runMixedAotVmTest(LoadMode::AotFile, hostYkn, peerBc);
    runMixedAotVmTest(LoadMode::AotBytes, hostYkn, peerBc);

    // 3. 闭包相互捕获成环、@Align(64) 与 args==NULL 保护
    for (LoadMode mode : allModes) {
        YkSpace* sp = yk_space_create();
        registerAllTestNatives(sp);
        CHECK(loadHostMod(sp, mode, hostYkn, hostBc) == YK_OK);
        yk_gc_collect(sp);
        YkGcStats cycBase{};
        yk_gc_stats(sp, &cycBase);

        int32_t seed = 3;
        YkClosure* cycEntry = nullptr;
        CHECK(yk_space_call(sp, "host_mod", "makeMutuallyCapturingCycle", &seed, &cycEntry) == YK_OK);
        yk_root_add(sp, cycEntry);
        int32_t cycVal = 0;
        CHECK(yk_closure_call(sp, cycEntry, nullptr, &cycVal) == YK_OK);
        CHECK(cycVal == 14);
        yk_root_remove(sp, cycEntry);

        int32_t churnIters = 80;
        int32_t churnSum = 0;
        CHECK(yk_space_call(sp, "host_mod", "churnMutuallyCapturingCycle", &churnIters, &churnSum) == YK_OK);
        CHECK(churnSum > 0);

        yk_gc_collect(sp);
        YkGcStats cycAfter{};
        yk_gc_stats(sp, &cycAfter);
        CHECK(cycAfter.live_objects == cycBase.live_objects);
        CHECK(cycAfter.live_bytes == cycBase.live_bytes);

        bool alignOk = false;
        CHECK(yk_space_call(sp, "host_mod", "verifyAlign64Objects", nullptr, &alignOk) == YK_OK);
        CHECK(alignOk);

        int32_t dummyOut = 0;
        CHECK(yk_space_call(sp, "host_mod", "computeNative", nullptr, &dummyOut) == YK_ERR_INVALID_ARG);
        struct MakeAotClosArgs2 {
            int32_t seed;
            YkClosure* inner;
        };
        YkClosure* tmpLeaf = nullptr;
        MakeAotClosArgs2 mc{0, nullptr};
        CHECK(yk_space_call(sp, "host_mod", "makeAotClosure", &mc, &tmpLeaf) == YK_OK);
        CHECK(yk_closure_call(sp, tmpLeaf, nullptr, &dummyOut) == YK_ERR_INVALID_ARG);

        yk_space_destroy(sp);
    }

    // 4. .ykn 模块 <init> panic 回滚验证（文件装载与字节装载双路径）
    for (int memIdx = 0; memIdx < 2; ++memIdx) {
        YkSpace* sp = yk_space_create();
        registerAllTestNatives(sp);
        YkStatus st = (memIdx == 0) ? yk_space_load_module_file(sp, YK_HOST_INIT_PANIC_YKN_PATH, nullptr, 0u) : yk_space_load_module(sp, initPanicYkn.data(), initPanicYkn.size(), nullptr, 0u);
        CHECK(st == YK_ERR_PANIC);
        int32_t out = 0;
        CHECK(yk_space_call(sp, "host_init_panic", "probe", nullptr, &out) != YK_OK);
        yk_gc_collect(sp);
        CHECK(loadHostMod(sp, (memIdx == 0) ? LoadMode::AotFile : LoadMode::AotBytes, hostYkn, hostBc) == YK_OK);
        yk_space_destroy(sp);
    }
}

static const std::vector<uint8_t>* g_safepointPayload = nullptr;

int32_t cppLoadInsideActiveFrame(YkSpace* space, int32_t a, int32_t b) {
    (void)a;
    (void)b;
    YkStatus st = yk_space_load_module(space, g_safepointPayload->data(), g_safepointPayload->size(), nullptr, 0u);
    return (st == YK_ERR_INVALID_ARG) ? 999 : -static_cast<int32_t>(st);
}

void runImageLoaderAndSecurityTests(const std::vector<uint8_t>& hostYkn, const std::vector<uint8_t>& hostBc, const std::vector<uint8_t>& peerBc) {
    YkSpace* sp = yk_space_create();
    CHECK(sp != nullptr);
    registerAllTestNatives(sp);

    // 1. 空间外部能力默认关闭、开关切换与搜索目录接口校验
    CHECK(yk_space_get_external_enabled(sp) == 0);
    yk_space_set_external_enabled(sp, 1);
    CHECK(yk_space_get_external_enabled(sp) == 1);
    yk_space_set_external_enabled(sp, 0);
    CHECK(yk_space_get_external_enabled(sp) == 0);
    CHECK(yk_space_add_external_search_dir(sp, nullptr) == YK_ERR_INVALID_ARG);
    CHECK(yk_space_add_external_search_dir(sp, "") == YK_ERR_INVALID_ARG);
    CHECK(yk_space_add_external_search_dir(sp, ".") == YK_OK);
    CHECK(yk_space_add_external_search_dir(sp, ".") == YK_OK);

    // 2. 非法格式 / 损坏 PE / 普通系统 DLL 均返回 YK_ERR_BAD_MODULE
    const uint8_t garbage[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    CHECK(yk_space_load_module(sp, garbage, sizeof(garbage), nullptr, 0u) == YK_ERR_BAD_MODULE);

    const uint8_t shortMz[8] = {'M', 'Z', 0, 0, 0, 0, 0, 0};
    CHECK(yk_space_load_module(sp, shortMz, sizeof(shortMz), nullptr, 0u) == YK_ERR_BAD_MODULE);

    // 普通系统 DLL（kernel32.dll）在文件与字节两条路径均被安全拒绝
    wchar_t sysDir[MAX_PATH] = {0};
    UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
    CHECK(sysLen > 0u && sysLen < MAX_PATH);
    std::wstring k32W = std::wstring(sysDir, sysLen) + L"\\kernel32.dll";
    int k32Utf8Len = WideCharToMultiByte(CP_UTF8, 0, k32W.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string k32Utf8(static_cast<size_t>(k32Utf8Len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, k32W.c_str(), -1, k32Utf8.data(), k32Utf8Len, nullptr, nullptr);
    CHECK(yk_space_load_module_file(sp, k32Utf8.c_str(), nullptr, 0u) == YK_ERR_BAD_MODULE);

    auto k32Bytes = readFileBytes(k32Utf8.c_str());
    CHECK(yk_space_load_module(sp, k32Bytes.data(), k32Bytes.size(), nullptr, 0u) == YK_ERR_BAD_MODULE);

    // 不存在的文件返回 YK_ERR_NOT_FOUND
    CHECK(yk_space_load_module_file(sp, "nonexistent_module_12345.ykn", nullptr, 0u) == YK_ERR_NOT_FOUND);

    // 3. 篡改 PE 机器类型（模拟在 x64 上误装 ARM64 映像）返回 YK_ERR_BAD_MODULE
    {
        std::vector<uint8_t> badArch = hostYkn;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(badArch.data());
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(badArch.data() + dos->e_lfanew);
        nt->FileHeader.Machine = IMAGE_FILE_MACHINE_ARM64;
        CHECK(yk_space_load_module(sp, badArch.data(), badArch.size(), nullptr, 0u) == YK_ERR_BAD_MODULE);
    }

    // 4. 篡改 YkModuleDesc::magic 与 abi_version 返回 YK_ERR_BAD_MODULE
    {
        uint32_t needle[2] = {YK_MODULE_MAGIC, YK_RUNTIME_ABI_VERSION};
        size_t foundOff = std::string::npos;
        for (size_t i = 0; i + sizeof(needle) <= hostYkn.size(); i += 4u) {
            if (std::memcmp(hostYkn.data() + i, needle, sizeof(needle)) == 0) {
                foundOff = i;
                break;
            }
        }
        CHECK(foundOff != std::string::npos);

        std::vector<uint8_t> badMagic = hostYkn;
        badMagic[foundOff] ^= 0xFFu;
        CHECK(yk_space_load_module(sp, badMagic.data(), badMagic.size(), nullptr, 0u) == YK_ERR_BAD_MODULE);

        std::vector<uint8_t> badAbi = hostYkn;
        badAbi[foundOff + 4u] ^= 0x01u;
        CHECK(yk_space_load_module(sp, badAbi.data(), badAbi.size(), nullptr, 0u) == YK_ERR_BAD_MODULE);
    }

    // 5. 同空间模块名重复拒绝（同形态与跨形态 .ykn <-> .ykb）
    CHECK(yk_space_load_module_file(sp, YK_HOST_MOD_YKN_PATH, nullptr, 0u) == YK_OK);
    CHECK(yk_space_load_module_file(sp, YK_HOST_MOD_YKN_PATH, nullptr, 0u) == YK_ERR_INVALID_ARG);
    CHECK(yk_space_load_module(sp, hostYkn.data(), hostYkn.size(), nullptr, 0u) == YK_ERR_INVALID_ARG);
    CHECK(yk_space_load_module(sp, hostBc.data(), hostBc.size(), nullptr, 0u) == YK_ERR_INVALID_ARG);

    YkSpace* spVmFirst = yk_space_create();
    registerAllTestNatives(spVmFirst);
    CHECK(yk_space_load_module(spVmFirst, hostBc.data(), hostBc.size(), nullptr, 0u) == YK_OK);
    CHECK(yk_space_load_module_file(spVmFirst, YK_HOST_MOD_YKN_PATH, nullptr, 0u) == YK_ERR_INVALID_ARG);
    CHECK(yk_space_load_module(spVmFirst, hostYkn.data(), hostYkn.size(), nullptr, 0u) == YK_ERR_INVALID_ARG);
    yk_space_destroy(spVmFirst);

    // 6. 非安全点（存在活跃 YaniKo 栈帧时在 @Native 回调内装载模块）必须拒绝并返回 YK_ERR_INVALID_ARG
    YkSpace* spSafe = yk_space_create();
    registerAllTestNatives(spSafe);
    yk_space_register_native(spSafe, "host.add_i32", yk_bind<&cppLoadInsideActiveFrame>());
    g_safepointPayload = &peerBc;
    CHECK(yk_space_load_module(spSafe, hostYkn.data(), hostYkn.size(), nullptr, 0u) == YK_OK);
    struct {
        int32_t a;
        int32_t b;
    } spArgs = {1, 2};
    int32_t spRes = 0;
    CHECK(yk_space_call(spSafe, "host_mod", "computeNative", &spArgs, &spRes) == YK_OK);
    CHECK(spRes == 1000); // 999 + 1
    yk_space_destroy(spSafe);

    yk_space_destroy(sp);
}

std::vector<uint8_t> compileInlineSourceToBytecode(const std::string& modName, const std::string& src) {
    std::string filePath = modName + ".yk";
    YkCompileOptions opts{};
    opts.module_name = modName.c_str();
    opts.file_path = filePath.c_str();
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* res = yk_compile(&opts);
    CHECK(res != nullptr);
    if (!yk_compile_succeeded(res)) {
        for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
            const YkDiagnostic* d = yk_compile_diag_at(res, i);
            std::cerr << "compile diag: " << d->message << "\n";
        }
        CHECK(false);
    }
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(res);
    return out;
}

std::filesystem::path buildInlineSourceToYkn(const std::filesystem::path& tmpDir, const std::string& modName, const std::string& src) {
    std::error_code ec;
    std::filesystem::create_directories(tmpDir, ec);
    std::filesystem::path ykPath = tmpDir / (modName + ".yk");
    {
        std::ofstream ofs(ykPath, std::ios::binary);
        ofs.write(src.data(), static_cast<std::streamsize>(src.size()));
    }
    std::string cmd = "\"" + std::string(YK_YANI_EXE_PATH) + "\" build \"" + ykPath.string() + "\" --aot --out \"" + tmpDir.string() + "\"";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::string mutableCmd = cmd;
    BOOL ok = CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    CHECK(ok != 0);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CHECK(exitCode == 0);
    return tmpDir / (modName + ".ykn");
}

void runExternalPermissionAndAlignHostTests() {
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / ("yk_host_m3_p2_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    // 1. 宿主 @External 默认权限拦截与按空间搜索目录隔离（同名 DLL 不同目录）
    const std::string isoSrc = R"(
@External("yk_ext_iso.dll", name = "yk_iso_tag")
fun isoTag(): Int

fun getTag(): Int = isoTag()
)";
    auto isoBc = compileInlineSourceToBytecode("ext_iso_mod", isoSrc);
    std::filesystem::path isoYknPath = buildInlineSourceToYkn(tmpDir, "ext_iso_mod", isoSrc);
    auto isoYknBytes = readFileBytes(isoYknPath.string().c_str());

    // 默认空间禁用 @External：.ykb / 文件 .ykn / 字节 .ykn 全部返回 YK_ERR_DENIED
    {
        YkSpace* sp = yk_space_create();
        CHECK(yk_space_register_std_natives(sp) == YK_OK);
        CHECK(yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        CHECK(yk_space_get_external_enabled(sp) == 0);
        CHECK(yk_space_load_module(sp, isoBc.data(), isoBc.size(), nullptr, 0u) == YK_ERR_DENIED);
        CHECK(yk_space_load_module_file(sp, isoYknPath.string().c_str(), nullptr, 0u) == YK_ERR_DENIED);
        CHECK(yk_space_load_module(sp, isoYknBytes.data(), isoYknBytes.size(), nullptr, 0u) == YK_ERR_DENIED);
        yk_space_destroy(sp);
    }

    // 开启 @External 但未配置搜索目录：加载私有目录 DLL 返回 YK_ERR_NOT_FOUND
    {
        YkSpace* sp = yk_space_create();
        CHECK(yk_space_register_std_natives(sp) == YK_OK);
        CHECK(yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        yk_space_set_external_enabled(sp, 1);
        CHECK(yk_space_load_module(sp, isoBc.data(), isoBc.size(), nullptr, 0u) == YK_ERR_NOT_FOUND);
        CHECK(std::string(yk_space_last_error(sp)).find("yk_ext_iso.dll") != std::string::npos);
        CHECK(yk_space_load_module_file(sp, isoYknPath.string().c_str(), nullptr, 0u) == YK_ERR_NOT_FOUND);
        CHECK(std::string(yk_space_last_error(sp)).find("yk_ext_iso.dll") != std::string::npos);
        CHECK(yk_space_load_module(sp, isoYknBytes.data(), isoYknBytes.size(), nullptr, 0u) == YK_ERR_NOT_FOUND);
        CHECK(std::string(yk_space_last_error(sp)).find("yk_ext_iso.dll") != std::string::npos);
        yk_space_destroy(sp);
    }

    // 两个空间各自登记私有搜索目录（ext_iso_a vs ext_iso_b），在 3 种装载模式下同时加载同名 DLL 并互不污染
    const LoadMode allModes[3] = {LoadMode::VmBytes, LoadMode::AotFile, LoadMode::AotBytes};
    for (LoadMode mode : allModes) {
        YkSpace* spA = yk_space_create();
        YkSpace* spB = yk_space_create();
        CHECK(yk_space_register_std_natives(spA) == YK_OK);
        CHECK(yk_space_register_std_natives(spB) == YK_OK);
        CHECK(yk_space_load_module_file(spA, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        CHECK(yk_space_load_module_file(spB, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        yk_space_set_external_enabled(spA, 1);
        yk_space_set_external_enabled(spB, 1);
        CHECK(yk_space_add_external_search_dir(spA, YK_EXT_ISO_A_DIR) == YK_OK);
        CHECK(yk_space_add_external_search_dir(spB, YK_EXT_ISO_B_DIR) == YK_OK);

        auto loadInto = [&](YkSpace* s) {
            if (mode == LoadMode::VmBytes) {
                CHECK(yk_space_load_module(s, isoBc.data(), isoBc.size(), nullptr, 0u) == YK_OK);
            } else if (mode == LoadMode::AotFile) {
                CHECK(yk_space_load_module_file(s, isoYknPath.string().c_str(), nullptr, 0u) == YK_OK);
            } else {
                CHECK(yk_space_load_module(s, isoYknBytes.data(), isoYknBytes.size(), nullptr, 0u) == YK_OK);
            }
        };
        loadInto(spA);
        loadInto(spB);

        int32_t tagA = 0;
        int32_t tagB = 0;
        CHECK(yk_space_call(spA, "ext_iso_mod", "getTag", nullptr, &tagA) == YK_OK);
        CHECK(yk_space_call(spB, "ext_iso_mod", "getTag", nullptr, &tagB) == YK_OK);
        CHECK(tagA == 101);
        CHECK(tagB == 202);
        // @External 导入声明不作为模块导出函数暴露给宿主 yk_space_call（双模一致返回 YK_ERR_NOT_FOUND）
        CHECK(yk_space_call(spA, "ext_iso_mod", "isoTag", nullptr, &tagA) == YK_ERR_NOT_FOUND);

        yk_space_destroy(spA);
        yk_space_destroy(spB);
    }

    // 2. 高对齐 class 对象基址与闭包捕获盒运行期真实地址验证（32..4096，含 YK_GC_STRESS=1）
    const std::string alignSrc = R"(
@Align(64)
struct S64(var a: Int)

@Align(4096)
struct S4096(var tag: Int)

class Holder64(var pad: Byte, @Align(64) var x: Int)
class Holder4096(var pad: Byte, var big: S4096)

@Native("host.check_obj_align")
fun checkObjAlign(obj: AnyRef, align: Int): Boolean

@Native("host.check_clo_env_align")
fun checkCloEnvAlign(cb: () -> Int, align: Int): Boolean

fun verifyHeapAndClosureAlign(): Int {
    var i = 0
    while (i < 12) {
        val h64 = Holder64(1, i)
        if (!checkObjAlign(h64, 64)) {
            return -1
        }
        val h4096 = Holder4096(2, S4096(i + 10))
        if (!checkObjAlign(h4096, 4096)) {
            return -2
        }
        val capVal = S4096(i + 200)
        val cbVal: () -> Int = { capVal.tag + 1 }
        if (!checkCloEnvAlign(cbVal, 4096)) {
            return -3
        }
        if (cbVal() != i + 201) {
            return -4
        }
        var capVar = S4096(i + 100)
        val cbVar: () -> Int = {
            capVar.tag = capVar.tag + 1
            capVar.tag
        }
        if (cbVar() != i + 101 || cbVar() != i + 102) {
            return -5
        }
        i++
    }
    return 1
}
)";
    auto alignBc = compileInlineSourceToBytecode("align_host_mod", alignSrc);
    std::filesystem::path alignYknPath = buildInlineSourceToYkn(tmpDir, "align_host_mod", alignSrc);
    auto alignYknBytes = readFileBytes(alignYknPath.string().c_str());

    for (LoadMode mode : allModes) {
        YkSpace* sp = yk_space_create();
        CHECK(yk_space_register_std_natives(sp) == YK_OK);
        CHECK(yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        CHECK(yk_space_register_native(sp, "host.check_obj_align", yk_bind<&cppCheckObjAlign>()) == YK_OK);
        CHECK(yk_space_register_native(sp, "host.check_clo_env_align", yk_bind<&cppCheckClosureEnvAlign>()) == YK_OK);
        if (mode == LoadMode::VmBytes) {
            CHECK(yk_space_load_module(sp, alignBc.data(), alignBc.size(), nullptr, 0u) == YK_OK);
        } else if (mode == LoadMode::AotFile) {
            CHECK(yk_space_load_module_file(sp, alignYknPath.string().c_str(), nullptr, 0u) == YK_OK);
        } else {
            CHECK(yk_space_load_module(sp, alignYknBytes.data(), alignYknBytes.size(), nullptr, 0u) == YK_OK);
        }
        int32_t okRes = 0;
        CHECK(yk_space_call(sp, "align_host_mod", "verifyHeapAndClosureAlign", nullptr, &okRes) == YK_OK);
        CHECK(okRes == 1);
        yk_space_destroy(sp);
    }

    // 3. VM 调用含 (S4096, Byte) 尾部填充参数组合的 AOT 闭包（验证参数帧尾部对齐填充尺寸与 AOT sizeof 一致）
    {
        const std::string aotCloSrc = R"(
@Align(4096)
struct S4096(var tag: Int)

fun makeTailPaddedClosure(base: Int): (S4096, Byte) -> Int {
    return { s, b -> base + s.tag + b.toInt() }
}
)";
        const std::string vmCallerSrc = R"(
@Align(4096)
struct S4096(var tag: Int)

fun invokeTailPaddedFromVm(cb: (S4096, Byte) -> Int): Int {
    return cb(S4096(400), 22)
}
)";
        std::filesystem::path aotCloYkn = buildInlineSourceToYkn(tmpDir, "aot_tail_pad_mod", aotCloSrc);
        auto vmCallerBc = compileInlineSourceToBytecode("vm_tail_pad_caller", vmCallerSrc);

        YkSpace* sp = yk_space_create();
        CHECK(yk_space_register_std_natives(sp) == YK_OK);
        CHECK(yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        CHECK(yk_space_load_module_file(sp, aotCloYkn.string().c_str(), nullptr, 0u) == YK_OK);
        CHECK(yk_space_load_module(sp, vmCallerBc.data(), vmCallerBc.size(), nullptr, 0u) == YK_OK);

        int32_t baseArg = 1000;
        YkClosure* clo = nullptr;
        CHECK(yk_space_call(sp, "aot_tail_pad_mod", "makeTailPaddedClosure", &baseArg, &clo) == YK_OK);
        CHECK(clo != nullptr);
        yk_root_add(sp, clo);

        int32_t vmRes = 0;
        CHECK(yk_space_call(sp, "vm_tail_pad_caller", "invokeTailPaddedFromVm", &clo, &vmRes) == YK_OK);
        CHECK(vmRes == 1422);

        yk_root_remove(sp, clo);
        yk_space_destroy(sp);
    }

    std::filesystem::remove_all(tmpDir, ec);
}

static HANDLE g_concReadyEvent = nullptr;
static HANDLE g_concDoneEvent = nullptr;

int32_t cppHoldSpaceForConcurrencyTest(YkSpace* /*space*/, int32_t a, int32_t b) {
    SetEvent(g_concReadyEvent);
    WaitForSingleObject(g_concDoneEvent, 5000);
    return a + b;
}

void runM4ex3FfiHostTests() {
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / ("yk_host_m4ex3_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    const std::string disabledSrc = R"(
import std.ffi.*

fun testDisabledMemScope(): Int = memScope { 1 }
fun testDisabledReadWStr(): Int = if (readWideString(0) == null) 1 else 0
fun testDisabledReadCStr(): Int = if (readCString(0) == null) 1 else 0
fun testDisabledReadBytes(): Int = readBytes(0, 0).size
fun testDisabledWriteBytes(): Int {
    writeBytes(0, Array<UByte>(0))
    return 1
}
)";

    const std::string ffiSrc = R"(
import std.ffi.*

@Align(64)
struct HostFfiSub(val id: Long, val flags: Int, val _pad: Int = 0)

struct HostFfiPkt(
    var wideMulti: NInt,
    var utf8Label: NInt,
    var scores: NInt,
    var scoreCount: Int,
    var strideHint: Int,
    var alignedSub: NInt,
    var outBytes: NInt,
    var outCap: Int,
    var reserved: Int = 0
)

@External("yk_ext_test.dll", name = "yk_ext_process_ffi_packet")
fun extProcessPkt(@MutablePointer pkt: HostFfiPkt): Int

fun testClosedEscape(): Int {
    var escaped: MemScope? = null
    memScope {
        escaped = this
    }
    return if (escaped!!.cString("x") != 0) 1 else 0
}

fun testPanicInScope(): Int {
    return memScope {
        val pw = wideString("temp-wide-payload-0123456789")
        val pc = cString("temp-cstr-payload-0123456789")
        val pv = pinValue(HostFfiSub(99L, 3))
        if (pw != 0 && pc != 0 && pv != 0) {
            panic("host-ffi-boom")
        }
        0
    }
}

fun testSuccessInterop(): Int {
    val scores = arrayOf(5, 10, 15)
    val outBuf = Array<UByte>(4)
    val rc = memScope {
        var pkt = HostFfiPkt(
            wideString("One\u0000"),
            cString("OK"),
            pin(scores.asSlice(0, 3)),
            3,
            2,
            pinValue(HostFfiSub(100L, 4)),
            pin(outBuf.asMutableSlice(0, 4)),
            4
        )
        val r = extProcessPkt(pkt)
        val back = readWideString(pkt.wideMulti) ?: ""
        val backC = readCString(pkt.utf8Label) ?: ""
        val copied = readBytes(pkt.outBytes, 4)
        if (back != "One" || backC != "OK" || copied[3].toInt() != 163) {
            return -999
        }
        r
    }
    return if (outBuf[0].toInt() == 160 && outBuf[3].toInt() == 163) rc else -888
}
)";

    auto disabledBc = compileInlineSourceToBytecode("host_m4ex3_disabled_mod", disabledSrc);
    std::filesystem::path disabledYknPath = buildInlineSourceToYkn(tmpDir, "host_m4ex3_disabled_mod", disabledSrc);
    auto disabledYknBytes = readFileBytes(disabledYknPath.string().c_str());

    auto bc = compileInlineSourceToBytecode("host_m4ex3_mod", ffiSrc);
    std::filesystem::path yknPath = buildInlineSourceToYkn(tmpDir, "host_m4ex3_mod", ffiSrc);
    auto yknBytes = readFileBytes(yknPath.string().c_str());

    const LoadMode allModes[3] = {LoadMode::VmBytes, LoadMode::AotFile, LoadMode::AotBytes};
    for (LoadMode mode : allModes) {
        // 1. external_enabled == 0：无 @External 的模块可正常装载，但调用所有 std.ffi 原语均立即 panic
        {
            YkSpace* sp = yk_space_create();
            CHECK(sp != nullptr);
            CHECK(yk_space_register_std_natives(sp) == YK_OK);
            CHECK(yk_space_load_module_file(sp, mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
            if (mode == LoadMode::VmBytes) {
                CHECK(yk_space_load_module(sp, disabledBc.data(), disabledBc.size(), nullptr, 0u) == YK_OK);
            } else if (mode == LoadMode::AotFile) {
                CHECK(yk_space_load_module_file(sp, disabledYknPath.string().c_str(), nullptr, 0u) == YK_OK);
            } else {
                CHECK(yk_space_load_module(sp, disabledYknBytes.data(), disabledYknBytes.size(), nullptr, 0u) == YK_OK);
            }
            for (const char* fn : {"testDisabledMemScope", "testDisabledReadWStr", "testDisabledReadCStr", "testDisabledReadBytes", "testDisabledWriteBytes"}) {
                int32_t out = 0;
                CHECK(yk_space_call(sp, "host_m4ex3_disabled_mod", fn, nullptr, &out) == YK_ERR_PANIC);
                CHECK(std::string(yk_space_last_error(sp)).find("external interop is disabled in this space") != std::string::npos);
            }
            yk_space_destroy(sp);
        }

        // 2. 开启 external 与测试 DLL 目录：完整互操作 + 已关闭拦截 + panic 回卷零泄漏
        {
            YkSpace* sp = yk_space_create();
            CHECK(sp != nullptr);
            CHECK(yk_space_register_std_natives(sp) == YK_OK);
            yk_space_set_external_enabled(sp, 1);
            CHECK(yk_space_add_external_search_dir(sp, YK_EXT_TEST_DIR) == YK_OK);
            CHECK(yk_space_load_module_file(sp, mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
            if (mode == LoadMode::VmBytes) {
                CHECK(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u) == YK_OK);
            } else if (mode == LoadMode::AotFile) {
                CHECK(yk_space_load_module_file(sp, yknPath.string().c_str(), nullptr, 0u) == YK_OK);
            } else {
                CHECK(yk_space_load_module(sp, yknBytes.data(), yknBytes.size(), nullptr, 0u) == YK_OK);
            }

            int32_t okRc = 0;
            CHECK(yk_space_call(sp, "host_m4ex3_mod", "testSuccessInterop", nullptr, &okRc) == YK_OK);
            // 1*1000 + 3*10 + (79+75) + 30 + 100 + 4 + 2 = 1320
            CHECK(okRc == 1320);

            int32_t closedOut = 0;
            CHECK(yk_space_call(sp, "host_m4ex3_mod", "testClosedEscape", nullptr, &closedOut) == YK_ERR_PANIC);
            CHECK(std::string(yk_space_last_error(sp)).find("MemScope has already been closed") != std::string::npos);

            yk_gc_collect(sp);
            YkGcStats before{};
            yk_gc_stats(sp, &before);

            for (int i = 0; i < 16; ++i) {
                int32_t out = 0;
                CHECK(yk_space_call(sp, "host_m4ex3_mod", "testPanicInScope", nullptr, &out) == YK_ERR_PANIC);
                CHECK(std::string(yk_space_last_error(sp)).find("host-ffi-boom") != std::string::npos);
            }

            okRc = 0;
            CHECK(yk_space_call(sp, "host_m4ex3_mod", "testSuccessInterop", nullptr, &okRc) == YK_OK);
            CHECK(okRc == 1320);

            yk_gc_collect(sp);
            YkGcStats after{};
            yk_gc_stats(sp, &after);
            CHECK(after.live_objects == before.live_objects);
            CHECK(after.live_bytes == before.live_bytes);
            yk_space_destroy(sp);
        }
    }
    std::filesystem::remove_all(tmpDir, ec);
}

} // namespace

int main(int argc, char** argv) {
    yk_vm_install();

    if (argc >= 2) {
        std::string mode = argv[1];
        if (mode == "--child-concurrent-space") {
            auto hostYkn = readFileBytes(YK_HOST_MOD_YKN_PATH);
            g_concReadyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            g_concDoneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            YkSpace* sp = yk_space_create();
            registerAllTestNatives(sp);
            yk_space_register_native(sp, "host.add_i32", yk_bind<&cppHoldSpaceForConcurrencyTest>());
            CHECK(yk_space_load_module(sp, hostYkn.data(), hostYkn.size(), nullptr, 0u) == YK_OK);

            std::thread other([sp]() {
                WaitForSingleObject(g_concReadyEvent, 5000);
                int32_t arg = 1;
                int32_t res = 0;
                // 另一线程并发进入同一空间应立即触发单线程守卫 panic
                (void)yk_space_call(sp, "host_mod", "stepCounter", &arg, &res);
                SetEvent(g_concDoneEvent);
            });

            struct {
                int32_t a;
                int32_t b;
            } args = {1, 2};
            int32_t out = 0;
            (void)yk_space_call(sp, "host_mod", "computeNative", &args, &out);
            other.join();
            yk_space_destroy(sp);
            return 0;
        }
        if (mode == "--child-native-panic-aot-file" || mode == "--child-native-panic-aot-bytes" || mode == "--child-native-panic-vm") {
            YkSpace* sp = yk_space_create();
            registerAllTestNatives(sp);
            if (mode == "--child-native-panic-aot-file") {
                CHECK(yk_space_load_module_file(sp, YK_HOST_MOD_YKN_PATH, nullptr, 0u) == YK_OK);
            } else if (mode == "--child-native-panic-aot-bytes") {
                auto hostYkn = readFileBytes(YK_HOST_MOD_YKN_PATH);
                CHECK(yk_space_load_module(sp, hostYkn.data(), hostYkn.size(), nullptr, 0u) == YK_OK);
            } else {
                auto bc = compileHostModBytecode();
                CHECK(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u) == YK_OK);
            }
            yk_space_call(sp, "host_mod", "triggerNativeAbort", nullptr, nullptr);
            return 0;
        }
        if (mode == "--child-finalizer-alloc") {
            YkSpace* sp = yk_space_create();
            g_badFinalizerSpace = sp;
            (void)yk_native_wrapper_new(sp, nullptr, badAllocFinalizer);
            yk_gc_collect(sp);
            yk_space_destroy(sp);
            return 0;
        }
        if (mode == "--child-cpp-exception-aot-file" || mode == "--child-cpp-exception-aot-bytes" || mode == "--child-cpp-exception-vm") {
            YkSpace* sp = yk_space_create();
            registerAllTestNatives(sp);
            if (mode == "--child-cpp-exception-aot-file") {
                CHECK(yk_space_load_module_file(sp, YK_HOST_MOD_YKN_PATH, nullptr, 0u) == YK_OK);
            } else if (mode == "--child-cpp-exception-aot-bytes") {
                auto hostYkn = readFileBytes(YK_HOST_MOD_YKN_PATH);
                CHECK(yk_space_load_module(sp, hostYkn.data(), hostYkn.size(), nullptr, 0u) == YK_OK);
            } else {
                auto bc = compileHostModBytecode();
                CHECK(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u) == YK_OK);
            }
            yk_space_call(sp, "host_mod", "triggerCppExceptionFromNative", nullptr, nullptr);
            return 0;
        }
        if (mode == "--child-acg") {
            PROCESS_MITIGATION_DYNAMIC_CODE_POLICY policy{};
            policy.ProhibitDynamicCode = 1;
            BOOL ok = SetProcessMitigationPolicy(ProcessDynamicCodePolicy, &policy, sizeof(policy));
            if (!ok) {
                std::cerr << "SetProcessMitigationPolicy(ProcessDynamicCodePolicy) failed: " << GetLastError() << "\n";
                return 2;
            }
            auto hostYkn = readFileBytes(YK_HOST_MOD_YKN_PATH);
            YkSpace* sp = yk_space_create();
            registerAllTestNatives(sp);

            // ACG 策略下：字节自装载必须返回 YK_ERR_DENIED
            YkStatus memSt = yk_space_load_module(sp, hostYkn.data(), hostYkn.size(), nullptr, 0u);
            if (memSt != YK_ERR_DENIED) {
                std::cerr << "expected YK_ERR_DENIED under ACG byte load, got " << static_cast<int>(memSt) << " (" << yk_space_last_error(sp) << ")\n";
                yk_space_destroy(sp);
                return 3;
            }

            // ACG 策略下：文件装载（LoadLibraryW）必须正常成功并可执行
            YkStatus fileSt = yk_space_load_module_file(sp, YK_HOST_MOD_YKN_PATH, nullptr, 0u);
            if (fileSt != YK_OK) {
                std::cerr << "expected YK_OK under ACG file load, got " << static_cast<int>(fileSt) << " (" << yk_space_last_error(sp) << ")\n";
                yk_space_destroy(sp);
                return 4;
            }
            int32_t delta = 7;
            int32_t out = 0;
            if (yk_space_call(sp, "host_mod", "stepCounter", &delta, &out) != YK_OK || out != 17) {
                std::cerr << "ACG loaded module call failed: out=" << out << "\n";
                yk_space_destroy(sp);
                return 5;
            }
            yk_space_destroy(sp);
            return 0;
        }
    }

    auto hostYkn = readFileBytes(YK_HOST_MOD_YKN_PATH);
    auto initPanicYkn = readFileBytes(YK_HOST_INIT_PANIC_YKN_PATH);
    auto bc = compileHostModBytecode();
    auto peerBc = compilePeerVmBytecode();

    const LoadMode allModes[3] = {LoadMode::AotFile, LoadMode::AotBytes, LoadMode::VmBytes};
    for (LoadMode mode : allModes) {
        runSpaceTests(mode, hostYkn, bc);
        runGcHostTests(mode, hostYkn, bc);
        runOopPhase2HostTests(mode, hostYkn, bc);
        runPhase3HostTests(mode, hostYkn, bc);
    }
    runPhase4HostTests(hostYkn, initPanicYkn, bc, peerBc);
    runImageLoaderAndSecurityTests(hostYkn, bc, peerBc);
    runExternalPermissionAndAlignHostTests();
    runM4ex3FfiHostTests();

    // 子进程异常退出与 ACG 策略断言
    SubprocResult conc = runSelfMode(argv[0], "--child-concurrent-space");
    CHECK(conc.exitCode != 0);
    CHECK(conc.stderrText.find("concurrently") != std::string::npos);

    for (const char* flag : {"--child-native-panic-aot-file", "--child-native-panic-aot-bytes", "--child-native-panic-vm"}) {
        SubprocResult r = runSelfMode(argv[0], flag);
        CHECK(r.exitCode != 0);
        CHECK(r.stderrText.find("panic inside native callback") != std::string::npos);
    }

    SubprocResult finAlloc = runSelfMode(argv[0], "--child-finalizer-alloc");
    CHECK(finAlloc.exitCode != 0);
    CHECK(finAlloc.stderrText.find("finalizer") != std::string::npos);

    for (const char* flag : {"--child-cpp-exception-aot-file", "--child-cpp-exception-aot-bytes", "--child-cpp-exception-vm"}) {
        SubprocResult r = runSelfMode(argv[0], flag);
        CHECK(r.exitCode != 0);
        CHECK(r.stderrText.find("host cpp exception") != std::string::npos);
    }

    SubprocResult acg = runSelfMode(argv[0], "--child-acg");
    if (acg.exitCode != 0) {
        std::cerr << "ACG child failed (rc=" << acg.exitCode << "): " << acg.stderrText << "\n";
        return 1;
    }

    std::cout << "All M3 host tests passed (AOT file + AOT bytes + VM + ACG + @External + @Align)!\n";
    return 0;
}
