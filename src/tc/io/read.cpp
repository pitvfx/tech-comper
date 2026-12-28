#include "tc/io/read.h"

#include <OpenImageIO/imageio.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

#include "tc/color/color.h"
#include "tc/io/exr_fast.h"
#include "tc/io/channel_names.h"
#include "tc/render/parallel.h"

namespace tc::io {

namespace fs = std::filesystem;

namespace {



// OpenEXR's own thread pool off: Read decompresses on the evaluator's threads (see renderTile);
// 1080p zip EXR, 5 channels, cold: 86 ms vs 108 ms with the pool. writeImage turns it on for its
// own writes, which compress through it. Set on first use, not by a static initializer: that ran
// before OIIO's own statics on macOS (its attribute mutex wasn't constructed yet: "recursive_mutex
// lock failed" before main).
void exrThreadsOff() {
    static const bool once = [] {
        OIIO::attribute("exr_threads", -1);
        return true;
    }();
    (void)once;
}

std::atomic<bool> gFastExr{[] {
    const char* v = std::getenv("TC_FAST_EXR");
    return !(v && std::string(v) == "off");
}()};

std::shared_ptr<Read::Header> loadHeader(const std::string& path) {
    auto h = std::make_shared<Read::Header>();
    h->path = path;
    const std::vector<std::shared_ptr<const exr::Layout>> layouts = exr::readLayouts(path);

    exrThreadsOff();
    auto in = OIIO::ImageInput::open(path);
    if (!in) {
        h->error = OIIO::geterror();
        if (h->error.empty()) h->error = "cannot open " + path;
        return h;
    }
    bool first = true;
    for (int si = 0; in->seek_subimage(si, 0); ++si) {
        const OIIO::ImageSpec spec = in->spec();
        if (spec.deep) {
            ++h->skippedParts;
            continue;
        }
        Read::Header::Part part;
        part.subimage = si;
        part.name = spec.get_string_attribute("oiio:subimagename");
        // File coords (y down) -> Nuke coords (y up, origin at display window bottom-left).
        part.fileX0 = spec.full_x;
        part.fileFlip = spec.full_y + spec.full_height;
        part.dataWindow = {spec.x - spec.full_x, part.fileFlip - (spec.y + spec.height), spec.x + spec.width - spec.full_x,
                           part.fileFlip - spec.y};
        if (first) {
            h->floatData = spec.format.basetype == OIIO::TypeDesc::FLOAT || spec.format.basetype == OIIO::TypeDesc::HALF ||
                           spec.format.basetype == OIIO::TypeDesc::DOUBLE;
            h->format = {0, 0, spec.full_width, spec.full_height};
        }
        for (int c = 0; c < spec.nchannels; ++c) {
            std::string file(spec.channel_name(c));  // OIIO 2.2 has its own string_view
            // A plain channel of a later, named part takes the part's name as its layer.
            if (si > 0 && !part.name.empty() && file.find('.') == std::string::npos) file = part.name + "." + file;
            const std::string name = tcChannelName(file);
            if (h->channels.contains(name)) continue;  // duplicate after renaming: first wins
            h->channels.insert(name);
            part.fileChannels.push_back(c);
            part.channels.push_back(h->channels.indexOf(name));
        }
        if (part.channels.empty()) continue;
        // Our decoder for this part, when it reads it and every channel is found by name.
        if (std::size_t(si) < layouts.size() && layouts[std::size_t(si)]) {
            const exr::Layout& l = *layouts[std::size_t(si)];
            const bool same = l.minX == spec.x && l.minY == spec.y && l.width() == spec.width && l.maxY - l.minY + 1 == spec.height;
            for (int fc : part.fileChannels) part.exrChannels.push_back(l.channelIndex(std::string(spec.channel_name(fc))));
            if (same && std::find(part.exrChannels.begin(), part.exrChannels.end(), -1) == part.exrChannels.end())
                part.exr = layouts[std::size_t(si)];
            else
                part.exrChannels.clear();
        }
        h->dataWindow = h->dataWindow.unite(part.dataWindow);
        first = false;
        h->parts.push_back(std::move(part));
    }
    in->close();
    if (h->parts.empty()) h->error = path + ": no image to read" + (h->skippedParts ? " (deep data isn't supported yet)" : "");
    return h;
}

}  // namespace

void Read::setFastExr(bool on) { gFastExr = on; }
bool Read::fastExr() { return gFastExr; }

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

void Read::setPremultiplied(bool on) {
    if (on == premultiplied_) return;
    aboutToChange();
    premultiplied_ = on;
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

std::string Read::readError(const graph::RenderContext& ctx) const {
    return path_.empty() ? std::string() : header(ctx.frame)->error;
}

void Read::hashParams(core::Hasher& h, const graph::RenderContext& ctx) const {
    const auto hdr = header(ctx.frame);
    h.add(std::string_view(hdr->path)).add(hdr->mtime.time_since_epoch().count()).add(hdr->size);
    // The conversion into the working space: the source colorspace and the config.
    h.add(std::string_view(colorspace_.empty() ? color::Config::current()->autoSpace(hdr->floatData) : colorspace_));
    h.add(std::string_view(color::Config::current()->id()));
    h.add(premultiplied_);
}

image::ChannelSet Read::channelsToRender(const graph::RenderContext& ctx, const image::ChannelSet& missing) const {
    static const char* const kRgb[] = {"rgba.red", "rgba.green", "rgba.blue"};
    image::ChannelSet out = missing;
    if (!(missing.contains(kRgb[0]) || missing.contains(kRgb[1]) || missing.contains(kRgb[2]))) return out;
    const auto hdr = header(ctx.frame);
    if (!hdr->error.empty()) return out;
    const auto config = color::Config::current();
    const std::string space = colorspace_.empty() ? config->autoSpace(hdr->floatData) : colorspace_;
    if (config->isData(space)) return out;
    try {
        if (config->processor(space, config->workingSpace()).isNoOp()) return out;
    } catch (const std::exception&) {
        // an unknown colorspace: the render reports it
    }
    for (const char* c : kRgb)
        if (hdr->channels.contains(c)) out.insert(c);
    if (premultiplied_ && hdr->channels.contains("rgba.alpha")) out.insert("rgba.alpha");  // to unpremultiply with
    return out;
}

void Read::renderTile(const graph::RenderContext& ctx, std::span<const image::ImageBuffer>,
                      image::ImageBuffer& out) const {
    const auto hdr = header(ctx.frame);
    if (!hdr->error.empty() || out.channelCount() == 0) return;

    // out's rows across the data window (rendersTileRows) and channels, decompressed in parallel
    // bands of scanlines on the evaluator's threads, one ImageInput per band (OpenEXR's own thread
    // pool off for them: it competed with the evaluator's threads). Tile-by-tile reads through
    // OIIO's ImageCache took ~250 ms for a 1080p zip EXR from the evaluator's threads, and cached
    // the pixels a second time. Multi-part files: the bands of every part that has a channel of out
    // are work items of the same parallel loop; only the file channels out needs are converted to
    // float (a part's chunks still decompress whole: zip and piz compress all channels together).
    const core::Box2i& b = out.bounds();
    constexpr int kBandRows = 32;  // a multiple of EXR's zip (16) and piz/dwaa (32) blocks
    struct PartRead {
        const Header::Part* part;
        core::Box2i box;  // the part's pixels inside out
        int chBegin = INT_MAX, chEnd = 0, fileY1 = 0;
        std::vector<int> outChannels;  // per part channel: its plane in out (-1: not there)
        bool fast = false;             // our EXR decoder writes into out directly (no buf)
        std::unique_ptr<float[]> buf;  // interleaved file rows, top (highest y) first; every value is read in
        // Rows are read whole (the part's width); box's columns are copied out.
        std::size_t rowFloats() const { return std::size_t(part->dataWindow.width()) * std::size_t(chEnd - chBegin); }
    };
    std::vector<PartRead> reads;
    struct Item {
        int read, r1, r2;  // rows of the read's box, from its top
    };
    std::vector<Item> items;
    for (const Header::Part& part : hdr->parts) {
        PartRead r;
        r.part = &part;
        r.box = part.dataWindow.intersect(b);
        if (r.box.empty()) continue;
        for (std::size_t k = 0; k < part.channels.size(); ++k) {
            const int oc = out.channels().indexOf(hdr->channels[std::size_t(part.channels[k])]);
            r.outChannels.push_back(oc);
            if (oc < 0) continue;
            r.chBegin = std::min(r.chBegin, part.fileChannels[k]);
            r.chEnd = std::max(r.chEnd, part.fileChannels[k] + 1);
        }
        if (r.chBegin >= r.chEnd) continue;  // nothing of this part is asked for
        r.fileY1 = part.fileFlip - r.box.y2;
        r.fast = part.exr && gFastExr;
        if (!r.fast) r.buf.reset(new float[r.rowFloats() * std::size_t(r.box.height())]);
        // Bands on the file's block grid (from the part's top row), so no block is decompressed by
        // two bands; out's first and last bands may be shorter.
        const int top = part.fileFlip - part.dataWindow.y2, h = r.box.height();
        const int band = std::max(kBandRows, part.exr ? part.exr->linesPerChunk : 0);  // DWAB: 256
        for (int r1 = 0; r1 < h;) {
            const int r2 = std::min(h, r1 + band - (r.fileY1 + r1 - top) % band);
            items.push_back({int(reads.size()), r1, r2});
            r1 = r2;
        }
        reads.push_back(std::move(r));
    }
    std::vector<std::string> errors(items.size());
    render::detail::parallelFor(int(items.size()), [&](int item) {
        ctx.throwIfCancelled();  // a 4K plate is ~70 bands: stop between them
        const auto [ri, r1, r2] = items[std::size_t(item)];
        const PartRead& r = reads[std::size_t(ri)];
        std::string& err = errors[std::size_t(item)];
        if (r.fast) {  // straight into out's planes, flipped
            const exr::Layout& l = *r.part->exr;
            std::FILE* f = std::fopen(hdr->path.c_str(), "rb");
            if (!f) {
                err = "cannot open " + hdr->path;
                return;
            }
            const int w = r.box.width();
            const std::size_t col = std::size_t(r.box.x1 + r.part->fileX0 - l.minX);
            std::vector<char> needed(l.channels.size(), 0);
            for (std::size_t k = 0; k < r.outChannels.size(); ++k)
                if (r.outChannels[k] >= 0) needed[std::size_t(r.part->exrChannels[k])] = 1;
            err = exr::decodeRows(f, l, r.fileY1 + r1, r.fileY1 + r2, &needed, [&](int fy, const unsigned char* line) {
                const int y = r.part->fileFlip - 1 - fy;
                for (std::size_t k = 0; k < r.outChannels.size(); ++k) {
                    const int c = r.outChannels[k];
                    if (c < 0) continue;
                    const exr::Layout::Channel& ch = l.channels[std::size_t(r.part->exrChannels[k])];
                    float* dst = out.row(c, y) + (r.box.x1 - b.x1);
                    if (ch.half)
                        exr::halfToFloat(reinterpret_cast<const std::uint16_t*>(line + ch.offset) + col, dst, std::size_t(w));
                    else
                        std::memcpy(dst, line + ch.offset + col * 4, std::size_t(w) * 4);
                }
            });
            std::fclose(f);
            if (!err.empty()) err = hdr->path + ": " + err;
            return;
        }
        exrThreadsOff();
        auto in = OIIO::ImageInput::open(hdr->path);
        if (!in) {
            err = OIIO::geterror();
            return;
        }
        in->threads(1);
        const int si = r.part->subimage;
        if (si != 0 && !in->seek_subimage(si, 0)) {
            err = hdr->path + " changed while it was being read";
            return;
        }
        const OIIO::ImageSpec& spec = in->spec();
        const int fileX = r.part->dataWindow.x1 + r.part->fileX0, fileY = r.part->fileFlip - r.part->dataWindow.y2;
        if (spec.width != r.part->dataWindow.width() || spec.height != r.part->dataWindow.height() || spec.x != fileX || spec.y != fileY) {
            err = hdr->path + " changed while it was being read";
            return;
        }
        if (!in->read_scanlines(si, 0, r.fileY1 + r1, r.fileY1 + r2, 0, r.chBegin, r.chEnd, OIIO::TypeDesc::FLOAT,
                                r.buf.get() + std::size_t(r1) * r.rowFloats()))
            err = in->geterror();
        in->close();
    });
    for (const std::string& e : errors)
        if (!e.empty()) throw std::runtime_error("tc::io::Read: " + e);

    // Flip and de-interleave, in parallel row bands of every part.
    constexpr int kRows = 32;
    std::vector<std::pair<int, int>> rowItems;
    for (std::size_t ri = 0; ri < reads.size(); ++ri)
        for (int k = 0; k < (reads[ri].box.height() + kRows - 1) / kRows; ++k) rowItems.emplace_back(int(ri), k);
    render::detail::parallelFor(int(rowItems.size()), [&](int item) {
        const auto [ri, band] = rowItems[std::size_t(item)];
        const PartRead& pr = reads[std::size_t(ri)];
        if (pr.fast) return;
        const int w = pr.box.width(), h = pr.box.height(), nch = pr.chEnd - pr.chBegin;
        for (int r = band * kRows; r < std::min(h, (band + 1) * kRows); ++r) {
            const float* src = pr.buf.get() + std::size_t(r) * pr.rowFloats() + std::size_t(pr.box.x1 - pr.part->dataWindow.x1) * std::size_t(nch);
            for (std::size_t k = 0; k < pr.part->channels.size(); ++k) {
                const int c = pr.outChannels[k];
                if (c < 0) continue;
                const std::size_t off = std::size_t(pr.part->fileChannels[k] - pr.chBegin);
                float* dst = out.row(c, pr.box.y2 - 1 - r) + (pr.box.x1 - b.x1);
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
    const int w = b.width(), h = b.height();
    const int ca = premultiplied_ ? out.channels().indexOf("rgba.alpha") : -1;
    render::detail::parallelFor((h + kRows - 1) / kRows, [&](int band) {
        ctx.throwIfCancelled();
        for (int r = band * kRows; r < std::min(h, (band + 1) * kRows); ++r) {
            const int y = b.y2 - 1 - r;
            if (ca >= 0) toWorking.applyPremultiplied(out.row(cr, y), out.row(cg, y), out.row(cb, y), out.row(ca, y), std::size_t(w));
            else toWorking.apply(out.row(cr, y), out.row(cg, y), out.row(cb, y), std::size_t(w));
        }
    });
}

}  // namespace tc::io
