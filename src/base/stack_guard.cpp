// See stack_guard.h. Stacks grow downward on every target the port builds for.
#include "base/stack_guard.h"

#include "base/failure.h"

#include <cstddef>
#include <cstdint>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#endif

namespace azora {

namespace {

// Each thread has its own stack: the main thread's, and those the interpreter starts for tasks.
thread_local const char* stackBase = nullptr;
thread_local std::size_t stackLimit = 0;

}  // namespace

void initStackGuard() {
    char marker = 0;
    stackBase = &marker;
    std::size_t size = 8u << 20;  // the usual main-thread stack when the OS reports none
#ifdef _WIN32
    ULONG_PTR low,high; GetCurrentThreadStackLimits(&low,&high); size=high-low;
#else
    struct rlimit limit {};
    if (getrlimit(RLIMIT_STACK, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur > 0) {
        size = (std::size_t)limit.rlim_cur;
    }
#endif
    // Leave room for the frames between here and main, and for unwinding.
    const std::size_t margin = 512u << 10;
    stackLimit = size > 2 * margin ? size - margin : size / 2;
}

void initStackGuard(std::size_t stackSize) {
    char marker = 0;
    stackBase = &marker;
    const std::size_t margin = 256u << 10;
    stackLimit = stackSize > 2 * margin ? stackSize - margin : stackSize / 2;
}

bool stackExhausted() {
    if (!stackBase) return false;
    char marker = 0;
    std::size_t used = (std::size_t)((std::uintptr_t)stackBase - (std::uintptr_t)&marker);
    return used > stackLimit;
}

void checkStack() {
    if (!stackBase) return;
    char marker = 0;
    std::size_t used = (std::size_t)((std::uintptr_t)stackBase - (std::uintptr_t)&marker);
    if (used > stackLimit) failWith(FailureKind::StackOverflow, "");
}

}  // namespace azora
