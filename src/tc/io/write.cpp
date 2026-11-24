#include "tc/io/write.h"

#include <OpenImageIO/imageio.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <system_error>

#include "tc/io/channel_names.h"
#include "tc/render/evaluator.h"

namespace tc::io {

namespace fs = std::filesystem;

std::string writeImage(const std::string& path, const image::ImageBuffer& image, const WriteOptions& options) {
    const core::Box2i& data = image.bounds();
    if (data.empty()) return "nothing to write to " + path + ": the image is empty";
    const core::Box2i format = options.format.empty() ? core::Box2i{0, 0, std::max(data.x2, 1), std::max(data.y2, 1)} : options.format;

    // Channels to write, in the image's order unless a list is given.
    std::vector<int> planes;
    if (options.channels.empty()) {
        for (int c = 0; c < image.channelCount(); ++c) planes.push_back(c);
    } else {
        for (const std::string& name : options.channels) {
            const int c = image.channels().indexOf(name);
            if (c < 0) return "can't write channel '" + name + "' to " + path + ": the image doesn't have it";
            planes.push_back(c);
        }
    }
    if (planes.empty()) return "nothing to write to " + path + ": the image has no channels";

    // tech-comper (y up, format from (0, 0)) -> file (y down): file y = (format.y2 - 1) - y.
    const int flip = format.y2 - 1;
    OIIO::ImageSpec spec(data.width(), data.height(), static_cast<int>(planes.size()),
                         options.half ? OIIO::TypeDesc::HALF : OIIO::TypeDesc::FLOAT);
    spec.x = data.x1 - format.x1;
    spec.y = flip - (data.y2 - 1);
    spec.full_x = 0;
    spec.full_y = 0;
    spec.full_width = format.width();
    spec.full_height = format.height();
    spec.channelnames.clear();
    for (std::size_t i = 0; i < planes.size(); ++i) {
        const std::string name = fileChannelName(image.channels()[static_cast<std::size_t>(planes[i])]);
        spec.channelnames.push_back(name);
        if (name == "A") spec.alpha_channel = static_cast<int>(i);
        if (name == "Z") spec.z_channel = static_cast<int>(i);
    }
    spec.attribute("compression", options.compression);
    spec.attribute("Software", "tech-comper");

    // Write under a temporary name in the same directory (same extension: OIIO picks the format
    // by it), then rename over the destination.
    const fs::path dest(path);
    const fs::path tmp = dest.parent_path() / ("." + dest.stem().string() + ".tmp" + dest.extension().string());
    // OpenEXR compresses on its own thread pool, which Read keeps off (it decompresses on the
    // evaluator's threads): on for this write. OIIO applies it when a file is opened, so a read
    // opening meanwhile uses the pool too: slower, not wrong.
    struct ExrPool {
        ExrPool() { OIIO::attribute("exr_threads", 0); }
        ~ExrPool() { OIIO::attribute("exr_threads", -1); }
    } pool;
    auto out = OIIO::ImageOutput::create(tmp.string());
    if (!out) return "can't write " + path + ": " + OIIO::geterror();
    if (!out->open(tmp.string(), spec)) return "can't write " + path + ": " + out->geterror();

    // The whole image in one call, interleaved and in file row order: OpenEXR then compresses
    // blocks of lines on several threads (one scanline per call would serialise it).
    const std::size_t w = static_cast<std::size_t>(data.width()), nch = planes.size();
    std::vector<float> pixels(w * static_cast<std::size_t>(data.height()) * nch);
    for (int fy = 0; fy < data.height(); ++fy) {
        const int y = data.y2 - 1 - fy;  // file rows go top to bottom
        float* dst = pixels.data() + static_cast<std::size_t>(fy) * w * nch;
        for (std::size_t i = 0; i < nch; ++i) {
            const float* src = image.row(planes[i], y);
            for (std::size_t x = 0; x < w; ++x) dst[x * nch + i] = src[x];
        }
    }
    const bool ok = out->write_image(OIIO::TypeDesc::FLOAT, pixels.data());
    std::string err = ok ? std::string() : "can't write " + path + ": " + out->geterror();
    if (!out->close() && err.empty()) err = "can't write " + path + ": " + out->geterror();
    std::error_code ec;
    if (err.empty()) {
        fs::rename(tmp, dest, ec);
        if (ec) err = "can't write " + path + ": " + ec.message();
    }
    if (!err.empty()) fs::remove(tmp, ec);
    return err;
}

std::string writeFrame(render::Evaluator& evaluator, const graph::Node& node, double frame, const std::string& pathPattern,
                       const WriteOptions& options) {
    const graph::RenderContext ctx{frame};
    const image::ImageBuffer image = evaluator.readRegion(&node, ctx, node.getRegionOfDefinition(ctx));
    return writeImage(resolveFramePath(pathPattern, frame), image, options);
}

}  // namespace tc::io
