#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

// A decoder of our own for the common EXR parts (2026-12-09): scanline images with half or float
// channels, compressed NONE, RLE, ZIPS, ZIP, PIZ, PXR24, B44, B44A (not pLinear), DWAA or DWAB. Read uses it instead of
// OpenImageIO for those parts (others: tiled, deep, uint channels, subsampled channels go through
// OIIO).
// OpenEXR's own decoding converts every sample into the frame buffer through generic code: with
// its thread pool off (as Read runs it) a 1080p 5-channel float zip file took 339 ms on one thread,
// of which zlib's inflate was 106. Here a chunk is inflated, its predictor and byte reorder undone,
// and each scanline's channels go straight into the output planes (see Read::renderTile).
namespace tc::io::exr {

// One part this decoder reads.
struct Layout {
    int compression = 0;  // 0 NONE, 1 RLE, 2 ZIPS, 3 ZIP, 4 PIZ, 5 PXR24, 6 B44, 7 B44A, 8 DWAA, 9 DWAB
    int linesPerChunk = 1;
    int minX = 0, minY = 0, maxX = 0, maxY = 0;  // the data window, inclusive (file coordinates)
    bool multipart = false;                      // chunks start with the part number
    int part = 0;
    struct Channel {
        std::string name;
        bool half = true;         // else float
        std::size_t offset = 0;   // bytes into an uncompressed scanline
        bool pLinear = false;     // the header's pLinear flag (DWA: no perceptual curve)
    };
    std::vector<Channel> channels;  // in file order
    std::size_t lineBytes = 0;      // one uncompressed scanline
    std::vector<std::uint64_t> offsets;  // file offset of each chunk, top first

    int width() const { return maxX - minX + 1; }
    int channelIndex(const std::string& name) const;
};

// The layouts of a file's parts (index = part number; null: a part this decoder doesn't read).
// Empty when the file isn't an EXR or its header can't be parsed.
std::vector<std::shared_ptr<const Layout>> readLayouts(const std::string& path);

// Decodes file rows [y1, y2) of a part (absolute file y, on the chunk grid except at the data
// window's end) from an open file, calling line(y, bytes) for each scanline with its uncompressed
// bytes (Layout::lineBytes, the channels one after another as Layout::Channel::offset says).
// `needed` (null: all) flags the channels the caller reads: the others' bytes may be anything
// (PIZ decodes only those). Returns an error message, empty on success. Thread-safe given one FILE
// per thread.
template <class LineFn>
std::string decodeRows(std::FILE* f, const Layout& layout, int y1, int y2, const std::vector<char>* needed, LineFn&& line);

// float values of n half values (bit patterns), exactly as OpenEXR's half -> float.
void halfToFloat(const std::uint16_t* in, float* out, std::size_t n);

namespace detail {
// One chunk's uncompressed bytes (chunk index i), into `out` (resized); error message or empty.
// Zip and rle chunks come as inflated, OpenEXR's predictor and byte halves still in (split set
// true): a LineDecoder gives their scanlines in order. Others are scanlines one after another.
std::string readChunk(std::FILE* f, const Layout& layout, int i, std::vector<unsigned char>& out,
                      const std::vector<char>* needed, bool& split);
// Scanlines of a split chunk of n bytes, first to last: each next() undoes the predictor and the
// byte reorder for one line of 2 m bytes, written into `line` (a buffer that stays in cache; the
// whole chunk isn't written again).
class LineDecoder {
public:
    LineDecoder(const unsigned char* data, std::size_t n);
    void next(std::size_t m, unsigned char* line);

private:
    const unsigned char* t1_;
    const unsigned char* t2_;
    unsigned p1_ = 128, p2_ = 0;
};
}  // namespace detail

template <class LineFn>
std::string decodeRows(std::FILE* f, const Layout& layout, int y1, int y2, const std::vector<char>* needed, LineFn&& line) {
    thread_local std::vector<unsigned char> chunk, one;
    const int first = (y1 - layout.minY) / layout.linesPerChunk, last = (y2 - 1 - layout.minY) / layout.linesPerChunk;
    for (int i = first; i <= last; ++i) {
        bool split = false;
        if (std::string err = detail::readChunk(f, layout, i, chunk, needed, split); !err.empty()) return err;
        const int c1 = layout.minY + i * layout.linesPerChunk;
        const int lines = static_cast<int>(chunk.size() / layout.lineBytes);
        if (split) {  // lines decoded one at a time into a buffer that stays in cache
            one.resize(layout.lineBytes);
            detail::LineDecoder dec(chunk.data(), chunk.size());
            for (int k = 0; k < lines; ++k) {
                const int y = c1 + k;
                if (y >= y2) break;
                dec.next(layout.lineBytes / 2, one.data());  // lines before y1 too: the predictor runs on
                if (y >= y1) line(y, one.data());
            }
            continue;
        }
        for (int k = 0; k < lines; ++k) {
            const int y = c1 + k;
            if (y < y1 || y >= y2) continue;
            line(y, chunk.data() + std::size_t(k) * layout.lineBytes);
        }
    }
    return {};
}

}  // namespace tc::io::exr
