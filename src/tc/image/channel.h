#pragma once

#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "tc/core/hash.h"

namespace tc::image {

// Ordered, unique set of channel names using EXR layer naming ("rgba.red", "depth.Z", "motion.u").
// Order is insertion order; channel index i maps to plane i of an ImageBuffer.
class ChannelSet {
public:
    ChannelSet() = default;
    ChannelSet(std::initializer_list<std::string_view> names);

    void insert(std::string_view name);
    int indexOf(std::string_view name) const;  // -1 if absent
    bool contains(std::string_view name) const { return indexOf(name) >= 0; }

    std::size_t size() const { return names_.size(); }
    bool empty() const { return names_.empty(); }
    const std::string& operator[](std::size_t i) const { return names_[i]; }
    auto begin() const { return names_.begin(); }
    auto end() const { return names_.end(); }

    void hash(core::Hasher& h) const;

    friend bool operator==(const ChannelSet&, const ChannelSet&) = default;

private:
    std::vector<std::string> names_;
};

const ChannelSet& rgbaChannels();

}  // namespace tc::image
