#include "tc/io/channel_names.h"

namespace tc::io {

namespace {
std::string_view rgbaSuffix(std::string_view s) {
    if (s == "R" || s == "r") return "red";
    if (s == "G" || s == "g") return "green";
    if (s == "B" || s == "b") return "blue";
    if (s == "A" || s == "a") return "alpha";
    return {};
}
}  // namespace

std::string tcChannelName(std::string_view fileName) {
    const auto dot = fileName.rfind('.');
    if (dot == std::string_view::npos) {
        if (auto s = rgbaSuffix(fileName); !s.empty()) return "rgba." + std::string(s);
        if (fileName == "Z") return "depth.Z";
        return "other." + std::string(fileName);
    }
    const std::string_view layer = fileName.substr(0, dot), suffix = fileName.substr(dot + 1);
    const std::string_view mapped = rgbaSuffix(suffix);
    return std::string(layer) + "." + std::string(mapped.empty() ? suffix : mapped);
}

}  // namespace tc::io
