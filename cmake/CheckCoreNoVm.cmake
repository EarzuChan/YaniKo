if(NOT DEFINED YKRT_CORE_LIB OR NOT EXISTS "${YKRT_CORE_LIB}")
    message(FATAL_ERROR "YKRT_CORE_LIB does not exist: ${YKRT_CORE_LIB}")
endif()

get_filename_component(YK_MSVC_BIN_DIR "${YK_C_COMPILER}" DIRECTORY)
find_program(YK_DUMPBIN NAMES dumpbin dumpbin.exe HINTS "${YK_MSVC_BIN_DIR}" REQUIRED)

execute_process(
    COMMAND "${YK_DUMPBIN}" /SYMBOLS "${YKRT_CORE_LIB}"
    RESULT_VARIABLE YK_DUMP_RC
    OUTPUT_VARIABLE YK_DUMP_OUT
    ERROR_VARIABLE YK_DUMP_ERR
)

if(NOT YK_DUMP_RC EQUAL 0)
    message(FATAL_ERROR "dumpbin /SYMBOLS failed on ${YKRT_CORE_LIB}: ${YK_DUMP_ERR}")
endif()

string(REPLACE "\r\n" "\n" YK_DUMP_LINES "${YK_DUMP_OUT}")
string(REPLACE "\n" ";" YK_DUMP_LIST "${YK_DUMP_LINES}")

foreach(line IN LISTS YK_DUMP_LIST)
    if(line MATCHES "UNDEF" AND line MATCHES "(ykvm_|yk_vm_|ykb_|yk_vm_install)")
        message(FATAL_ERROR "ykrt_core must not reference ykrt_vm symbols, found: ${line}")
    endif()
endforeach()

message(STATUS "Verified ykrt_core has zero references to ykrt_vm symbols")
