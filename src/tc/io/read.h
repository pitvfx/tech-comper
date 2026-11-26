#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <chrono>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "tc/graph/node.h"

namespace tc::io {

// Reads an image file through OpenImageIO (subimage 0, mip 0).
//
// Coordinates follow Nuke: origin at the bottom-left of the format (display window), y up.
// File rows are flipped on load. The RoD is the file's data window in those coordinates.
//
// The path may contain a frame pattern: "plate.####.exr" or "plate.%04d.exr".
// A missing or unreadable file gives an empty RoD and no channels (header()->error says why).
// Changing the file on disk (mtime/size) changes the cache key and re-reads it. The file is
// checked again at most every kRecheck (a header is asked for per strip of every render: ~3000
// stat calls per 1080p frame cost ~13 ms), at once after this process writes any file
// (writeImage), and on reload().
class Read final : public graph::Node {
public:
    struct Header {
        std::string path;   // resolved for the frame
        std::string error;  // empty when the file was read
        core::Box2i format;      // display window, always starts at (0, 0)
        core::Box2i dataWindow;  // pixels present in the file
        image::ChannelSet channels;
        std::vector<int> fileChannels;  // file channel index for each entry of `channels`
        std::filesystem::file_time_type mtime{};
        std::uintmax_t size = 0;
        int fileX0 = 0;    // file x = x + fileX0
        int fileFlip = 0;  // file y = fileFlip - 1 - y
        bool floatData = true;  // float/half pixels (EXR): what an automatic colorspace depends on
    };

    static constexpr std::chrono::milliseconds kRecheck{500};

    explicit Read(std::string path) : Node(0), path_(std::move(path)) {}

    const std::string& path() const { return path_; }
    // A new file or pattern; notifies the graph.
    void setPath(std::string path);
    std::string resolvePath(double frame) const;
    std::shared_ptr<const Header> header(double frame) const;
    // The colorspace the file is in (an OCIO colorspace or role of color::Config::current()). Empty
    // (the default) is automatic: Config::autoSpace(the file's data is float). The rgb channels
    // are converted to the config's working space as they are read; alpha and other layers never
    // are, and nothing is for a data colorspace. Notifies the graph.
    const std::string& colorspace() const { return colorspace_; }
    void setColorspace(std::string colorspace);
    // The colorspace used at `frame` (the automatic one resolved).
    std::string resolvedColorspace(double frame) const;
    // Forget what is known about the files: the next request checks them on disk. Notifies the
    // graph (pixels may change).
    void reload();

    std::string_view typeName() const override { return "Read"; }
    // A frame is read in one go (see renderTile): the evaluator then cuts it into tiles.
    bool rendersWholeImage() const override { return true; }
    core::Box2i getRegionOfDefinition(const graph::RenderContext& ctx) const override;
    image::ChannelSet getChannels(const graph::RenderContext& ctx) const override;
    // The file's display window (empty when it can't be read).
    core::Box2i getFormat(const graph::RenderContext& ctx) const override;
    void hashParams(core::Hasher& h, const graph::RenderContext& ctx) const override;
    void renderTile(const graph::RenderContext& ctx, std::span<const image::ImageBuffer>,
                    image::ImageBuffer& out) const override;

private:
    std::string path_;
    std::string colorspace_;
    struct Entry {
        std::shared_ptr<const Header> header;
        std::chrono::steady_clock::time_point checked;
        std::uint64_t generation = 0;  // fileWriteGeneration() when checked
    };
    mutable std::shared_mutex mutex_;
    mutable std::unordered_map<std::string, Entry> headers_;
};

}  // namespace tc::io
