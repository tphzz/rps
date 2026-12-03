#pragma once

#include <atomic>
#include <cstdint>

namespace rps::test {

/// Global RT allocation trap controls (defined in TestMain.cpp for the test binary only).
inline std::atomic<int>& allocGuardDepth() {
    static std::atomic<int> depth{0};
    return depth;
}

inline std::atomic<uint64_t>& allocViolationCount() {
    static std::atomic<uint64_t> count{0};
    return count;
}

/// RAII scope that counts any heap allocation (operator new / new[]) across all threads
/// while active. Used to prove zero allocations inside GraphExecutor::processBlock().
class ScopedNoAlloc {
public:
    ScopedNoAlloc()
        : m_startCount(allocViolationCount().load(std::memory_order_acquire)) {
        allocGuardDepth().fetch_add(1, std::memory_order_acq_rel);
    }

    ~ScopedNoAlloc() {
        allocGuardDepth().fetch_sub(1, std::memory_order_acq_rel);
    }

    ScopedNoAlloc(const ScopedNoAlloc&) = delete;
    ScopedNoAlloc& operator=(const ScopedNoAlloc&) = delete;

    uint64_t allocations() const {
        return allocViolationCount().load(std::memory_order_acquire) - m_startCount;
    }

private:
    uint64_t m_startCount;
};

} // namespace rps::test
