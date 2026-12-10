find_program(YK_CLANG_FORMAT NAMES clang-format REQUIRED)

file(GLOB_RECURSE YK_FORMAT_FILES
    "${CMAKE_CURRENT_LIST_DIR}/../include/*.h"
    "${CMAKE_CURRENT_LIST_DIR}/../include/*.hpp"
    "${CMAKE_CURRENT_LIST_DIR}/../ykrt/*.h"
    "${CMAKE_CURRENT_LIST_DIR}/../ykrt/*.c"
    "${CMAKE_CURRENT_LIST_DIR}/../ykc/*.h"
    "${CMAKE_CURRENT_LIST_DIR}/../ykc/*.hpp"
    "${CMAKE_CURRENT_LIST_DIR}/../ykc/*.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/../cli/*.h"
    "${CMAKE_CURRENT_LIST_DIR}/../cli/*.hpp"
    "${CMAKE_CURRENT_LIST_DIR}/../cli/*.c"
    "${CMAKE_CURRENT_LIST_DIR}/../cli/*.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/../tests/*.h"
    "${CMAKE_CURRENT_LIST_DIR}/../tests/*.hpp"
    "${CMAKE_CURRENT_LIST_DIR}/../tests/*.c"
    "${CMAKE_CURRENT_LIST_DIR}/../tests/*.cpp"
)

if(YK_FORMAT_FILES)
    execute_process(
        COMMAND "${YK_CLANG_FORMAT}" --dry-run --Werror ${YK_FORMAT_FILES}
        RESULT_VARIABLE YK_FORMAT_RC
    )
    if(NOT YK_FORMAT_RC EQUAL 0)
        message(FATAL_ERROR "clang-format check failed")
    endif()
    message(STATUS "clang-format check passed")
else()
    message(STATUS "No C/C++ files found to check")
endif()
