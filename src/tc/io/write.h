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
    // The colorspace to write (of color::Config::current()): rgb is converted from the working
    // space as it is written; alpha and other layers never are. Empty: as it is (working space).
    std::string colorspace;
    // rgb is premultiplied by alpha: converted unpremultiplied (Processor::applyPremultiplied;
    // needs rgba.alpha in the image). Only matters with a colorspace.
    bool premultiplied = false;
    // One EXR part per layer ("rgba", "depth", ...; unlayered channels in part "other") instead
    // of one part with every channel. Each part is the whole image's size. Other formats ignore it.
    bool multipart = false;
};

// Whether EXRs compressed none, rle, zips or zip are written by our own writer (exr_write.h; default
// on; env TC_FAST_EXR=off) or through OpenImageIO (A/B).
void setFastExrWrite(bool on);
bool fastExrWrite();

// Whether a path's file format keeps float pixels (EXR, HDR, TIFF, PFM) by its extension.
bool isFloatFormat(const std::string& path);
// What an automatic Write colorspace is for `path`: empty (no conversion) for float formats,
// else Config::autoSpace(false) (sRGB for 8/16-bit files), empty if that is the working space.
std::string autoWriteColorspace(const std::string& path);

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
    // One EXR part per layer instead of one part (see WriteOptions::multipart).
    bool multipart() const { return multipart_; }
    void setMultipart(bool multipart);
    // OIIO names: none, zip, zips, piz, dwaa, ...
    const std::string& compression() const { return compression_; }
    void setCompression(std::string compression);
    // The colorspace to write in; empty (the default) is automatic: autoWriteColorspace(path).
    const std::string& colorspace() const { return colorspace_; }
    void setColorspace(std::string colorspace);
    // WriteOptions::premultiplied (off by default).
    bool premultiplied() const { return premultiplied_; }
    void setPremultiplied(bool on);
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
    bool multipart_ = false;
    std::string compression_ = "zip";
    std::string colorspace_;
    bool premultiplied_ = false;
    int first_ = 1, last_ = 1;
};

}  // namespace tc::io
