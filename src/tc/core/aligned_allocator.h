#pragma once

#include <cstddef>
#include <utility>
#include <type_traits>
#include <new>
#include <vector>

namespace tc::core {

// Alignment for pixel planes: one cache line, enough for AVX-512 loads.
inline constexpr std::size_t kSimdAlignment = 64;

template <class T, std::size_t Align = kSimdAlignment>
struct AlignedAllocator {
    using value_type = T;
    template <class U>
    struct rebind {
        using other = AlignedAllocator<U, Align>;
    };

    AlignedAllocator() noexcept = default;
    template <class U>
    AlignedAllocator(const AlignedAllocator<U, Align>&) noexcept {}

    T* allocate(std::size_t n) {
        return static_cast<T*>(::operator new(n * sizeof(T), std::align_val_t{Align}));
    }
    void deallocate(T* p, std::size_t) noexcept { ::operator delete(p, std::align_val_t{Align}); }

    // resize(n) default-initialises (floats stay uninitialised: callers that need zeros ask for
    // them, e.g. assign(n, 0.0f)); anything with arguments is constructed as usual.
    template <class U>
    void construct(U* p) noexcept(std::is_nothrow_default_constructible_v<U>) {
        ::new (static_cast<void*>(p)) U;
    }
    template <class U, class... Args>
    void construct(U* p, Args&&... args) {
        ::new (static_cast<void*>(p)) U(std::forward<Args>(args)...);
    }

    template <class U>
    bool operator==(const AlignedAllocator<U, Align>&) const noexcept {
        return true;
    }
};

template <class T>
using AlignedVector = std::vector<T, AlignedAllocator<T>>;

}  // namespace tc::core
