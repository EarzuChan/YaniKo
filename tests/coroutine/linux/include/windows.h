/*
 * Linux 验证目标专用的最小 windows.h：只覆盖 ykrt 源码实际引用的声明，使真实运行时可在本机编译；
 * 不是移植层，不得被任何 Windows 目标包含；文件装载与外部 DLL 在本目标中一律报告失败
 */
#ifndef YK_TESTS_COROUTINE_LINUX_WINDOWS_H
#define YK_TESTS_COROUTINE_LINUX_WINDOWS_H

#ifdef _WIN32
#error "This header is only for the Linux verification target"
#endif

#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int BOOL;
typedef uint32_t DWORD;
typedef uintptr_t ULONG_PTR;
typedef long long LONGLONG;
typedef void* HANDLE;
typedef void* HMODULE;
typedef void (*FARPROC)(void);
typedef wchar_t* LPWSTR;
typedef const wchar_t* LPCWSTR;
typedef union LARGE_INTEGER {
    LONGLONG QuadPart;
} LARGE_INTEGER;

#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define INVALID_FILE_ATTRIBUTES 0xFFFFFFFFu
#define FILE_ATTRIBUTE_DIRECTORY 0x10u
#define FILE_ATTRIBUTE_NORMAL 0x80u
#define FILE_SHARE_READ 0x1u
#define FILE_SHARE_DELETE 0x4u
#define FILE_BEGIN 0u
#define GENERIC_READ 0x80000000u
#define OPEN_EXISTING 3u
#define ERROR_FILE_NOT_FOUND 2u
#define ERROR_PATH_NOT_FOUND 3u
#define ERROR_NOT_SUPPORTED 50u
#define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x100u
#define LOAD_LIBRARY_SEARCH_DEFAULT_DIRS 0x1000u
#define CP_UTF8 65001u
#define MB_ERR_INVALID_CHARS 0x8u

/* Win32 的 Interlocked 系列为全屏障语义，对应顺序一致的原子操作 */
#define InterlockedIncrement(p) __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedDecrement(p) __atomic_sub_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedExchange(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedExchangePointer(p, v) __atomic_exchange_n((void* volatile*)(p), (void*)(v), __ATOMIC_SEQ_CST)

static inline long InterlockedCompareExchange(volatile long* target, long desired, long expected) {
    __atomic_compare_exchange_n(target, &expected, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

static inline void* InterlockedCompareExchangePointer(void* volatile* target, void* desired, void* expected) {
    __atomic_compare_exchange_n(target, &expected, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

DWORD GetCurrentThreadId(void);
/* 位于协程栈时返回该栈的范围，与 Windows 后端切换 TEB 栈界后的行为一致 */
void GetCurrentThreadStackLimits(ULONG_PTR* low, ULONG_PTR* high);
DWORD GetLastError(void);
void SetLastError(DWORD error);
DWORD GetEnvironmentVariableA(const char* name, char* buffer, DWORD size);

HMODULE LoadLibraryW(LPCWSTR name);
HMODULE LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags);
FARPROC GetProcAddress(HMODULE module, const char* name);
BOOL FreeLibrary(HMODULE module);

DWORD GetFileAttributesW(LPCWSTR path);
DWORD GetFullPathNameW(LPCWSTR path, DWORD capacity, LPWSTR buffer, LPWSTR* file_part);
HANDLE CreateFileW(LPCWSTR path, DWORD access, DWORD share, void* security, DWORD disposition, DWORD flags, HANDLE template_file);
BOOL GetFileSizeEx(HANDLE file, LARGE_INTEGER* size);
BOOL SetFilePointerEx(HANDLE file, LARGE_INTEGER distance, LARGE_INTEGER* position, DWORD method);
BOOL ReadFile(HANDLE file, void* buffer, DWORD size, DWORD* read, void* overlapped);
BOOL CloseHandle(HANDLE handle);
int _wcsicmp(const wchar_t* a, const wchar_t* b);
int MultiByteToWideChar(unsigned code_page, DWORD flags, const char* source, int source_bytes, LPWSTR dest, int dest_chars);

#ifdef __cplusplus
}
#endif

#endif
