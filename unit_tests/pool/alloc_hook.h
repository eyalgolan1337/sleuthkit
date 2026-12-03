/*
 * The test program's own operator new, to make an allocation fail and to
 * measure the memory held (alloc_hook.cpp). It counts the allocations of
 * operator new only (C++ code), not malloc's.
 *
 * A tool that puts its own operator new in place (valgrind) leaves the hook
 * unused: active() is then false, and a test that needs it does nothing.
 */
#ifndef TSK_UNIT_TESTS_POOL_ALLOC_HOOK_H
#define TSK_UNIT_TESTS_POOL_ALLOC_HOOK_H

#include <cstddef>

namespace pooltest {

// True if the program's allocations go through the hook.
bool alloc_hook_active();

// From now on, the allocation number `nth` (0 is the next one) fails once
// (operator new throws std::bad_alloc, the nothrow form returns NULL).
void alloc_fail_at(unsigned long nth);

// Stops that. Returns whether an allocation was made to fail.
bool alloc_fail_end();

// Starts measuring: the most bytes held at one time from now on, over
// what is held now.
void alloc_peak_start();
size_t alloc_peak_bytes();

} // namespace pooltest

#endif
