cmake_minimum_required(VERSION 3.26)
project(YaniKo LANGUAGES C CXX)

set(YK_CRT "MD" CACHE STRING "MSVC runtime library linkage (MD or MT)")
set_property(CACHE YK_CRT PROPERTY STRINGS MD MT)
if(YK_CRT STREQUAL "MT")
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
else()
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
endif()

set(YK_TARGET_ARCH "x64" CACHE STRING "Target architecture (x64 or arm64)")
set_property(CACHE YK_TARGET_ARCH PROPERTY STRINGS x64 arm64)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

function(yk_apply_common_flags target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE
            /utf-8
            /W4
            /WX
            /permissive-
            $<$<COMPILE_LANGUAGE:C>:/std:c11>
            $<$<COMPILE_LANGUAGE:CXX>:/std:c++20>
        )
        target_compile_definitions(${target_name} PRIVATE
            WIN32_LEAN_AND_MEAN
            NOMINMAX
        )
    endif()
endfunction()

# 运行时核心（C11，严禁引用 ykrt_vm 符号）
add_library(ykrt_core STATIC
    ykrt/core/space.c
    ykrt/core/gc_string.c
    ykrt/core/format.c
    ykrt/core/space_internal.h
    ykrt/core/vm_bridge.h
)
target_include_directories(ykrt_core
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/ykrt"
)
yk_apply_common_flags(ykrt_core)

# 构建期检查：确认 ykrt_core 未引用任何 ykrt_vm 符号
add_custom_command(TARGET ykrt_core POST_BUILD
    COMMAND "${CMAKE_COMMAND}"
        "-DYKRT_CORE_LIB=$<TARGET_FILE:ykrt_core>"
        "-DYK_C_COMPILER=${CMAKE_C_COMPILER}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckCoreNoVm.cmake"
    COMMENT "Checking ykrt_core does not reference ykrt_vm symbols"
    VERBATIM
)

# 字节码虚拟机（C11，向 ykrt_core 注册）
add_library(ykrt_vm STATIC
    ykrt/vm/ykb_format.h
    ykrt/vm/ykb_internal.h
    ykrt/vm/ykb_loader.c
    ykrt/vm/vm.c
)
target_include_directories(ykrt_vm
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/ykrt"
)
target_link_libraries(ykrt_vm PUBLIC ykrt_core)
yk_apply_common_flags(ykrt_vm)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/std/prelude/Prelude.yk")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/std/prelude/Prelude.yk" YK_PRELUDE_SRC_RAW)
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/ykc/prelude_embed.hpp.in" "${CMAKE_BINARY_DIR}/generated/yk_prelude_embed.hpp" @ONLY)

# 编译器库（C++20）
add_library(ykc STATIC
    ykc/common/diagnostic.hpp
    ykc/common/types.hpp
    ykc/common/types.cpp
    ykc/frontend/token.hpp
    ykc/frontend/lexer.hpp
    ykc/frontend/lexer.cpp
    ykc/frontend/ast.hpp
    ykc/frontend/parser.hpp
    ykc/frontend/parser.cpp
    ykc/frontend/hir.hpp
    ykc/frontend/typechecker.hpp
    ykc/frontend/typechecker.cpp
    ykc/frontend/typechecker_expr.cpp
    ykc/lowering/lir.hpp
    ykc/lowering/lowering.hpp
    ykc/lowering/lowering.cpp
    ykc/backend/bytecode_emitter.hpp
    ykc/backend/bytecode_emitter.cpp
    ykc/backend/mangler.hpp
    ykc/backend/mangler.cpp
    ykc/backend/c11_emitter.hpp
    ykc/backend/c11_emitter.cpp
    ykc/compiler_api.cpp
)
target_include_directories(ykc
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/ykc"
        "${CMAKE_CURRENT_SOURCE_DIR}/ykrt"
        "${CMAKE_BINARY_DIR}/generated"
)
yk_apply_common_flags(ykc)

