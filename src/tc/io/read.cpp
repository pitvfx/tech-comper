#include "tc/io/read.h"

#include <OpenImageIO/imagecache.h>
#include <OpenImageIO/imageio.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "tc/io/channel_names.h"

namespace tc::io {

namespace fs = std::filesystem;

namespace {

// Process-wide OIIO cache: thread-safe random access to file pixels, tiles scanline files.
OIIO::ImageCache& imageCache() {
    static OIIO::ImageCache* cache = [] {
        OIIO::ImageCache* c = OIIO::ImageCache::create(/*shared=*/true);
        c->attribute("max_memory_MB", 2048.0f);
        c->attribute("autotile", 256);
        return c;
    }();
    return *cache;
}

std::string padFrame(long frame, std::size_t width) {
    std::string s = std::to_string(std::labs(frame));
    if (s.size() < width) s.insert(0, width - s.size(), '0');
    if (frame < 0) s.insert(0, "-");
    return s;
}

std::shared_ptr<Read::Header> loadHeader(const std::string& path) {
    auto h = std::make_shared<Read::Header>();
    h->path = path;

    auto in = OIIO::ImageInput::open(path);
    if (!in) {
        h->error = OIIO::geterror();
        if (h->error.empty()) h->error = "cannot open " + path;
        return h;
    }
    const OIIO::ImageSpec& spec = in->spec();
    in->close();

    // File coords (y down) -> Nuke coords (y up, origin at display window bottom-left).
    h->fileX0 = spec.full_x;
    h->fileFlip = spec.full_y + spec.full_height;
    h->format = {0, 0, spec.full_width, spec.full_height};
    h->dataWindow = {spec.x - spec.full_x, h->fileFlip - (spec.y + spec.height), spec.x + spec.width - spec.full_x,
                     h->fileFlip - spec.y};

    for (int c = 0; c < spec.nchannels; ++c) {
        const std::string name = tcChannelName(std::string(spec.channel_name(c)));  // OIIO 2.2 has its own string_view
        if (h->channels.contains(name)) continue;  // duplicate after renaming: first wins
        h->channels.insert(name);
        h->fileChannels.push_back(c);
    }
    return h;
}

}  // namespace

std::string Read::resolvePath(double frame) const {
    const long f = std::lround(frame);

    if (const auto hash = path_.find('#'); hash != std::string::npos) {
        auto end = path_.find_first_not_of('#', hash);
        if (end == std::string::npos) end = path_.size();
        return path_.substr(0, hash) + padFrame(f, end - hash) + path_.substr(end);
    }
    if (const auto pct = path_.find('%'); pct != std::string::npos) {
        std::size_t i = pct + 1, width = 0;
        if (i < path_.size() && path_[i] == '0') ++i;
        while (i < path_.size() && path_[i] >= '0' && path_[i] <= '9') width = width * 10 + std::size_t(path_[i++] - '0');
        if (i < path_.size() && path_[i] == 'd') return path_.substr(0, pct) + padFrame(f, width) + path_.substr(i + 1);
    }
    return path_;
}

std::shared_ptr<const Read::Header> Read::header(double frame) const {
    const std::string path = resolvePath(frame);
    std::error_code ec;
    const auto mtime = fs::last_write_time(path, ec);
    const auto size = ec ? 0 : fs::file_size(path, ec);
    if (ec) {
        auto h = std::make_shared<Header>();
        h->path = path;
        h->error = "file not found: " + path;
        return h;
    }

    std::lock_guard lock(mutex_);
    auto it = headers_.find(path);
    if (it != headers_.end() && it->second->mtime == mtime && it->second->size == size) return it->second;
    if (it != headers_.end()) imageCache().invalidate(OIIO::ustring(path));  // file changed on disk

    auto h = loadHeader(path);
    h->mtime = mtime;
    h->size = size;
    headers_[path] = h;
    return h;
}

core::Box2i Read::getRegionOfDefinition(const graph::RenderContext& ctx) const {
    return header(ctx.frame)->dataWindow;
}

image::ChannelSet Read::getChannels(const graph::RenderContext& ctx) const {
    return header(ctx.frame)->channels;
}

void Read::hashParams(core::Hasher& h, const graph::RenderContext& ctx) const {
    const auto hdr = header(ctx.frame);
    h.add(std::string_view(hdr->path)).add(hdr->mtime.time_since_epoch().count()).add(hdr->size);
}

void Read::renderTile(const graph::RenderContext& ctx, std::span<const image::ImageBuffer>,
                      image::ImageBuffer& out) const {
    const auto hdr = header(ctx.frame);
    if (!hdr->error.empty() || out.channelCount() == 0) return;

    const core::Box2i& b = out.bounds();
    const int w = b.width(), h = b.height();
    int chBegin = INT_MAX, chEnd = 0;
    for (int fc : hdr->fileChannels) {
        chBegin = std::min(chBegin, fc);
        chEnd = std::max(chEnd, fc + 1);
    }
    const int nch = chEnd - chBegin;

    // Interleaved file rows, top (highest y) first.
    std::vector<float> buf(std::size_t(w) * std::size_t(h) * std::size_t(nch));
    const int fx1 = b.x1 + hdr->fileX0, fy1 = hdr->fileFlip - b.y2;
    if (!imageCache().get_pixels(OIIO::ustring(hdr->path), 0, 0, fx1, fx1 + w, fy1, fy1 + h, 0, 1, chBegin, chEnd,
                                 OIIO::TypeDesc::FLOAT, buf.data())) {
        std::fprintf(stderr, "tc::io::Read: %s\n", imageCache().geterror().c_str());
        return;
    }

    for (int c = 0; c < out.channelCount(); ++c) {
        const int off = hdr->fileChannels[std::size_t(c)] - chBegin;
        for (int r = 0; r < h; ++r) {
            const float* src = buf.data() + std::size_t(r) * std::size_t(w) * std::size_t(nch) + std::size_t(off);
            float* dst = out.row(c, b.y2 - 1 - r);
            for (int x = 0; x < w; ++x) dst[x] = src[std::size_t(x) * std::size_t(nch)];
        }
    }
}

}  // namespace tc::io
