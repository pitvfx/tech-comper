#include "tc/io/channel_names.h"

#include <atomic>

#include <cmath>
#include <cstdlib>

namespace tc::io {

namespace {
std::string_view rgbaSuffix(std::string_view s) {
    if (s == "R" || s == "r") return "red";
    if (s == "G" || s == "g") return "green";
    if (s == "B" || s == "b") return "blue";
    if (s == "A" || s == "a") return "alpha";
    return {};
}
std::string_view rgbaLetter(std::string_view s) {
    if (s == "red") return "R";
    if (s == "green") return "G";
    if (s == "blue") return "B";
    if (s == "alpha") return "A";
    return {};
}

std::string padFrame(long frame, std::size_t width) {
    std::string s = std::to_string(std::labs(frame));
    if (s.size() < width) s.insert(0, width - s.size(), '0');
    if (frame < 0) s.insert(0, "-");
    return s;
}
}  // namespace

std::string fileChannelName(std::string_view tcName) {
    const auto dot = tcName.find('.');
    if (dot == std::string_view::npos) return std::string(tcName);
    const std::string_view layer = tcName.substr(0, dot), chan = tcName.substr(dot + 1);
    const std::string_view letter = rgbaLetter(chan);
    if (layer == "rgba" && !letter.empty()) return std::string(letter);
    if (layer == "depth" && chan == "Z") return "Z";
    if (layer == "other") return std::string(chan);
    return std::string(layer) + "." + (letter.empty() ? std::string(chan) : std::string(letter));
}

std::string expandPath(const std::string& in) {
    std::string out;
    std::size_t i = 0;
    if (!in.empty() && in[0] == '~' && (in.size() == 1 || in[1] == '/' || in[1] == '\\')) {
#ifdef _WIN32
        const char* home = std::getenv("USERPROFILE");
#else
        const char* home = std::getenv("HOME");
#endif
        if (home && *home) {
            out = home;
            i = 1;
        }
    }
    auto nameChar = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; };
    while (i < in.size()) {
        if (in[i] != '$') {
            out += in[i++];
            continue;
        }
        const bool braced = i + 1 < in.size() && in[i + 1] == '{';
        std::size_t a = i + (braced ? 2 : 1), b = a;
        while (b < in.size() && nameChar(in[b])) ++b;
        const bool closed = !braced || (b < in.size() && in[b] == '}');
        if (b == a || !closed) {  // not a variable: keep the '$'
            out += in[i++];
            continue;
        }
        const std::string name = in.substr(a, b - a);
        const std::size_t end = braced ? b + 1 : b;
        if (const char* v = std::getenv(name.c_str()))
            out += v;
        else
            out += in.substr(i, end - i);  // unset: kept, so a "can't open" message names it
        i = end;
    }
    return out;
}

std::string resolveFramePath(const std::string& pattern, double frame) {
    const std::string path = expandPath(pattern);
    const long f = std::lround(frame);
    if (const auto hash = path.find('#'); hash != std::string::npos) {
        auto end = path.find_first_not_of('#', hash);
        if (end == std::string::npos) end = path.size();
        return path.substr(0, hash) + padFrame(f, end - hash) + path.substr(end);
    }
    if (const auto pct = path.find('%'); pct != std::string::npos) {
        std::size_t i = pct + 1, width = 0;
        if (i < path.size() && path[i] == '0') ++i;
        while (i < path.size() && path[i] >= '0' && path[i] <= '9') width = width * 10 + std::size_t(path[i++] - '0');
        if (i < path.size() && path[i] == 'd') return path.substr(0, pct) + padFrame(f, width) + path.substr(i + 1);
    }
    return path;
}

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

namespace {
std::atomic<std::uint64_t> gWriteGeneration{0};
}

std::uint64_t fileWriteGeneration() { return gWriteGeneration.load(std::memory_order_acquire); }
void bumpFileWriteGeneration() { gWriteGeneration.fetch_add(1, std::memory_order_acq_rel); }

}  // namespace tc::io
