#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "coro/context.h"

#include <windows.h>

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static _Thread_local DWORD t_last_error;
static _Thread_local DWORD t_thread_id;

DWORD GetCurrentThreadId(void) {
    if (t_thread_id == 0u) {
        t_thread_id = (DWORD)syscall(SYS_gettid);
    }
    return t_thread_id;
}

void GetCurrentThreadStackLimits(ULONG_PTR* low, ULONG_PTR* high) {
    static _Thread_local uintptr_t t_low;
    static _Thread_local uintptr_t t_high;
    const YkStackRegion* coroutine_stack = ykrt_stack_current();
    if (coroutine_stack != NULL) {
        *low = coroutine_stack->low;
        *high = coroutine_stack->high;
        return;
    }
    if (t_high == 0u) {
        pthread_attr_t attr;
        void* base = NULL;
        size_t size = 0u;
        if (pthread_getattr_np(pthread_self(), &attr) == 0) {
            pthread_attr_getstack(&attr, &base, &size);
            pthread_attr_destroy(&attr);
        }
        t_low = (uintptr_t)base;
        t_high = t_low + size;
    }
    *low = t_low;
    *high = t_high;
}

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
/* 运行时以局部变量地址判断栈余量，而返回后使用检测会把局部变量移到堆上的伪栈，两者不能同时成立 */
const char* __asan_default_options(void) {
    return "detect_stack_use_after_return=0";
}
#endif
#endif

DWORD GetLastError(void) {
    return t_last_error;
}

void SetLastError(DWORD error) {
    t_last_error = error;
}

DWORD GetEnvironmentVariableA(const char* name, char* buffer, DWORD size) {
    const char* value = getenv(name);
    size_t len = (value != NULL) ? strlen(value) : 0u;
    if (len == 0u) {
        return 0u;
    }
    if (len + 1u > size) {
        return (DWORD)(len + 1u);
    }
    memcpy(buffer, value, len + 1u);
    return (DWORD)len;
}

/* ---- 本目标不提供外部 DLL 与文件装载 ---- */

HMODULE LoadLibraryW(LPCWSTR name) {
    (void)name;
    SetLastError(ERROR_NOT_SUPPORTED);
    return NULL;
}

HMODULE LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags) {
    (void)file;
    (void)flags;
    return LoadLibraryW(name);
}

FARPROC GetProcAddress(HMODULE module, const char* name) {
    (void)module;
    (void)name;
    SetLastError(ERROR_NOT_SUPPORTED);
    return NULL;
}

BOOL FreeLibrary(HMODULE module) {
    (void)module;
    return 0;
}

DWORD GetFileAttributesW(LPCWSTR path) {
    (void)path;
    return INVALID_FILE_ATTRIBUTES;
}

DWORD GetFullPathNameW(LPCWSTR path, DWORD capacity, LPWSTR buffer, LPWSTR* file_part) {
    (void)path;
    (void)capacity;
    (void)buffer;
    (void)file_part;
    SetLastError(ERROR_NOT_SUPPORTED);
    return 0u;
}

HANDLE CreateFileW(LPCWSTR path, DWORD access, DWORD share, void* security, DWORD disposition, DWORD flags, HANDLE template_file) {
    (void)path;
    (void)access;
    (void)share;
    (void)security;
    (void)disposition;
    (void)flags;
    (void)template_file;
    SetLastError(ERROR_NOT_SUPPORTED);
    return INVALID_HANDLE_VALUE;
}

BOOL GetFileSizeEx(HANDLE file, LARGE_INTEGER* size) {
    (void)file;
    (void)size;
    return 0;
}

BOOL SetFilePointerEx(HANDLE file, LARGE_INTEGER distance, LARGE_INTEGER* position, DWORD method) {
    (void)file;
    (void)distance;
    (void)position;
    (void)method;
    return 0;
}

BOOL ReadFile(HANDLE file, void* buffer, DWORD size, DWORD* read, void* overlapped) {
    (void)file;
    (void)buffer;
    (void)size;
    (void)read;
    (void)overlapped;
    return 0;
}

BOOL CloseHandle(HANDLE handle) {
    (void)handle;
    return 0;
}

int _wcsicmp(const wchar_t* a, const wchar_t* b) {
    return wcscasecmp(a, b);
}

int MultiByteToWideChar(unsigned code_page, DWORD flags, const char* source, int source_bytes, LPWSTR dest, int dest_chars) {
    (void)code_page;
    (void)flags;
    (void)source;
    (void)source_bytes;
    (void)dest;
    (void)dest_chars;
    SetLastError(ERROR_NOT_SUPPORTED);
    return 0;
}
