#include "tc/image/channel.h"

namespace tc::image {

ChannelSet::ChannelSet(std::initializer_list<std::string_view> names) {
    for (auto n : names) insert(n);
}

void ChannelSet::insert(std::string_view name) {
    if (!contains(name)) names_.emplace_back(name);
}

int ChannelSet::indexOf(std::string_view name) const {
    for (std::size_t i = 0; i < names_.size(); ++i)
        if (names_[i] == name) return static_cast<int>(i);
    return -1;
}

void ChannelSet::hash(core::Hasher& h) const {
    h.add(names_.size());
    for (const auto& n : names_) h.add(std::string_view(n));
}

const ChannelSet& rgbaChannels() {
    static const ChannelSet s{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"};
    return s;
}

}  // namespace tc::image
