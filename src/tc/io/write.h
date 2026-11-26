#pragma once

#include <string>
#include <vector>

#include "tc/core/box.h"
#include "tc/graph/node.h"
#include "tc/image/image_buffer.h"

namespace tc::render {
class Evaluator;
}

namespace tc::io {

struct WriteOptions {
    // The display window (EXR full window): the image's frame, from (0, 0) in tech-comper
    // coordinates. Empty: (0, 0, x2, y2) of the written pixels' bounds.
    core::Box2i format;
    // Channels to write, by tech-comper name; empty = all of the image's.
    std::vector<std::string> channels;
    bool half = false;                 // 16-bit float (EXR half) instead of 32-bit
    std::string compression = "zip";  // EXR compression (OIIO names: none, zip, zips, piz, dwaa, ...)
};

// Writes `image` to `path` through OpenImageIO; the file type follows the extension (EXR for
// multi-channel float data; 8/16-bit formats are converted by OIIO, without colour management).
// Coordinates go back to the file's y-down convention (the inverse of Read): the data window is
// image.bounds() and the display window options.format. Channel names are written Nuke style
// (fileChannelName). The file is written next to its destination under a temporary name and then
// renamed, so a reader never sees half a file. Returns an error message, empty on success.
std::string writeImage(const std::string& path, const image::ImageBuffer& image, const WriteOptions& options = {});

// Renders `node` at `frame` (its whole RoD, through the cache) and writes it to `pathPattern`
// with the frame resolved ("out.####.exr"). Returns an error message, empty on success. With
// `cancel` set during the render, throws graph::RenderCancelled and writes nothing.
std::string writeFrame(render::Evaluator& evaluator, const graph::Node& node, double frame, const std::string& pathPattern,
                       const WriteOptions& options = {}, const std::atomic<bool>* cancel = nullptr);

// The Write node: where and how its input goes to files, as settings in the graph (saved with
// the scene). It passes its input through unchanged (isIdentity), so viewing it shows the input
// and it never renders pixels itself. render() writes one frame: the input's RoD as the data
// window and its format (getFormat) as the display window, so a Read of the file gives back the
// same pixels at the same coordinates.
class Write final : public graph::Node {
public:
    Write() : Node(1) {}

    // "out.####.exr" ("%04d" works too). Empty: nothing to write.
    const std::string& path() const { return path_; }
    void setPath(std::string path);
    // Channels by tech-comper name, empty = all of the input's.
    const std::vector<std::string>& channels() const { return channels_; }
    void setChannels(std::vector<std::string> channels);
    bool half() const { return half_; }
    void setHalf(bool half);
    // OIIO names: none, zip, zips, piz, dwaa, ...
    const std::string& compression() const { return compression_; }
    void setCompression(std::string compression);
    // The frames a render writes (inclusive); setFrameRange throws std::invalid_argument if last < first.
    int firstFrame() const { return first_; }
    int lastFrame() const { return last_; }
    void setFrameRange(int first, int last);

    // The options render() writes with at `frame` (format from the input).
    WriteOptions options(double frame) const;
    // Renders the input at `frame` and writes it to the resolved path. Returns an error message,
    // empty on success (no input, no path, no image, or the write failed). `cancel`: as writeFrame.
    std::string render(render::Evaluator& evaluator, double frame, const std::atomic<bool>* cancel = nullptr) const;

    std::string_view typeName() const override { return "Write"; }
    std::string inputLabel(int) const override { return "in"; }
    core::Box2i getRegionOfDefinition(const graph::RenderContext& ctx) const override;
    std::optional<int> isIdentity(const graph::RenderContext&) const override { return 0; }
    void hashParams(core::Hasher&, const graph::RenderContext&) const override {}
    // Never called (the evaluator skips identity nodes); copies the input if it is.
    void renderTile(const graph::RenderContext& ctx, std::span<const image::ImageBuffer> inputs,
                    image::ImageBuffer& out) const override;

private:
    std::string path_;
    std::vector<std::string> channels_;
    bool half_ = false;
    std::string compression_ = "zip";
    int first_ = 1, last_ = 1;
};

}  // namespace tc::io
