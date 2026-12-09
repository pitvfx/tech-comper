#include "tc/io/write.h"

#include <OpenImageIO/imageio.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>

#include "tc/color/color.h"
#include "tc/io/channel_names.h"
#include "tc/io/exr_write.h"
#include "tc/render/evaluator.h"

namespace tc::io {

namespace fs = std::filesystem;

namespace {
std::atomic<bool> gFastExrWrite{[] {
    const char* v = std::getenv("TC_FAST_EXR");
    return !(v && std::string(v) == "off");
}()};
}  // namespace

void setFastExrWrite(bool on) { gFastExrWrite = on; }
bool fastExrWrite() { return gFastExrWrite; }

bool isFloatFormat(const std::string& path) {
    std::string ext = fs::path(path).extension().string();
    for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    for (const char* f : {".exr", ".sxr", ".mxr", ".hdr", ".rgbe", ".tif", ".tiff", ".pfm"})
        if (ext == f) return true;
    return false;
}

std::string autoWriteColorspace(const std::string& path) {
    if (isFloatFormat(path)) return {};
    const auto config = color::Config::current();
    const std::string s = config->autoSpace(false);
    return s == config->workingSpace() ? std::string() : s;
}

namespace {

// The layer of a channel name ("motion" for "motion.u"; "" for a name without one).
std::string layerOf(const std::string& name) {
    const std::size_t dot = name.find('.');
    return dot == std::string::npos ? std::string() : name.substr(0, dot);
}

}  // namespace

namespace {

// Pixels to write: bounds, channels, and a copy of one row of a channel (bounds' width floats).
// Called from several threads at once.
struct Source {
    core::Box2i bounds;
    const image::ChannelSet* channels = nullptr;
    std::function<void(int c, int y, float* dst)> row;
};

std::string writeSource(const std::string& path, const Source& src, const WriteOptions& options) {
    const core::Box2i& data = src.bounds;
    const image::ChannelSet& names = *src.channels;
    if (data.empty()) return "nothing to write to " + path + ": the image is empty";
    const core::Box2i format = options.format.empty() ? core::Box2i{0, 0, std::max(data.x2, 1), std::max(data.y2, 1)} : options.format;

    // Channels to write, in the image's order unless a list is given.
    std::vector<int> planes;
    if (options.channels.empty()) {
        for (int c = 0; c < int(names.size()); ++c) planes.push_back(c);
    } else {
        for (const std::string& name : options.channels) {
            const int c = names.indexOf(name);
            if (c < 0) return "can't write channel '" + name + "' to " + path + ": the image doesn't have it";
            planes.push_back(c);
        }
    }
    if (planes.empty()) return "nothing to write to " + path + ": the image has no channels";

    // Parts: one, or (multipart) one per layer in the order the layers first appear.
    struct Part {
        std::string name;
        std::vector<int> planes;
    };
    std::vector<Part> parts;
    if (!options.multipart) {
        parts.push_back({std::string(), planes});
    } else {
        for (int c : planes) {
            const std::string layer = layerOf(names[static_cast<std::size_t>(c)]);
            auto it = std::find_if(parts.begin(), parts.end(), [&](const Part& p) { return p.name == layer; });
            if (it == parts.end()) parts.push_back({layer, {}}), it = parts.end() - 1;
            it->planes.push_back(c);
        }
    }

    // Out of the working space (rgb, as the rows are interleaved below). The processor is one for
    // every part; the rgb positions are each part's own.
    color::Processor fromWorking;
    if (!options.colorspace.empty()) {
        const auto config = color::Config::current();
        if (!config->isData(options.colorspace)) {
            try {
                fromWorking = config->processor(config->workingSpace(), options.colorspace);
            } catch (const std::exception& e) {
                return "can't write " + path + ": " + e.what();
            }
        }
    }

    // tech-comper (y up, format from (0, 0)) -> file (y down): file y = (format.y2 - 1) - y.
    const int flip = format.y2 - 1;
    std::vector<OIIO::ImageSpec> specs;
    std::vector<int> rgbOf;  // per part: positions of r, g, b in its planes (-1: not rgb, as it is)
    for (const Part& part : parts) {
        OIIO::ImageSpec spec(data.width(), data.height(), static_cast<int>(part.planes.size()),
                             options.half ? OIIO::TypeDesc::HALF : OIIO::TypeDesc::FLOAT);
        spec.x = data.x1 - format.x1;
        spec.y = flip - (data.y2 - 1);
        spec.full_x = 0;
        spec.full_y = 0;
        spec.full_width = format.width();
        spec.full_height = format.height();
        spec.channelnames.clear();
        for (std::size_t i = 0; i < part.planes.size(); ++i) {
            const std::string name = fileChannelName(names[static_cast<std::size_t>(part.planes[i])]);
            spec.channelnames.push_back(name);
            if (name == "A") spec.alpha_channel = static_cast<int>(i);
            if (name == "Z") spec.z_channel = static_cast<int>(i);
        }
        spec.attribute("compression", options.compression);
        spec.attribute("Software", "tech-comper");
        if (options.multipart) spec.attribute("name", part.name.empty() ? std::string("other") : part.name);
        specs.push_back(spec);
        int rgb[3] = {-1, -1, -1};
        const char* rgbNames[3] = {"rgba.red", "rgba.green", "rgba.blue"};
        if (!fromWorking.isNoOp())
            for (std::size_t i = 0; i < part.planes.size(); ++i)
                for (int k = 0; k < 3; ++k)
                    if (names[static_cast<std::size_t>(part.planes[i])] == rgbNames[k]) rgb[k] = int(i);
        const bool isRgb = rgb[0] >= 0 && rgb[1] >= 0 && rgb[2] >= 0;
        rgbOf.insert(rgbOf.end(), {isRgb ? rgb[0] : -1, isRgb ? rgb[1] : -1, isRgb ? rgb[2] : -1});
    }

    // Write under a temporary name in the same directory (same extension: OIIO picks the format
    // by it), then rename over the destination.
    const fs::path dest(path);
    const fs::path tmp = dest.parent_path() / ("." + dest.stem().string() + ".tmp" + dest.extension().string());
    const int alpha = options.premultiplied ? names.indexOf("rgba.alpha") : -1;
    const std::size_t w = static_cast<std::size_t>(data.width());

    std::string ext = dest.extension().string();
    for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    const int fastCompression = exr::compressionId(options.compression);
    if (gFastExrWrite && ext == ".exr" && fastCompression >= 0) {
        // Our writer: each scanline filled (flipped, converted) on the thread compressing it.
        exr::WriteSpec ws;
        ws.compression = fastCompression;
        ws.dwaLevel = exr::dwaLevel(options.compression);
        ws.minX = data.x1 - format.x1;
        ws.minY = flip - (data.y2 - 1);
        ws.maxX = ws.minX + data.width() - 1;
        ws.maxY = ws.minY + data.height() - 1;
        ws.displayMaxX = format.width() - 1;
        ws.displayMaxY = format.height() - 1;
        ws.multipart = options.multipart && parts.size() > 1;
        ws.software = "tech-comper";
        for (std::size_t p = 0; p < parts.size(); ++p) {
            exr::WriteSpec::Part wp;
            wp.name = specs[p].get_string_attribute("name");
            for (const std::string& n : specs[p].channelnames) wp.channels.push_back({n, options.half});
            ws.parts.push_back(std::move(wp));
        }
        // OIIO writes a single-channel DWA file as zip (a lone matte stays lossless): so do we.
        // (Its multipart files are always zip; ours keep DWA, whose non-colour channels are lossless.)
        if ((ws.compression == 8 || ws.compression == 9) && ws.parts.size() == 1 && ws.parts[0].channels.size() == 1)
            ws.compression = 3;
        const std::string err = exr::writeScanlines(tmp.string(), ws, [&](int p, int fileY, float* const* rows) {
            const int y = flip - fileY;
            const std::vector<int>& pp = parts[std::size_t(p)].planes;
            for (std::size_t i = 0; i < pp.size(); ++i) src.row(pp[i], y, rows[i]);
            const int* rgb = &rgbOf[3 * std::size_t(p)];
            if (!fromWorking.isNoOp() && rgb[0] >= 0) {
                float* r = rows[std::size_t(rgb[0])];
                float* g = rows[std::size_t(rgb[1])];
                float* b = rows[std::size_t(rgb[2])];
                if (alpha >= 0) {
                    thread_local std::vector<float> a;
                    a.resize(w);
                    src.row(alpha, y, a.data());
                    fromWorking.applyPremultiplied(r, g, b, a.data(), w);
                } else {
                    fromWorking.apply(r, g, b, w);
                }
            }
        });
        std::error_code ec;
        if (!err.empty()) {
            fs::remove(tmp, ec);
            return "can't write " + path + ": " + err;
        }
        fs::rename(tmp, dest, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return "can't write " + path + ": " + ec.message();
        }
        bumpFileWriteGeneration();
        return {};
    }
    // OpenEXR compresses on its own thread pool, which Read keeps off (it decompresses on the
    // evaluator's threads): on for this write. OIIO applies it when a file is opened, so a read
    // opening meanwhile uses the pool too: slower, not wrong.
    struct ExrPool {
        ExrPool() { OIIO::attribute("exr_threads", 0); }
        ~ExrPool() { OIIO::attribute("exr_threads", -1); }
    } pool;
    auto out = OIIO::ImageOutput::create(tmp.string());
    if (!out) return "can't write " + path + ": " + OIIO::geterror();
    // Several parts: the format must know them all at the first open (EXR); the others are then
    // appended one by one below.
    const bool opened = options.multipart && specs.size() > 1 ? out->open(tmp.string(), int(specs.size()), specs.data())
                                                              : out->open(tmp.string(), specs[0]);
    if (!opened) return "can't write " + path + ": " + out->geterror();

    // Each part in one call, interleaved and in file row order: OpenEXR then compresses blocks of
    // lines on several threads (one scanline per call would serialise it).
    std::vector<float> converted(fromWorking.isNoOp() ? 0 : 3 * w);  // one row of r, g, b
    std::vector<float> rowBuf(w), alphaRow(alpha >= 0 ? w : 0);
    std::string err;
    for (std::size_t p = 0; p < parts.size() && err.empty(); ++p) {
        const std::vector<int>& pp = parts[p].planes;
        const std::size_t nch = pp.size();
        const int* rgb = &rgbOf[3 * p];
        if (p > 0 && !out->open(tmp.string(), specs[p], OIIO::ImageOutput::AppendSubimage)) {  // the next part
            err = "can't write " + path + ": " + out->geterror();
            break;
        }
        std::vector<float> pixels(w * static_cast<std::size_t>(data.height()) * nch);
        for (int fy = 0; fy < data.height(); ++fy) {
            const int y = data.y2 - 1 - fy;  // file rows go top to bottom
            float* dst = pixels.data() + static_cast<std::size_t>(fy) * w * nch;
            const bool convert = !converted.empty() && rgb[0] >= 0;
            if (convert) {
                for (int k = 0; k < 3; ++k) src.row(pp[std::size_t(rgb[k])], y, converted.data() + std::size_t(k) * w);
                if (alpha >= 0) src.row(alpha, y, alphaRow.data());
                if (alpha >= 0) fromWorking.applyPremultiplied(converted.data(), converted.data() + w, converted.data() + 2 * w, alphaRow.data(), w);
                else fromWorking.apply(converted.data(), converted.data() + w, converted.data() + 2 * w, w);
            }
            for (std::size_t i = 0; i < nch; ++i) {
                const float* from = nullptr;
                for (int k = 0; k < 3; ++k)
                    if (convert && int(i) == rgb[k]) from = converted.data() + std::size_t(k) * w;
                if (!from) {
                    src.row(pp[i], y, rowBuf.data());
                    from = rowBuf.data();
                }
                for (std::size_t x = 0; x < w; ++x) dst[x * nch + i] = from[x];
            }
        }
        if (!out->write_image(OIIO::TypeDesc::FLOAT, pixels.data())) err = "can't write " + path + ": " + out->geterror();
    }
    if (err.empty() && !out->close()) err = "can't write " + path + ": " + out->geterror();
    std::error_code ec;
    if (err.empty()) {
        fs::rename(tmp, dest, ec);
        if (ec) err = "can't write " + path + ": " + ec.message();
        else bumpFileWriteGeneration();  // Reads of it in this process look again
    }
    if (!err.empty()) fs::remove(tmp, ec);
    return err;
}

}  // namespace

std::string writeImage(const std::string& path, const image::ImageBuffer& image, const WriteOptions& options) {
    const std::size_t w = static_cast<std::size_t>(image.bounds().width());
    return writeSource(path, {image.bounds(), &image.channels(), [&](int c, int y, float* dst) { std::copy_n(image.row(c, y), w, dst); }},
                       options);
}

std::string writeFrame(render::Evaluator& evaluator, const graph::Node& node, double frame, const std::string& pathPattern,
                       const WriteOptions& options, const std::atomic<bool>* cancel) {
    const graph::RenderContext ctx{frame, cancel};
    const core::Box2i rod = node.getRegionOfDefinition(ctx);
    // Only the channels written (all of them without a list): nothing else upstream renders.
    image::ChannelSet want;
    for (const std::string& c : options.channels) want.insert(c);
    if (options.premultiplied) want.insert("rgba.alpha");  // un-premultiplies rgb, even when not written
    // The cached tiles, pinned and read in place: each scanline is copied from them by the thread
    // writing it (a copy of the whole image first cost more than the write at 4K).
    if (rod.empty()) return writeImage(resolveFramePath(pathPattern, frame), image::ImageBuffer(rod, {}), options);
    const image::TileView view = options.channels.empty() ? evaluator.view(&node, ctx, rod) : evaluator.view(&node, ctx, rod, want);
    const core::Box2i b = view.bounds();
    return writeSource(resolveFramePath(pathPattern, frame),
                       {b, &view.channels(),
                        [&](int c, int y, float* dst) {
                            for (int x = b.x1; x < b.x2;) {
                                const int end = std::min(b.x2, ((x >> image::kTileShift) + 1) << image::kTileShift);
                                const image::TileView::Pixel px = view.pixel(x, y);
                                std::memcpy(dst + (x - b.x1), px.planes[c] + px.offset, std::size_t(end - x) * sizeof(float));
                                x = end;
                            }
                        }},
                       options);
}

void Write::setPath(std::string path) {
    aboutToChange();
    path_ = std::move(path);
    notifyChanged();
}

void Write::setMultipart(bool multipart) {
    aboutToChange();
    multipart_ = multipart;
    notifyChanged();
}

void Write::setChannels(std::vector<std::string> channels) {
    aboutToChange();
    channels_ = std::move(channels);
    notifyChanged();
}

void Write::setHalf(bool half) {
    aboutToChange();
    half_ = half;
    notifyChanged();
}

void Write::setCompression(std::string compression) {
    aboutToChange();
    compression_ = std::move(compression);
    notifyChanged();
}

void Write::setColorspace(std::string colorspace) {
    aboutToChange();
    colorspace_ = std::move(colorspace);
    notifyChanged();
}

void Write::setPremultiplied(bool on) {
    aboutToChange();
    premultiplied_ = on;
    notifyChanged();
}

void Write::setFrameRange(int first, int last) {
    aboutToChange();
    if (last < first) throw std::invalid_argument("Write: the last frame (" + std::to_string(last) + ") is before the first (" + std::to_string(first) + ")");
    first_ = first;
    last_ = last;
    notifyChanged();
}

WriteOptions Write::options(double frame) const {
    WriteOptions o;
    o.format = input(0) ? input(0)->getFormat(graph::RenderContext{frame}) : core::Box2i{};
    o.channels = channels_;
    o.half = half_;
    o.multipart = multipart_;
    o.compression = compression_;
    o.colorspace = colorspace_.empty() ? autoWriteColorspace(resolveFramePath(path_, frame)) : colorspace_;
    o.premultiplied = premultiplied_;
    return o;
}

std::string Write::render(render::Evaluator& evaluator, double frame, const std::atomic<bool>* cancel) const {
    const std::string who = name().empty() ? std::string("Write") : name();
    if (path_.empty()) return who + ": no file path";
    if (!input(0)) return who + ": nothing connected to its input";
    if (getRegionOfDefinition(graph::RenderContext{frame}).empty()) return who + ": its input has no image at frame " + std::to_string(frame);
    return writeFrame(evaluator, *input(0), frame, path_, options(frame), cancel);
}

core::Box2i Write::getRegionOfDefinition(const graph::RenderContext& ctx) const {
    return input(0) ? input(0)->getRegionOfDefinition(ctx) : core::Box2i{};
}

void Write::renderTile(const graph::RenderContext&, std::span<const image::ImageBuffer> inputs, image::ImageBuffer& out) const {
    if (inputs.empty() || inputs[0].channelCount() == 0) return;
    for (int c = 0; c < out.channelCount(); ++c) {
        const int src = inputs[0].channels().indexOf(out.channels()[static_cast<std::size_t>(c)]);
        if (src < 0) continue;
        for (int y = out.bounds().y1; y < out.bounds().y2; ++y)
            std::copy_n(inputs[0].row(src, y) + (out.bounds().x1 - inputs[0].bounds().x1), out.bounds().width(),
                        out.row(c, y));
    }
}

}  // namespace tc::io
