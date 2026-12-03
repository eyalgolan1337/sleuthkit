/*
 * The test program's operator new and delete (alloc_hook.h), over malloc
 * and free. The tests run on one thread.
 */
#include "alloc_hook.h"

#include <malloc.h>

#include <cstdlib>
#include <cstring>
#include <new>

namespace {

unsigned long calls = 0;
bool failing = false;
unsigned long fail_at = 0;
bool failed = false;
size_t held = 0;
size_t peak_base = 0;
size_t peak = 0;

void *
allocate(size_t size) noexcept
{
    const unsigned long call = calls++;
    if (failing && !failed && call == fail_at) {
        failed = true;
        return nullptr;
    }
    void *p = malloc(size != 0 ? size : 1);
    if (p != nullptr) {
        held += malloc_usable_size(p);
        if (held > peak) {
            peak = held;
        }
    }
    return p;
}

void
release(void *p) noexcept
{
    if (p != nullptr) {
        held -= malloc_usable_size(p);
        free(p);
    }
}

} // namespace

namespace pooltest {

bool
alloc_hook_active()
{
    // valgrind puts its own operator new in place of some callers' only.
    const char *const preload = getenv("LD_PRELOAD");
    if (preload != nullptr && strstr(preload, "vgpreload") != nullptr) {
        return false;
    }
    const unsigned long before = calls;
    int *volatile probe = new int(0);
    delete probe;
    return calls != before;
}

void
alloc_fail_at(unsigned long nth)
{
    fail_at = calls + nth;
    failed = false;
    failing = true;
}

bool
alloc_fail_end()
{
    failing = false;
    return failed;
}

void
alloc_peak_start()
{
    peak_base = held;
    peak = held;
}

size_t
alloc_peak_bytes()
{
    return peak - peak_base;
}

} // namespace pooltest

void *
operator new(size_t size)
{
    void *p = allocate(size);
    if (p == nullptr) {
        throw std::bad_alloc();
    }
    return p;
}

void *
operator new[](size_t size)
{
    return operator new(size);
}

void *
operator new(size_t size, const std::nothrow_t &) noexcept
{
    return allocate(size);
}

void *
operator new[](size_t size, const std::nothrow_t &) noexcept
{
    return allocate(size);
}

void
operator delete(void *p) noexcept
{
    release(p);
}

void
operator delete[](void *p) noexcept
{
    release(p);
}

void
operator delete(void *p, size_t) noexcept
{
    release(p);
}

void
operator delete[](void *p, size_t) noexcept
{
    release(p);
}

void
operator delete(void *p, const std::nothrow_t &) noexcept
{
    release(p);
}

void
operator delete[](void *p, const std::nothrow_t &) noexcept
{
    release(p);
}
