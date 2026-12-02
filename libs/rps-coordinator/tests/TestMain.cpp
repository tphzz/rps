#include "TestFramework.hpp"
#include "AllocationGuard.hpp"

#include <cstdio>
#include <cstdlib>
#include <new>

#ifdef _WIN32
#include <malloc.h>
#endif

namespace {

inline void recordAllocIfGuarded() noexcept {
    if (rps::test::allocGuardDepth().load(std::memory_order_relaxed) > 0) {
        rps::test::allocViolationCount().fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace

// Global operator new/delete overrides in the test executable to enforce
// zero-allocation guarantees during RT audio processing tests.
void* operator new(std::size_t size) {
    recordAllocIfGuarded();
    void* p = std::malloc(size > 0 ? size : 1);
    if (!p) throw std::bad_alloc();
    return p;
}

void* operator new[](std::size_t size) {
    recordAllocIfGuarded();
    void* p = std::malloc(size > 0 ? size : 1);
    if (!p) throw std::bad_alloc();
    return p;
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    recordAllocIfGuarded();
    return std::malloc(size > 0 ? size : 1);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    recordAllocIfGuarded();
    return std::malloc(size > 0 ? size : 1);
}

void operator delete(void* p) noexcept {
    std::free(p);
}

void operator delete[](void* p) noexcept {
    std::free(p);
}

void operator delete(void* p, std::size_t) noexcept {
    std::free(p);
}

void operator delete[](void* p, std::size_t) noexcept {
    std::free(p);
}

void* operator new(std::size_t size, std::align_val_t al) {
    recordAllocIfGuarded();
    const std::size_t alignment = static_cast<std::size_t>(al);
    const std::size_t allocSize = size > 0 ? size : alignment;
#ifdef _WIN32
    void* p = _aligned_malloc(allocSize, alignment);
#else
    void* p = nullptr;
    if (posix_memalign(&p, alignment < sizeof(void*) ? sizeof(void*) : alignment, allocSize) != 0) {
        p = nullptr;
    }
#endif
    if (!p) throw std::bad_alloc();
    return p;
}

void* operator new[](std::size_t size, std::align_val_t al) {
    return ::operator new(size, al);
}

void operator delete(void* p, std::align_val_t) noexcept {
#ifdef _WIN32
    _aligned_free(p);
#else
    std::free(p);
#endif
}

void operator delete[](void* p, std::align_val_t al) noexcept {
    ::operator delete(p, al);
}

void operator delete(void* p, std::size_t, std::align_val_t al) noexcept {
    ::operator delete(p, al);
}

void operator delete[](void* p, std::size_t, std::align_val_t al) noexcept {
    ::operator delete(p, al);
}

int main() {
    std::printf("=== rps-coordinator unit tests ===\n\n");
    return rps::test::runAllTests();
}
