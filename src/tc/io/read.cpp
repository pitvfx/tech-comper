#include "tc/io/read.h"

#include <OpenImageIO/imageio.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

#include "tc/color/color.h"
#include "tc/io/channel_names.h"
#include "tc/render/parallel.h"

namespace tc::io {

namespace fs = std::filesystem;

namespace {



// OpenEXR's own thread pool off: Read decompresses on the evaluator's threads (see renderTile);
// 1080p zip EXR, 5 channels, cold: 86 ms vs 108 ms with the pool. writeImage turns it on for its
// own writes, which compress through it.
const bool kExrThreadsOff = [] {
    OIIO::attribute("exr_threads", -1);
    return true;
}();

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
    h->floatData = spec.format.basetype == OIIO::TypeDesc::FLOAT || spec.format.basetype == OIIO::TypeDesc::HALF ||
                   spec.format.basetype == OIIO::TypeDesc::DOUBLE;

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

std::string Read::resolvePath(double frame) const { return resolveFramePath(path_, frame); }

void Read::setPath(std::string path) {
    aboutToChange();
    path_ = std::move(path);
    notifyChanged();
}

void Read::setColorspace(std::string colorspace) {
    if (colorspace == colorspace_) return;
    aboutToChange();
    colorspace_ = std::move(colorspace);
    notifyChanged();
}

std::string Read::resolvedColorspace(double frame) const {
    if (!colorspace_.empty()) return colorspace_;
    return color::Config::current()->autoSpace(header(frame)->floatData);
}

void Read::reload() {
    aboutToChange();
    {
        std::unique_lock lock(mutex_);
        headers_.clear();
    }
    notifyChanged();
}

std::shared_ptr<const Read::Header> Read::header(double frame) const {
    const std::string path = resolvePath(frame);
    const auto now = std::chrono::steady_clock::now();
    const std::uint64_t generation = fileWriteGeneration();
    {
        std::shared_lock lock(mutex_);
        const auto it = headers_.find(path);
        if (it != headers_.end() && it->second.generation == generation && now - it->second.checked < kRecheck) return it->second.header;
    }

    std::error_code ec;
    const auto mtime = fs::last_write_time(path, ec);
    const auto size = ec ? 0 : fs::file_size(path, ec);
    std::shared_ptr<const Header> h;
    {
        std::shared_lock lock(mutex_);
        const auto it = headers_.find(path);
        if (!ec && it != headers_.end() && it->second.header->error.empty() && it->second.header->mtime == mtime && it->second.header->size == size)
            h = it->second.header;  // unchanged
    }
    if (!h) {
        if (ec) {
            auto missing = std::make_shared<Header>();
            missing->path = path;
            missing->error = "file not found: " + path;
            h = std::move(missing);
        } else {
            auto loaded = loadHeader(path);
            loaded->mtime = mtime;
            loaded->size = size;
            h = std::move(loaded);
        }
    }
    std::unique_lock lock(mutex_);
    headers_[path] = Entry{h, now, generation};
    return h;
}

core::Box2i Read::getRegionOfDefinition(const graph::RenderContext& ctx) const {
    return header(ctx.frame)->dataWindow;
}

image::ChannelSet Read::getChannels(const graph::RenderContext& ctx) const {
    return header(ctx.frame)->channels;
}

core::Box2i Read::getFormat(const graph::RenderContext& ctx) const { return header(ctx.frame)->format; }

void Read::hashParams(core::Hasher& h, const graph::RenderContext& ctx) const {
    const auto hdr = header(ctx.frame);
    h.add(std::string_view(hdr->path)).add(hdr->mtime.time_since_epoch().count()).add(hdr->size);
    // The conversion into the working space: the source colorspace and the config.
    h.add(std::string_view(colorspace_.empty() ? color::Config::current()->autoSpace(hdr->floatData) : colorspace_));
    h.add(std::string_view(color::Config::current()->id()));
}

void Read::renderTile(const graph::RenderContext& ctx, std::span<const image::ImageBuffer>,
                      image::ImageBuffer& out) const {
    const auto hdr = header(ctx.frame);
    if (!hdr->error.empty() || out.channelCount() == 0) return;

    // The whole data window (rendersWholeImage), decompressed in parallel bands of scanlines on the
    // evaluator's threads, one ImageInput per band (OpenEXR's own thread pool off for them: it
    // competed with the evaluator's threads). Tile-by-tile reads through OIIO's ImageCache took
    // ~250 ms for a 1080p zip EXR from the evaluator's threads, and cached the pixels a second time.
    const core::Box2i& b = out.bounds();
    const int w = b.width(), h = b.height();
    int chBegin = INT_MAX, chEnd = 0;
    for (int fc : hdr->fileChannels) {
        chBegin = std::min(chBegin, fc);
        chEnd = std::max(chEnd, fc + 1);
    }
    const int nch = chEnd - chBegin;
    const int fileY1 = hdr->fileFlip - b.y2;  // first file scanline
    // Interleaved file rows, top (highest y) first.
    const std::unique_ptr<float[]> buf(new float[std::size_t(w) * std::size_t(h) * std::size_t(nch)]);  // every value is read in
    constexpr int kBandRows = 32;  // a multiple of EXR's zip (16) and piz/dwaa (32) blocks
    const int bands = (h + kBandRows - 1) / kBandRows;
    std::vector<std::string> errors(static_cast<std::size_t>(bands));
    render::detail::parallelFor(bands, [&](int band) {
        ctx.throwIfCancelled();  // a 4K plate is ~70 bands: stop between them
        auto in = OIIO::ImageInput::open(hdr->path);
        std::string& err = errors[static_cast<std::size_t>(band)];
        if (!in) {
            err = OIIO::geterror();
            return;
        }
        in->threads(1);
        const OIIO::ImageSpec& spec = in->spec();
        if (spec.width != w || spec.height != h || b.x1 + hdr->fileX0 != spec.x || fileY1 != spec.y) {
            err = hdr->path + " changed while it was being read";
            return;
        }
        const int r1 = band * kBandRows, r2 = std::min(h, r1 + kBandRows);
        if (!in->read_scanlines(0, 0, fileY1 + r1, fileY1 + r2, 0, chBegin, chEnd, OIIO::TypeDesc::FLOAT,
                                buf.get() + std::size_t(r1) * std::size_t(w) * std::size_t(nch)))
            err = in->geterror();
        in->close();
    });
    for (const std::string& e : errors)
        if (!e.empty()) throw std::runtime_error("tc::io::Read: " + e);

    // Flip and de-interleave, in parallel row bands.
    constexpr int kRows = 32;
    render::detail::parallelFor((h + kRows - 1) / kRows, [&](int band) {
        for (int r = band * kRows; r < std::min(h, (band + 1) * kRows); ++r) {
            const float* src = buf.get() + std::size_t(r) * std::size_t(w) * std::size_t(nch);
            for (int c = 0; c < out.channelCount(); ++c) {
                const std::size_t off = std::size_t(hdr->fileChannels[std::size_t(c)] - chBegin);
                float* dst = out.row(c, b.y2 - 1 - r);
                for (int x = 0; x < w; ++x) dst[x] = src[std::size_t(x) * std::size_t(nch) + off];
            }
        }
    });

    // Into the working space: rgb only (alpha and other layers are never colour), in row bands.
    // EXR (float data, automatic) is already in it: no work.
    const auto config = color::Config::current();
    const std::string space = colorspace_.empty() ? config->autoSpace(hdr->floatData) : colorspace_;
    const int cr = out.channels().indexOf("rgba.red"), cg = out.channels().indexOf("rgba.green"), cb = out.channels().indexOf("rgba.blue");
    if (cr < 0 || cg < 0 || cb < 0 || config->isData(space)) return;  // greyscale or data files stay as they are
    color::Processor toWorking;
    try {
        toWorking = config->processor(space, config->workingSpace());
    } catch (const std::exception& e) {
        throw std::runtime_error("tc::io::Read: " + hdr->path + ": " + e.what());
    }
    if (toWorking.isNoOp()) return;
    render::detail::parallelFor((h + kRows - 1) / kRows, [&](int band) {
        ctx.throwIfCancelled();
        for (int r = band * kRows; r < std::min(h, (band + 1) * kRows); ++r) {
            const int y = b.y2 - 1 - r;
            toWorking.apply(out.row(cr, y), out.row(cg, y), out.row(cb, y), std::size_t(w));
        }
    });
}

}  // namespace tc::io