# AOT 链接用最小宿主入口对象（只依赖 ykrt_core）
add_library(yani_host_main OBJECT
    cli/host_main.c
)
target_include_directories(yani_host_main PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
yk_apply_common_flags(yani_host_main)

# 最小字节码宿主壳：yani-host.exe（依赖 ykrt_core + ykrt_vm）
add_executable(yani_host
    cli/host_main.c
)
set_target_properties(yani_host PROPERTIES OUTPUT_NAME "yani-host")
target_compile_definitions(yani_host PRIVATE YK_HOST_WITH_VM)
target_include_directories(yani_host PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(yani_host PRIVATE ykrt_vm ykrt_core)
yk_apply_common_flags(yani_host)

# CLI：yani.exe
add_executable(yani
    cli/main.cpp
    cli/msvc_toolchain.hpp
    cli/msvc_toolchain.cpp
)
target_include_directories(yani PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/cli"
)
target_link_libraries(yani PRIVATE ykc ykrt_vm ykrt_core)
target_compile_definitions(yani PRIVATE
    "YK_DEFAULT_INCLUDE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/include\""
    "YK_DEFAULT_LIB_DIR=\"${CMAKE_BINARY_DIR}/lib\""
)
if(YK_CRT STREQUAL "MT")
    target_compile_definitions(yani PRIVATE YK_BUILT_MT)
endif()
yk_apply_common_flags(yani)

add_dependencies(yani yani_host_main)
add_custom_command(TARGET yani POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/lib"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_OBJECTS:yani_host_main>" "${CMAKE_BINARY_DIR}/lib/yani_host_main.obj"
    COMMENT "Staging yani_host_main.obj into lib/"
    VERBATIM
)

# 对外头文件纯 C11 编译检查
add_library(c_header_check OBJECT
    tests/c_header_check.c
    tests/c_aot_header_check.c
)
target_include_directories(c_header_check PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
yk_apply_common_flags(c_header_check)

# 测试套件与双模运行器
add_executable(yk_tests
    tests/test_framework.hpp
    tests/main.cpp
    tests/unit/test_frontend.cpp
    tests/unit/test_lowering.cpp
    tests/unit/test_runtime_vm.cpp
    tests/unit/test_aot.cpp
    tests/runner/case_runner.hpp
    tests/runner/case_runner.cpp
)
target_include_directories(yk_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/ykc"
    "${CMAKE_CURRENT_SOURCE_DIR}/ykrt"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
)
target_link_libraries(yk_tests PRIVATE ykc ykrt_vm ykrt_core c_header_check)
yk_apply_common_flags(yk_tests)

set(YK_HOST_IS_ARM64 FALSE)
if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "ARM64|arm64|aarch64")
    set(YK_HOST_IS_ARM64 TRUE)
endif()
set(YK_IS_CROSS FALSE)
if(YK_TARGET_ARCH STREQUAL "arm64" AND NOT YK_HOST_IS_ARM64)
    set(YK_IS_CROSS TRUE)
endif()

# 只链接 ykrt_core 的纯 AOT 验证程序（本机非交叉编译时生成并运行）
if(NOT YK_IS_CROSS)
    set(PURE_AOT_MOD_C "${CMAKE_BINARY_DIR}/generated/pure_aot_mod.c")
    add_custom_command(
        OUTPUT "${PURE_AOT_MOD_C}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/generated"
        COMMAND yani build "${CMAKE_CURRENT_SOURCE_DIR}/tests/pure_aot/pure_aot_mod.yk" --aot --target "${YK_TARGET_ARCH}" --crt "${YK_CRT}" --out "${CMAKE_BINARY_DIR}/generated"
        DEPENDS yani "${CMAKE_CURRENT_SOURCE_DIR}/tests/pure_aot/pure_aot_mod.yk"
        COMMENT "Generating C11 for pure_aot_mod"
        VERBATIM
    )
    add_executable(pure_aot_test
        tests/pure_aot/pure_aot_host.c
        "${PURE_AOT_MOD_C}"
    )
    target_include_directories(pure_aot_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(pure_aot_test PRIVATE ykrt_core)
    yk_apply_common_flags(pure_aot_test)

    set(HOST_MOD_C "${CMAKE_BINARY_DIR}/generated/host_mod.c")
    add_custom_command(
        OUTPUT "${HOST_MOD_C}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/generated"
        COMMAND yani build "${CMAKE_CURRENT_SOURCE_DIR}/tests/host/host_mod.yk" --aot --target "${YK_TARGET_ARCH}" --crt "${YK_CRT}" --out "${CMAKE_BINARY_DIR}/generated"
        DEPENDS yani "${CMAKE_CURRENT_SOURCE_DIR}/tests/host/host_mod.yk"
        COMMENT "Generating C11 for host_mod"
        VERBATIM
    )
    set(HOST_INIT_PANIC_C "${CMAKE_BINARY_DIR}/generated/host_init_panic.c")
    add_custom_command(
        OUTPUT "${HOST_INIT_PANIC_C}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/generated"
        COMMAND yani build "${CMAKE_CURRENT_SOURCE_DIR}/tests/host/host_init_panic.yk" --aot --target "${YK_TARGET_ARCH}" --crt "${YK_CRT}" --out "${CMAKE_BINARY_DIR}/generated"
        DEPENDS yani "${CMAKE_CURRENT_SOURCE_DIR}/tests/host/host_init_panic.yk"
        COMMENT "Generating C11 for host_init_panic"
        VERBATIM
    )
    add_executable(host_tests
        tests/host/host_tests.cpp
        "${HOST_MOD_C}"
        "${HOST_INIT_PANIC_C}"
    )
    target_include_directories(host_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_compile_definitions(host_tests PRIVATE "YK_HOST_MOD_PATH=\"${CMAKE_CURRENT_SOURCE_DIR}/tests/host/host_mod.yk\"")
    target_link_libraries(host_tests PRIVATE ykc ykrt_vm ykrt_core)
    yk_apply_common_flags(host_tests)
endif()

# 格式检查目标
add_custom_target(format-check
    COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckFormat.cmake"
    COMMENT "Checking C/C++ formatting with clang-format"
    VERBATIM
)

enable_testing()
if(NOT YK_IS_CROSS)
    add_test(
        NAME yk_tests
        COMMAND yk_tests --yani "$<TARGET_FILE:yani>" --yani-host "$<TARGET_FILE:yani_host>" --cases "${CMAKE_CURRENT_SOURCE_DIR}/tests/cases" --aot
    )
    add_test(
        NAME yk_tests_gc_stress
        COMMAND yk_tests --yani "$<TARGET_FILE:yani>" --yani-host "$<TARGET_FILE:yani_host>" --cases "${CMAKE_CURRENT_SOURCE_DIR}/tests/cases" --aot
    )
    set_tests_properties(yk_tests_gc_stress PROPERTIES ENVIRONMENT "YK_GC_STRESS=1")
    add_test(
        NAME pure_aot_test
        COMMAND pure_aot_test
    )
    add_test(
        NAME pure_aot_test_gc_stress
        COMMAND pure_aot_test
    )
    set_tests_properties(pure_aot_test_gc_stress PROPERTIES ENVIRONMENT "YK_GC_STRESS=1")
    add_test(
        NAME host_tests
        COMMAND host_tests
    )
    add_test(
        NAME host_tests_gc_stress
        COMMAND host_tests
    )
    set_tests_properties(host_tests_gc_stress PROPERTIES ENVIRONMENT "YK_GC_STRESS=1")
endif()
