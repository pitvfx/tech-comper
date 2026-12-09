#include "tc/io/exr_fast.h"

#include <libdeflate.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <limits>

namespace tc::io::exr {

static_assert(std::endian::native == std::endian::little, "EXR data is little-endian; this decoder copies it as it is");

namespace {

constexpr int kMagic = 20000630;
constexpr int kTiledFlag = 0x200, kNonImageFlag = 0x800, kMultipartFlag = 0x1000;

int linesFor(int compression) {
    switch (compression) {
    case 0: case 1: case 2: return 1;      // NONE, RLE, ZIPS
    case 3: case 5: return 16;             // ZIP, PXR24
    case 4: case 6: case 7: case 8: return 32;  // PIZ, B44, B44A, DWAA
    case 9: return 256;                    // DWAB
    default: return 0;
    }
}

// A header's attributes, as far as this decoder needs them.
struct PartHeader {
    bool hasChannels = false, hasWindow = false, ok = true;
    std::vector<std::pair<std::string, int>> channels;  // name, pixel type (0 uint, 1 half, 2 float)
    bool subsampled = false;
    int compression = -1;
    int minX = 0, minY = 0, maxX = -1, maxY = -1;
    std::string type;  // multi-part: "scanlineimage", "tiledimage", "deepscanline", "deeptile"
    long long chunkCount = -1;
};

struct Reader {
    std::FILE* f;
    bool fail = false;
    bool bytes(void* p, std::size_t n) {
        if (fail || std::fread(p, 1, n, f) != n) fail = true;
        return !fail;
    }
    std::int32_t i32() {
        std::int32_t v = 0;
        bytes(&v, 4);
        return v;
    }
    // A null-terminated string of at most 255 characters.
    std::string str() {
        std::string s;
        for (int c; !fail;) {
            c = std::fgetc(f);
            if (c == EOF) fail = true;
            else if (c == 0) break;
            else if (s.size() > 255) fail = true;
            else s.push_back(char(c));
        }
        return s;
    }
};

std::int32_t le32(const unsigned char* p) {
    std::int32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

// Reads one header's attributes up to its terminating null byte. Returns false at the empty
// header that ends a multi-part file's list (`end`), or on errors (r.fail).
bool readHeader(Reader& r, PartHeader& h, bool& end) {
    end = false;
    for (int n = 0;; ++n) {
        const std::string name = r.str();
        if (r.fail) return false;
        if (name.empty()) {
            end = n == 0;
            return !end;
        }
        const std::string type = r.str();
        const std::int32_t size = r.i32();
        if (r.fail || size < 0 || size > (64 << 20)) return r.fail = true, false;
        std::vector<unsigned char> v(static_cast<std::size_t>(size));
        if (!r.bytes(v.data(), v.size())) return false;
        if (name == "channels" && type == "chlist") {
            h.hasChannels = true;
            std::size_t at = 0;
            while (at < v.size() && v[at] != 0) {
                const auto* z = static_cast<const unsigned char*>(std::memchr(v.data() + at, 0, v.size() - at));
                if (!z) return r.fail = true, false;
                std::string cn(reinterpret_cast<const char*>(v.data() + at), reinterpret_cast<const char*>(z));
                at = std::size_t(z - v.data()) + 1;
                if (v.size() - at < 16) return r.fail = true, false;
                const int pt = le32(&v[at]), xs = le32(&v[at + 8]), ys = le32(&v[at + 12]);
                at += 16;
                if (xs != 1 || ys != 1) h.subsampled = true;
                h.channels.emplace_back(std::move(cn), pt);
            }
        } else if (name == "compression" && type == "compression" && size == 1) {
            h.compression = v[0];
        } else if (name == "dataWindow" && type == "box2i" && size == 16) {
            h.hasWindow = true;
            h.minX = le32(&v[0]), h.minY = le32(&v[4]), h.maxX = le32(&v[8]), h.maxY = le32(&v[12]);
        } else if (name == "type" && type == "string") {
            h.type.assign(v.begin(), v.end());
        } else if (name == "chunkCount" && type == "int" && size == 4) {
            h.chunkCount = le32(v.data());
        }
    }
}

// Inverse of OpenEXR's zip / rle preparation: the predictor (bytes as differences from the one
// before, + 128), then the two halves interleaved again.
void unpredictReorder(unsigned char* tmp, std::size_t n, unsigned char* out) {
    for (std::size_t i = 1; i < n; ++i) tmp[i] = static_cast<unsigned char>(int(tmp[i - 1]) + int(tmp[i]) - 128);
    const unsigned char* t1 = tmp;
    const unsigned char* t2 = tmp + (n + 1) / 2;
    std::size_t i = 0;
    for (; i + 1 < n; i += 2) {
        out[i] = *t1++;
        out[i + 1] = *t2++;
    }
    if (i < n) out[i] = *t1;
}

// OpenEXR's RLE: a negative count -n is n literal bytes, a count n >= 0 is n + 1 copies of the next.
// TC_INFLATE=zlib inflates through zlib (A/B).
bool useLibdeflate() {
    static const bool on = [] {
        const char* v = std::getenv("TC_INFLATE");
        return !(v && std::string(v) == "zlib");
    }();
    return on;
}

bool rleDecode(const unsigned char* in, std::size_t inLen, unsigned char* out, std::size_t outLen) {
    std::size_t o = 0;
    for (std::size_t i = 0; i < inLen;) {
        const int c = static_cast<signed char>(in[i++]);
        if (c < 0) {
            const std::size_t n = std::size_t(-c);
            if (i + n > inLen || o + n > outLen) return false;
            std::memcpy(out + o, in + i, n);
            i += n, o += n;
        } else {
            const std::size_t n = std::size_t(c) + 1;
            if (i >= inLen || o + n > outLen) return false;
            std::memset(out + o, in[i++], n);
            o += n;
        }
    }
    return o == outLen;
}

std::array<float, 65536> makeHalfTable() {
    std::array<float, 65536> t{};
    for (std::uint32_t h = 0; h < 65536; ++h) {
        const std::uint32_t sign = (h & 0x8000u) << 16, exp = (h >> 10) & 0x1f, mant = h & 0x3ff;
        std::uint32_t bits;
        if (exp == 0) {
            if (mant == 0) {
                bits = sign;
            } else {  // denormal: normalise
                int e = -1;
                std::uint32_t m = mant;
                do {
                    ++e;
                    m <<= 1;
                } while ((m & 0x400u) == 0);
                bits = sign | ((127 - 15 - std::uint32_t(e)) << 23) | ((m & 0x3ffu) << 13);
            }
        } else if (exp == 31) {
            bits = sign | 0x7f800000u | (mant << 13);  // inf, NaN with its payload
        } else {
            bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
        }
        std::memcpy(&t[h], &bits, 4);
    }
    return t;
}

}  // namespace

int Layout::channelIndex(const std::string& name) const {
    for (std::size_t i = 0; i < channels.size(); ++i)
        if (channels[i].name == name) return static_cast<int>(i);
    return -1;
}

void halfToFloat(const std::uint16_t* in, float* out, std::size_t n) {
    static const std::array<float, 65536> table = makeHalfTable();
    for (std::size_t i = 0; i < n; ++i) out[i] = table[in[i]];
}

std::vector<std::shared_ptr<const Layout>> readLayouts(const std::string& path) {
    std::vector<std::shared_ptr<const Layout>> result;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return result;
    Reader r{f};
    const std::int32_t magic = r.i32(), version = r.i32();
    if (r.fail || magic != kMagic || (version & 0xff) != 2 || (version & kNonImageFlag && !(version & kMultipartFlag))) {
        std::fclose(f);
        return result;
    }
    const bool multipart = (version & kMultipartFlag) != 0, tiled = (version & kTiledFlag) != 0;
    std::vector<PartHeader> headers;
    for (;;) {
        PartHeader h;
        bool end = false;
        const bool got = readHeader(r, h, end);
        if (r.fail) break;
        if (end) break;
        if (got) headers.push_back(std::move(h));
        if (!multipart) break;
    }
    if (r.fail || headers.empty()) {
        std::fclose(f);
        return result;
    }
    // The offset tables, in part order, right after the headers.
    for (std::size_t p = 0; p < headers.size(); ++p) {
        const PartHeader& h = headers[p];
        const int lines = linesFor(h.compression);
        long long chunks = h.chunkCount;
        const bool scanline = multipart ? h.type == "scanlineimage" : !tiled;
        if (chunks < 0) chunks = scanline && lines > 0 && h.hasWindow ? (h.maxY - h.minY + lines) / lines : -1;
        if (chunks < 0 || chunks > (1 << 24)) {  // can't find the next tables: stop here
            r.fail = true;
            break;
        }
        std::vector<std::uint64_t> offsets(static_cast<std::size_t>(chunks));
        if (!r.bytes(offsets.data(), offsets.size() * 8)) break;
        bool ok = scanline && h.hasChannels && h.hasWindow && !h.subsampled && h.compression >= 0 && h.compression <= 3 &&
                  h.maxX >= h.minX && h.maxY >= h.minY && chunks == (h.maxY - h.minY + lines) / lines;
        auto layout = std::make_shared<Layout>();
        if (ok) {
            layout->compression = h.compression;
            layout->linesPerChunk = lines;
            layout->minX = h.minX, layout->minY = h.minY, layout->maxX = h.maxX, layout->maxY = h.maxY;
            layout->multipart = multipart;
            layout->part = static_cast<int>(p);
            const std::size_t w = std::size_t(layout->width());
            for (const auto& [name, type] : h.channels) {
                if (type != 1 && type != 2) ok = false;  // uint: OIIO's conversion
                layout->channels.push_back({name, type == 1, layout->lineBytes});
                layout->lineBytes += w * (type == 1 ? 2 : 4);
            }
            layout->offsets = std::move(offsets);
            if (layout->lineBytes == 0 || layout->lineBytes > (std::size_t(1) << 30)) ok = false;
        }
        result.push_back(ok ? std::shared_ptr<const Layout>(std::move(layout)) : nullptr);
    }
    std::fclose(f);
    if (r.fail) result.assign(result.size(), nullptr);
    return result;
}

std::string detail::readChunk(std::FILE* f, const Layout& layout, int i, std::vector<unsigned char>& out) {
    thread_local std::vector<unsigned char> packed, tmp;
    if (i < 0 || std::size_t(i) >= layout.offsets.size()) return "chunk out of range";
    const std::uint64_t at = layout.offsets[std::size_t(i)];
    if (at == 0 || at > std::uint64_t(std::numeric_limits<long long>::max())) return "the file is incomplete (a chunk is missing)";
#if defined(_WIN32)
    if (_fseeki64(f, static_cast<long long>(at), SEEK_SET) != 0) return "cannot seek to a chunk";
#else
    if (fseeko(f, static_cast<off_t>(at), SEEK_SET) != 0) return "cannot seek to a chunk";
#endif
    unsigned char head[12];
    const std::size_t headSize = layout.multipart ? 12 : 8;
    if (std::fread(head, 1, headSize, f) != headSize) return "cannot read a chunk";
    const unsigned char* hp = head;
    if (layout.multipart) {
        if (le32(hp) != layout.part) return "a chunk of another part";
        hp += 4;
    }
    const int y = le32(hp), size = le32(hp + 4);
    const int first = layout.minY + i * layout.linesPerChunk;
    if (y != first) return "a chunk at the wrong scanline";
    const int lines = std::min(layout.linesPerChunk, layout.maxY + 1 - first);
    const std::size_t expect = std::size_t(lines) * layout.lineBytes;
    if (size <= 0 || std::size_t(size) > expect + expect / 2 + 1024) return "a chunk of a wrong size";
    out.resize(expect);
    if (std::size_t(size) == expect) {  // stored as it is (compression didn't help, or NONE)
        if (std::fread(out.data(), 1, expect, f) != expect) return "cannot read a chunk";
        return {};
    }
    if (layout.compression == 0) return "a chunk of a wrong size";
    packed.resize(std::size_t(size));
    if (std::fread(packed.data(), 1, packed.size(), f) != packed.size()) return "cannot read a chunk";
    tmp.resize(expect);
    if (layout.compression == 1) {
        if (!rleDecode(packed.data(), packed.size(), tmp.data(), expect)) return "a damaged RLE chunk";
    } else if (useLibdeflate()) {
        // One decompressor per thread (~32 KB), kept for the thread's life.
        thread_local std::unique_ptr<libdeflate_decompressor, void (*)(libdeflate_decompressor*)> d(
            libdeflate_alloc_decompressor(), libdeflate_free_decompressor);
        if (!d) return "out of memory";
        std::size_t len = 0;
        if (libdeflate_zlib_decompress(d.get(), packed.data(), packed.size(), tmp.data(), expect, &len) !=
                LIBDEFLATE_SUCCESS ||
            len != expect)
            return "a damaged zip chunk";
    } else {
        uLongf len = static_cast<uLongf>(expect);
        if (uncompress(tmp.data(), &len, packed.data(), static_cast<uLong>(packed.size())) != Z_OK || len != expect)
            return "a damaged zip chunk";
    }
    unpredictReorder(tmp.data(), expect, out.data());
    return {};
}

}  // namespace tc::io::exr
