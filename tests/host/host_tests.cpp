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
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

extern "C" const YkModuleDesc yk_module_host_mod;
extern "C" const YkModuleDesc yk_module_host_init_panic;

namespace {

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

void runSpaceTests(bool isVm, const std::vector<uint8_t>& bc) {
    YkSpace* s1 = yk_space_create();
    YkSpace* s2 = yk_space_create();
    CHECK(s1 != nullptr && s2 != nullptr);

    registerAllTestNatives(s1, false);
    registerAllTestNatives(s2, true);

    if (isVm) {
        char m1[64] = {0};
        char m2[64] = {0};
        CHECK(yk_space_load_bytecode(s1, bc.data(), bc.size(), m1, sizeof(m1)) == YK_OK);
        CHECK(yk_space_load_bytecode(s2, bc.data(), bc.size(), m2, sizeof(m2)) == YK_OK);
    } else {
        CHECK(yk_space_load_module(s1, "host_mod") == YK_OK);
        CHECK(yk_space_load_module(s2, "host_mod") == YK_OK);
    }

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

    yk_space_enter(s1);
    YkString* nameStr = yk_string_from_cstr(s1, "YaniKo");
    yk_root_add(s1, nameStr);
    struct {
        YkString* name;
        int32_t count;
    } greetArgs = {nameStr, 7};
    YkString* greetRet = nullptr;
    CHECK(yk_space_call(s1, "host_mod", "roundtripText", &greetArgs, &greetRet) == YK_OK);
    yk_root_remove(s1, nameStr);
    yk_space_leave(s1);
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
    yk_space_register_native(badSp, "host.add_i32", yk_bind<&cppAdd>());
    yk_space_register_native(badSp, "host.flip_point", yk_bind<&cppFlipPoint>());
    // 故意漏注册 host.greet
    yk_space_register_native(badSp, "host.call_yk_panic", yk_bind<&cppCallYkPanic>());
    yk_space_register_native(badSp, "host.reenter_and_panic", yk_bind<&cppReenterAndPanic>());
    yk_space_register_native(badSp, "host.opt_str_echo", yk_bind<&cppOptStrEcho>());
    yk_space_register_native(badSp, "host.node_opt", yk_bind<&cppInspectNode>());

    if (isVm) {
        char mn[64] = {0};
        CHECK(yk_space_load_bytecode(badSp, bc.data(), bc.size(), mn, sizeof(mn)) == YK_ERR_NOT_FOUND);
    } else {
        CHECK(yk_space_load_module(badSp, "host_mod") == YK_ERR_NOT_FOUND);
    }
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

void runGcHostTests(bool isVm, const std::vector<uint8_t>& bc) {
    YkSpace* sp = yk_space_create();
    CHECK(sp != nullptr);
    registerAllTestNatives(sp);

    if (isVm) {
        char mn[64] = {0};
        CHECK(yk_space_load_bytecode(sp, bc.data(), bc.size(), mn, sizeof(mn)) == YK_OK);
    } else {
        CHECK(yk_space_load_module(sp, "host_mod") == YK_OK);
    }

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

    // 大栈帧（40 KB 局部 InlineArray）在 AOT 与 VM 下触发前置 stack overflow 保护而不直接崩溃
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

void runOopPhase2HostTests(bool isVm, const std::vector<uint8_t>& bc) {
    auto loadInto = [&](YkSpace* sp) {
        registerAllTestNatives(sp);
        if (isVm) {
            char mn[64] = {0};
            CHECK(yk_space_load_bytecode(sp, bc.data(), bc.size(), mn, sizeof(mn)) == YK_OK);
        } else {
            CHECK(yk_space_load_module(sp, "host_mod") == YK_OK);
        }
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

    // 2. object 初始化 panic 后该空间内永久失败，再次访问仍 panic("initialization of object 'FailOnce' failed")，其他对象照常可用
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

void runPhase3HostTests(bool isVm, const std::vector<uint8_t>& bc) {
    YkSpace* sp = yk_space_create();
    registerAllTestNatives(sp);
    if (isVm) {
        char mn[64] = {0};
        CHECK(yk_space_load_bytecode(sp, bc.data(), bc.size(), mn, sizeof(mn)) == YK_OK);
    } else {
        CHECK(yk_space_load_module(sp, "host_mod") == YK_OK);
    }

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
    const std::string peerSrc = R"yk(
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

interface PeerWorker {
    fun work(cb: (Int) -> Int, x: Int): Int
    val label: String
}

fun interface SamCompute {
    fun calc(v: Int): Int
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
    YkCompileOptions opts{};
    opts.module_name = "vm_peer";
    opts.file_path = "vm_peer.yk";
    opts.source_utf8 = peerSrc.data();
    opts.source_len = peerSrc.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* res = yk_compile(&opts);
    CHECK(res != nullptr);
    if (yk_compile_succeeded(res) != 1) {
        std::cerr << "peer compile failed:\n";
        size_t dc = yk_compile_diag_count(res);
        for (size_t i = 0; i < dc; ++i) {
            const YkDiagnostic* d = yk_compile_diag_at(res, i);
            if (d != nullptr && d->message != nullptr) {
                std::cerr << "  " << d->line << ":" << d->column << ": " << d->message << "\n";
            }
        }
        yk_compile_result_destroy(res);
        std::exit(1);
    }
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(res);
    return out;
}

void runPhase4HostTests(const std::vector<uint8_t>& hostBc, const std::vector<uint8_t>& peerBc) {
    // 1. 验证 AOT / VM 下 @Native 回调内 yk_closure_call 及不跨 C++ 帧的 panic 捕获
    for (int modeIdx = 0; modeIdx < 2; ++modeIdx) {
        bool isVm = (modeIdx == 1);
        YkSpace* sp = yk_space_create();
        registerAllTestNatives(sp);
        if (isVm) {
            char mn[64] = {0};
            CHECK(yk_space_load_bytecode(sp, hostBc.data(), hostBc.size(), mn, sizeof(mn)) == YK_OK);
        } else {
            CHECK(yk_space_load_module(sp, "host_mod") == YK_OK);
        }
        int32_t res = 0;
        CHECK(yk_space_call(sp, "host_mod", "testPhase4NativeClosureBridge", nullptr, &res) == YK_OK);
        // ok1=15, ok2=22, caught=-7777 (+100000), driveSamLoop(3)=13 => 15*100 + 22 + 100000 + 13 = 101535
        CHECK(res == 101535);
        yk_space_destroy(sp);
    }

    // 2. 同 Space 下 AOT 与 VM 模块加载及闭包高频互调 (VM -> AOT -> VM 与 AOT -> VM 乒乓 + GC)
    {
        YkSpace* sp = yk_space_create();
        registerAllTestNatives(sp);
        CHECK(yk_space_load_module(sp, "host_mod") == YK_OK);
        char peerMn[64] = {0};
        CHECK(yk_space_load_bytecode(sp, peerBc.data(), peerBc.size(), peerMn, sizeof(peerMn)) == YK_OK);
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

        // 先通过 AOT 驱动 3 层闭包乒乓链 (AOT -> VM -> AOT -> VM) 120 次并分配垃圾对象
        struct ChurnArgs {
            YkClosure* cb;
            int32_t iters;
        };
        ChurnArgs aotChurn{vmOuter, 120};
        int32_t aotSum = 0;
        CHECK(yk_space_call(sp, "host_mod", "driveClosureChurn", &aotChurn, &aotSum) == YK_OK);
        CHECK(aotSum > 1000);

        // 再通过 VM 驱动 AOT 中层闭包 (VM -> AOT -> VM) 120 次并分配垃圾对象
        ChurnArgs vmChurn{aotMid, 120};
        int32_t vmSum = 0;
        CHECK(yk_space_call(sp, "vm_peer", "driveVmClosureChurn", &vmChurn, &vmSum) == YK_OK);
        CHECK(vmSum > 1000);

        // 触发跨 AOT/VM 闭包 panic 展开（VM vmOuter -> AOT aotMid -> VM vmLeaf(-1) -> panic）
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

        // panic 展开后空间依然健康可继续调用
        int32_t pos = 2;
        int32_t postRet = 0;
        CHECK(yk_closure_call(sp, vmOuter, &pos, &postRet) == YK_OK);
        CHECK(postRet > 0);

        // 释放闭包的根并完整回收，核对无泄漏
        yk_root_remove(sp, vmOuter);
        yk_root_remove(sp, aotMid);
        yk_root_remove(sp, vmLeaf);
        yk_gc_collect(sp);
        YkGcStats endStats{};
        yk_gc_stats(sp, &endStats);
        CHECK(endStats.live_objects == baseStats.live_objects);

        // 3. AOT <-> VM 双向 interface / fun interface SAM / AnyRef 多态与 reg_stack realloc 重入压力测试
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

            // 3a. AOT 调用 VM interface & SAM
            struct VCallArgs {
                void* obj;
                YkClosure* cb;
                int32_t x;
            };
            int32_t deepDepth = 160;
            int32_t expectedDeep160 = 0;
            CHECK(yk_space_call(sp, "vm_peer", "deepVmRec", &deepDepth, &expectedDeep160) == YK_OK);
            VCallArgs aot2vm{vmWorker1, deepCb, 32}; // 32 * 5 = 160 -> deepVmRec(160) + 3 + 3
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
            CHECK(aotSamRes == 55); // 8 * 6 + 7

            // 3b. AOT 检查 VM AnyRef (toString / hashCode / ==)
            struct PairArgs {
                void* a;
                void* b;
            };
            PairArgs inspectVmFromAot{vmWorker1, vmWorker2};
            YkString* vmAnyStr = nullptr;
            CHECK(yk_space_call(sp, "host_mod", "inspectAnyPair", &inspectVmFromAot, &vmAnyStr) == YK_OK);
            CHECK(vmAnyStr != nullptr && std::string(yk_string_data(vmAnyStr), yk_string_len(vmAnyStr)).rfind("VmPeer(vmL,5)|", 0) == 0);
            CHECK(std::string(yk_string_data(vmAnyStr), yk_string_len(vmAnyStr)).rfind("|true") != std::string::npos);

            // 3c. VM 调用 AOT interface & SAM (触发 VM reg_stack realloc!)
            VCallArgs vm2aot{aotWorker1, deepCb, 156}; // 156 + 4 = 160 -> deepVmRec(160) + 4 + 4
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
            CHECK(vmSamRes == 48); // 9 * 5 + 3

            // 3d. VM 通过 AnyRef 调 AOT 自定义 toString / hashCode / equals（每次回调都 realloc VM reg_stack）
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

            // 3e. 跨 AOT <-> VM interface panic 展开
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
            VCallArgs panicCall{aotWorker1, aotBomb, -5}; // -5 + 4 = -1 -> boom-vm-leaf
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

    // 5. 验证闭包相互捕获成环在 AOT 与 VM 下均可 100% 回收，且 @Align(64) 与 args==NULL 安全
    for (int modeIdx = 0; modeIdx < 2; ++modeIdx) {
        bool isVm = (modeIdx == 1);
        YkSpace* sp = yk_space_create();
        registerAllTestNatives(sp);
        if (isVm) {
            char mn[64] = {0};
            CHECK(yk_space_load_bytecode(sp, hostBc.data(), hostBc.size(), mn, sizeof(mn)) == YK_OK);
        } else {
            CHECK(yk_space_load_module(sp, "host_mod") == YK_OK);
        }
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

        // args == NULL 保护（AOT 与 VM）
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

    // 6. AOT 模块 <init> panic 回滚验证（host_init_panic）
    {
        YkSpace* sp = yk_space_create();
        registerAllTestNatives(sp);
        CHECK(yk_space_load_module(sp, "host_init_panic") == YK_ERR_PANIC);
        int32_t out = 0;
        CHECK(yk_space_call(sp, "host_init_panic", "probe", nullptr, &out) != YK_OK);
        yk_gc_collect(sp);
        CHECK(yk_space_load_module(sp, "host_mod") == YK_OK);
        yk_space_destroy(sp);
    }
}

} // namespace

int main(int argc, char** argv) {
    yk_vm_install();
    if (yk_register_module(&yk_module_host_mod) != YK_OK || yk_register_module(&yk_module_host_init_panic) != YK_OK) {
        std::cerr << "failed to register AOT test modules\n";
        return 1;
    }

    if (argc >= 2) {
        std::string mode = argv[1];
        if (mode == "--child-concurrent-space") {
            YkSpace* sp = yk_space_create();
            yk_space_enter(sp);
            std::thread other([sp]() { yk_space_enter(sp); });
            other.join();
            yk_space_leave(sp);
            yk_space_destroy(sp);
            return 0;
        }
        if (mode == "--child-native-panic-aot") {
            YkSpace* sp = yk_space_create();
            registerAllTestNatives(sp);
            CHECK(yk_space_load_module(sp, "host_mod") == YK_OK);
            yk_space_call(sp, "host_mod", "triggerNativeAbort", nullptr, nullptr);
            return 0;
        }
        if (mode == "--child-native-panic-vm") {
            auto bc = compileHostModBytecode();
            YkSpace* sp = yk_space_create();
            registerAllTestNatives(sp);
            char mn[64] = {0};
            CHECK(yk_space_load_bytecode(sp, bc.data(), bc.size(), mn, sizeof(mn)) == YK_OK);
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
        if (mode == "--child-cpp-exception-aot") {
            YkSpace* sp = yk_space_create();
            registerAllTestNatives(sp);
            CHECK(yk_space_load_module(sp, "host_mod") == YK_OK);
            yk_space_call(sp, "host_mod", "triggerCppExceptionFromNative", nullptr, nullptr);
            return 0;
        }
        if (mode == "--child-cpp-exception-vm") {
            auto bc = compileHostModBytecode();
            YkSpace* sp = yk_space_create();
            registerAllTestNatives(sp);
            char mn[64] = {0};
            CHECK(yk_space_load_bytecode(sp, bc.data(), bc.size(), mn, sizeof(mn)) == YK_OK);
            yk_space_call(sp, "host_mod", "triggerCppExceptionFromNative", nullptr, nullptr);
            return 0;
        }
    }

    auto bc = compileHostModBytecode();
    runSpaceTests(false, bc);
    runSpaceTests(true, bc);
    runGcHostTests(false, bc);
    runGcHostTests(true, bc);
    runOopPhase2HostTests(false, bc);
    runOopPhase2HostTests(true, bc);
    runPhase3HostTests(false, bc);
    runPhase3HostTests(true, bc);
    auto peerBc = compilePeerVmBytecode();
    runPhase4HostTests(bc, peerBc);

    // 子进程异常退出断言
    SubprocResult conc = runSelfMode(argv[0], "--child-concurrent-space");
    CHECK(conc.exitCode != 0);
    CHECK(conc.stderrText.find("concurrently") != std::string::npos);

    SubprocResult natAot = runSelfMode(argv[0], "--child-native-panic-aot");
    CHECK(natAot.exitCode != 0);
    CHECK(natAot.stderrText.find("panic inside native callback") != std::string::npos);

    SubprocResult natVm = runSelfMode(argv[0], "--child-native-panic-vm");
    CHECK(natVm.exitCode != 0);
    CHECK(natVm.stderrText.find("panic inside native callback") != std::string::npos);

    SubprocResult finAlloc = runSelfMode(argv[0], "--child-finalizer-alloc");
    CHECK(finAlloc.exitCode != 0);
    CHECK(finAlloc.stderrText.find("finalizer") != std::string::npos);

    SubprocResult cppExAot = runSelfMode(argv[0], "--child-cpp-exception-aot");
    CHECK(cppExAot.exitCode != 0);
    CHECK(cppExAot.stderrText.find("host cpp exception") != std::string::npos);

    SubprocResult cppExVm = runSelfMode(argv[0], "--child-cpp-exception-vm");
    CHECK(cppExVm.exitCode != 0);
    CHECK(cppExVm.stderrText.find("host cpp exception") != std::string::npos);

    std::cout << "All Phase 4 + M2 Phase 1 host tests passed (AOT + VM)!\n";
    return 0;
}
