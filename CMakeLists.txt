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
    ykrt/core/vm_bridge.h
)
target_include_directories(ykrt_core
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/ykrt"
)
yk_apply_common_flags(ykrt_core)

# 字节码虚拟机（C11，向 ykrt_core 注册）
add_library(ykrt_vm STATIC
    ykrt/vm/ykb_format.h
    ykrt/vm/ykb_loader.c
    ykrt/vm/vm.c
)
target_include_directories(ykrt_vm
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/ykrt"
)
target_link_libraries(ykrt_vm PUBLIC ykrt_core)
yk_apply_common_flags(ykrt_vm)

# 编译器库（C++20）
add_library(ykc STATIC
    ykc/common/diagnostic.hpp
    ykc/common/types.hpp
    ykc/frontend/token.hpp
    ykc/frontend/lexer.hpp
    ykc/frontend/lexer.cpp
    ykc/frontend/ast.hpp
    ykc/frontend/parser.hpp
    ykc/frontend/parser.cpp
    ykc/frontend/hir.hpp
    ykc/frontend/typechecker.hpp
    ykc/frontend/typechecker.cpp
    ykc/lowering/lir.hpp
    ykc/lowering/lowering.hpp
    ykc/lowering/lowering.cpp
    ykc/backend/bytecode_emitter.hpp
    ykc/backend/bytecode_emitter.cpp
    ykc/compiler_api.cpp
)
target_include_directories(ykc
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/ykc"
        "${CMAKE_CURRENT_SOURCE_DIR}/ykrt"
)
yk_apply_common_flags(ykc)

# CLI：yani.exe
add_executable(yani
    cli/main.cpp
)
target_include_directories(yani PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(yani PRIVATE ykc ykrt_vm ykrt_core)
yk_apply_common_flags(yani)

# 对外头文件纯 C11 编译检查
add_library(c_header_check OBJECT
    tests/c_header_check.c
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

# 格式检查目标
add_custom_target(format-check
    COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckFormat.cmake"
    COMMENT "Checking C/C++ formatting with clang-format"
    VERBATIM
)

enable_testing()
add_test(
    NAME yk_tests
    COMMAND yk_tests --yani "$<TARGET_FILE:yani>" --cases "${CMAKE_CURRENT_SOURCE_DIR}/tests/cases"
)
