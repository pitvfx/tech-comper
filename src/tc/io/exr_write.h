#pragma once

#include <functional>
#include <string>
#include <vector>

// An EXR writer of our own (2026-12-09) for scanline files with half or float channels, compressed
// NONE, RLE, ZIPS, ZIP, PIZ, PXR24, B44, B44A, DWAA or DWAB, one part or several. writeImage uses it instead of OpenImageIO for those
// (other compressions go through OIIO). Through OIIO the rows were interleaved on one thread, then
// OpenEXR converted and compressed them (zlib, its own thread pool): a 4K 24-channel half zip frame
// took 2.5 s. Here chunks are filled, converted, reordered and deflated (libdeflate) in parallel
// on the evaluator's threads, then written in order.
namespace tc::io::exr {

struct WriteSpec {
    int compression = 3;  // 0 NONE, 1 RLE, 2 ZIPS, 3 ZIP, 4 PIZ, 5 PXR24, 6 B44, 7 B44A, 8 DWAA, 9 DWAB (compressionId)
    float dwaLevel = 45.0f;  // DWAA / DWAB: OpenEXR's dwaCompressionLevel (its default 45)
    // Windows in file coordinates (y down), inclusive.
    int minX = 0, minY = 0, maxX = 0, maxY = 0;  // data window
    int displayMaxX = 0, displayMaxY = 0;          // display window, from (0, 0)
    struct Channel {
        std::string name;  // the file's name ("R", "diffuse.G")
        bool half = false;
    };
    struct Part {
        std::string name;                // the part's name attribute (needed by multipart files)
        std::vector<Channel> channels;   // in the caller's order (the file sorts them by name)
    };
    std::vector<Part> parts;
    bool multipart = false;  // several parts, or one part written as a multipart file
    std::string software;    // the Software attribute; empty: none
};

// Fills one file scanline of a part: rows[i] (width floats) for the part's channel i, in the
// caller's order. Called from several threads at once.
using FillLine = std::function<void(int part, int fileY, float* const* rows)>;

// The compression's id for this writer (OIIO names: none, rle, zips, zip, piz, pxr24, b44, b44a, dwaa, dwab, with
// OIIO's level suffix "dwaa:45"; any case), -1 for others.
int compressionId(const std::string& name);

// The DWA level of "dwaa:N" / "dwab:N" (45 without a suffix), -1 when it isn't a number >= 0.
float dwaLevel(const std::string& name);

// Writes the file at `path` (created or replaced as it is: the caller writes under a temporary
// name). Returns an error message, empty on success.
std::string writeScanlines(const std::string& path, const WriteSpec& spec, const FillLine& fill);

// float -> half as OpenEXR's half(float): round to nearest even, NaN keeps the top of its payload
// (1 if that is 0).
void floatToHalfExr(const float* in, unsigned short* out, std::size_t n);

}  // namespace tc::io::exr
