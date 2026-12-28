// The Windows executable exports the program's state and entry points. The
// import library produced by the linker binds each patch to that executable.
#pragma once

namespace azora::WatchHosts {

inline constexpr const char* windows = R"C(
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdarg.h>

#define EXPORT __declspec(dllexport)
extern _Atomic(void*) __azora_live;
static atomic_bool stopping;
EXPORT _Bool __azora_watch_stopping(void) { return atomic_load(&stopping); }

EXPORT int az_watch_usleep(unsigned int micros) {
    Sleep(micros / 1000 + (micros % 1000 != 0));
    return 0;
}
EXPORT int az_watch_getpid(void) { return _getpid(); }
EXPORT int az_watch_access(const char* file, int mode) { return _access(file, mode); }
EXPORT int az_watch_fseek(FILE* stream, int64_t offset, int origin) { return _fseeki64(stream, offset, origin); }
EXPORT int64_t az_watch_ftell(FILE* stream) { return _ftelli64(stream); }
// The Universal CRT implements these variadic entry points inline in
// stdio.h. Export wrappers for calls originating directly in LLVM IR.
EXPORT int az_watch_snprintf(char* dest, size_t size, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int result = vsnprintf(dest, size, format, args);
    va_end(args);
    return result;
}
EXPORT int az_watch_printf(const char* format, ...) {
    va_list args;
    va_start(args, format);
    int result = vprintf(format, args);
    va_end(args);
    return result;
}
EXPORT int az_watch_dprintf(int fd, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int result = vfprintf(fd == 2 ? stderr : stdout, format, args);
    va_end(args);
    return result;
}
EXPORT int az_watch_clock_gettime(int clock, int64_t* value) {
    if (clock) {
        LARGE_INTEGER freq, ticks;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&ticks);
        value[0] = ticks.QuadPart / freq.QuadPart;
        value[1] = (ticks.QuadPart % freq.QuadPart) * 1000000000LL / freq.QuadPart;
    } else {
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        uint64_t ticks = (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - 116444736000000000ULL;
        value[0] = ticks / 10000000;
        value[1] = (ticks % 10000000) * 100;
    }
    return 0;
}

// A Windows thread's exit code is 32 bits. Hold the full Azora result
// alongside the HANDLE until the joining task acquires it.
struct task { HANDLE thread; void* (*body)(void*); void* context; void* result; };
static unsigned __stdcall execute(void* arg) {
    struct task* job = arg;
    job->result = job->body(job->context);
    return 0;
}
EXPORT int az_watch_pthread_create(void** slot, void* attrs, void* (*body)(void*), void* context) {
    struct task* job = calloc(1, sizeof(*job));
    if (!job) return 1;
    job->body = body;
    job->context = context;
    job->thread = (HANDLE)_beginthreadex(NULL, 0, execute, job, 0, NULL);
    if (!job->thread) { free(job); return 1; }
    *slot = job;
    return 0;
}
EXPORT int az_watch_pthread_join(struct task* job, void** result) {
    if (WaitForSingleObject(job->thread, INFINITE) != WAIT_OBJECT_0) return 1;
    if (result) *result = job->result;
    CloseHandle(job->thread);
    free(job);
    return 0;
}

static unsigned __stdcall loader(void* unused) {
    // Use the executable's directory, independent of the process's cwd,
    // argv encoding or the compiler's spelling of a mounted Windows path.
    wchar_t file[32768];
    DWORD size = GetModuleFileNameW(NULL, file, 32768);
    if (!size || size >= 32768) return 1;
    wchar_t* name = wcsrchr(file, L'\\');
    if (!name) return 1;
    ++name;
    unsigned long long id;
    unsigned slots;
    while (scanf("%llu %u", &id, &slots) == 2) {
        if (swprintf(name, 32768 - (name - file), L"%llu.patch", id) < 0) break;
        HMODULE image = LoadLibraryExW(file, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        void* table = image ? (void*)GetProcAddress(image, "__azora_patch") : NULL;
        if (!table) {
            fprintf(stderr, "[watch] LoadLibrary failed (%lu), keeping running program\n", GetLastError());
            if (image) FreeLibrary(image);
            continue;
        }
        atomic_store_explicit(&__azora_live, table, memory_order_release);
        fprintf(stderr, "[watch] hot reload applied\n");
    }
    atomic_store(&stopping, 1);
    Sleep(2000);
    _exit(0);
}
int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    HANDLE reader = (HANDLE)_beginthreadex(NULL, 0, loader, NULL, 0, NULL);
    if (!reader) return 1;
    CloseHandle(reader);
    argv[1] = argv[0];
    return AZORA_ENTRY;
}
)C";

}  // namespace azora::WatchHosts
