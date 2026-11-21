#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace tc::core {

using Hash = std::uint64_t;

// Incremental hasher for cache keys. FNV-1a for now; swap for xxh3 when it shows up in profiles.
// Only feed it padding-free trivially copyable values (padding bytes are indeterminate).
class Hasher {
public:
    Hasher& add(const void* data, std::size_t size) {
        const auto* bytes = static_cast<const unsigned char*>(data);
        for (std::size_t i = 0; i < size; ++i) {
            h_ ^= bytes[i];
            h_ *= 0x100000001b3ull;
        }
        return *this;
    }

    template <class T>
        requires std::is_trivially_copyable_v<T> && (!std::is_pointer_v<T>)
    Hasher& add(const T& value) {
        return add(&value, sizeof(T));
    }

    Hasher& add(std::string_view s) {
        add(s.size());
        return add(s.data(), s.size());
    }
    Hasher& add(const char* s) { return add(std::string_view(s)); }

    Hash value() const { return h_; }

private:
    Hash h_ = 0xcbf29ce484222325ull;
};

}  // namespace tc::core
