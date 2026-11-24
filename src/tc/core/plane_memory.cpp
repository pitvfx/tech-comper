#include "tc/core/plane_memory.h"

#include <atomic>
#include <mutex>
#include <new>
#include <vector>

#if defined(__linux__)
#include <sys/mman.h>
#endif

namespace tc::core {

namespace {

// AddressSanitizer must see every plane allocated and freed on its own, or a use after free of a
// tile would read a recycled block without a report: sanitizer builds skip the pool.
#if defined(__SANITIZE_ADDRESS__)
constexpr bool kPooled = false;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
constexpr bool kPooled = false;
#else
constexpr bool kPooled = true;
#endif
#else
constexpr bool kPooled = true;
#endif

constexpr std::size_t kSlabBytes = std::size_t{2} << 20;  // one transparent huge page
static_assert(kSlabBytes % kPlaneBlockBytes == 0);

void* allocateHuge(std::size_t bytes) {
    void* p = ::operator new(bytes, std::align_val_t{kSlabBytes});
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    madvise(p, bytes, MADV_HUGEPAGE);  // advice only: works without THP, just slower
#endif
    return p;
}

void freeHuge(void* p) noexcept { ::operator delete(p, std::align_val_t{kSlabBytes}); }

std::size_t roundUp(std::size_t bytes) { return (bytes + kSlabBytes - 1) / kSlabBytes * kSlabBytes; }

struct Pool {
    std::mutex mutex;
    std::vector<void*> free;  // blocks ready for reuse, most recently freed last (warmest in cache)
    std::size_t slabBytes = 0;
    std::atomic<std::size_t> largeBytes{0};
};

Pool& pool() {
    // Never destroyed: planes may be freed during static destruction (caches, tests).
    static Pool* p = new Pool;
    return *p;
}

}  // namespace

float* allocatePlane(std::size_t floats) {
    const std::size_t bytes = floats * sizeof(float);
    if (bytes == 0) return nullptr;
    if (!kPooled) return static_cast<float*>(::operator new(bytes, std::align_val_t{64}));
    Pool& pl = pool();
    if (bytes > kPlaneBlockBytes) {
        pl.largeBytes += roundUp(bytes);
        return static_cast<float*>(allocateHuge(roundUp(bytes)));
    }
    std::lock_guard lock(pl.mutex);
    if (pl.free.empty()) {
        char* slab = static_cast<char*>(allocateHuge(kSlabBytes));
        pl.slabBytes += kSlabBytes;
        // Hand out the start first: pushed in reverse, popped from the back.
        for (std::size_t off = kSlabBytes; off > 0; off -= kPlaneBlockBytes) pl.free.push_back(slab + off - kPlaneBlockBytes);
    }
    void* p = pl.free.back();
    pl.free.pop_back();
    return static_cast<float*>(p);
}

void freePlane(float* plane, std::size_t floats) noexcept {
    if (!plane) return;
    if (!kPooled) return ::operator delete(plane, std::align_val_t{64});
    const std::size_t bytes = floats * sizeof(float);
    Pool& pl = pool();
    if (bytes > kPlaneBlockBytes) {
        pl.largeBytes -= roundUp(bytes);
        freeHuge(plane);
        return;
    }
    std::lock_guard lock(pl.mutex);
    try {
        pl.free.push_back(plane);
    } catch (...) {
        // Out of memory growing the list: lose the block (it stays in its slab).
    }
}

PlaneMemoryStats planeMemoryStats() {
    Pool& pl = pool();
    std::lock_guard lock(pl.mutex);
    return {pl.slabBytes, pl.free.size(), pl.largeBytes.load()};
}

}  // namespace tc::core
