#include "tc/io/exr_fast.h"

#include <libdeflate.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <limits>
#include <map>

namespace tc::io::exr {

namespace {
inline std::uint64_t bswap64(std::uint64_t v) {
#if defined(_MSC_VER) && !defined(__clang__)
    return _byteswap_uint64(v);
#else
    return __builtin_bswap64(v);
#endif
}
}  // namespace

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
    struct Channel {
        std::string name;
        int type = 0;  // pixel type: 0 uint, 1 half, 2 float
        bool pLinear = false;
    };
    std::vector<Channel> channels;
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
                const bool pLinear = v[at + 4] != 0;
                at += 16;
                if (xs != 1 || ys != 1) h.subsampled = true;
                h.channels.push_back({std::move(cn), pt, pLinear});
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

// TC_INFLATE=zlib inflates through zlib (A/B).
bool useLibdeflate() {
    static const bool on = [] {
        const char* v = std::getenv("TC_INFLATE");
        return !(v && std::string(v) == "zlib");
    }();
    return on;
}

// OpenEXR's RLE: a negative count -n is n literal bytes, a count n >= 0 is n + 1 copies of the next.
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

// zlib data of exactly outLen bytes (libdeflate, or zlib with TC_INFLATE=zlib).
bool inflateExact(const unsigned char* in, std::size_t inLen, unsigned char* out, std::size_t outLen) {
    if (useLibdeflate()) {
        // One decompressor per thread (~32 KB), kept for the thread's life.
        thread_local std::unique_ptr<libdeflate_decompressor, void (*)(libdeflate_decompressor*)> d(
            libdeflate_alloc_decompressor(), libdeflate_free_decompressor);
        if (!d) return false;
        std::size_t len = 0;
        return libdeflate_zlib_decompress(d.get(), in, inLen, out, outLen, &len) == LIBDEFLATE_SUCCESS && len == outLen;
    }
    uLongf len = static_cast<uLongf>(outLen);
    return uncompress(out, &len, in, static_cast<uLong>(inLen)) == Z_OK && len == outLen;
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


// ---- PIZ (OpenEXR's format: a value table, Huffman coding, a Haar-like wavelet; lossless) ----
// The data of a chunk is 16-bit words: each channel's lines one after another (a float sample is
// two words, its little-endian halves, transformed as two interleaved planes). Decoding: the
// Huffman codes give the transformed words, the wavelet is undone per channel and word plane, a
// table maps the words back to the values that occur (the encoder had numbered them densely), and
// the words are rearranged into scanlines.

constexpr int kHufEncSize = (1 << 16) + 1;  // symbols, the last one the run-length code at most
constexpr int kHufDecBits = 14;
constexpr int kHufDecSize = 1 << kHufDecBits;
constexpr int kHufFastBits = 12;
constexpr int kHufFastSize = 1 << kHufFastBits;
constexpr int kShortZeroRun = 59, kLongZeroRun = 63, kShortestLongRun = 2 + kLongZeroRun - kShortZeroRun;

struct BitReader {  // MSB first, as OpenEXR's getBits / getChar; bytes past the end read as 0
    const unsigned char* p;
    const unsigned char* end;
    std::uint64_t c = 0;
    int lc = 0;
    void getChar() {
        c = (c << 8) | (p < end ? *p : 0u);
        ++p;
        lc += 8;
    }
    std::uint64_t bits(int n) {
        while (lc < n) getChar();
        lc -= n;
        return (c >> lc) & ((std::uint64_t(1) << n) - 1);
    }
};

// The code table: per symbol (length | code << 6), canonical as OpenEXR's hufCanonicalCodeTable.
bool hufUnpackEncTable(const unsigned char*& ptr, std::size_t ni, int im, int iM, std::uint64_t* hcode) {
    const unsigned char* start = ptr;
    BitReader r{ptr, ptr + ni};
    for (int i = im; i <= iM; ++i) hcode[i] = 0;
    for (; im <= iM; ++im) {
        if (std::size_t(r.p - start) >= ni) return false;
        const std::uint64_t l = hcode[im] = r.bits(6);
        if (l == std::uint64_t(kLongZeroRun)) {
            if (std::size_t(r.p - start) > ni) return false;
            int run = int(r.bits(8)) + kShortestLongRun;
            if (im + run > iM + 1) return false;
            while (run--) hcode[im++] = 0;
            --im;
        } else if (l >= std::uint64_t(kShortZeroRun)) {
            int run = int(l) - kShortZeroRun + 2;
            if (im + run > iM + 1) return false;
            while (run--) hcode[im++] = 0;
            --im;
        }
    }
    ptr = r.p;
    return true;
}

void hufCanonicalCodeTable(std::uint64_t* hcode, int im, int iM) {
    std::uint64_t n[59] = {};
    for (int i = im; i <= iM; ++i) n[hcode[i]] += 1;  // lengths are < 59 here
    std::uint64_t c = 0;
    for (int i = 58; i > 0; --i) {
        const std::uint64_t nc = (c + n[i]) >> 1;
        n[i] = c;
        c = nc;
    }
    for (int i = im; i <= iM; ++i) {
        const int l = int(hcode[i]);
        if (l > 0) hcode[i] = std::uint64_t(l) | (n[l]++ << 6);
    }
}

struct HufDec {
    std::uint32_t lit = 0;  // short code: the symbol; long codes: how many start with these 14 bits
    std::uint8_t len = 0;   // short code length, 0 for none / long codes
};

struct HufTables {
    std::vector<std::uint64_t> hcode = std::vector<std::uint64_t>(kHufEncSize);
    std::vector<HufDec> dec = std::vector<HufDec>(kHufDecSize);
    // Long codes by length: canonical codes of one length are consecutive, in symbol order.
    struct LongLength {
        int length;
        std::uint64_t first, count;  // codes first .. first + count - 1
        std::uint32_t at;            // their symbols start at longSyms[at]
    };
    std::vector<LongLength> longLengths;  // shortest first
    std::vector<std::uint32_t> longSyms;
    // Codes of up to kHufFastBits bits by their first kHufFastBits bits: symbol | length << 24
    // (16 KB: stays in L1, where the 14-bit table didn't); 0: look in dec.
    std::vector<std::uint32_t> fast = std::vector<std::uint32_t>(kHufFastSize);
};

bool hufBuildDecTable(HufTables& t, int im, int iM) {
    std::fill(t.dec.begin(), t.dec.end(), HufDec{});
    // Long codes (> 14 bits) are counted per 14-bit prefix (a prefix without any is an invalid code).
    for (int i = im; i <= iM; ++i) {
        const std::uint64_t c = t.hcode[i] >> 6;
        const int l = int(t.hcode[i] & 63);
        if (c >> l) return false;
        if (l > kHufDecBits) {
            HufDec& d = t.dec[std::size_t(c >> (l - kHufDecBits))];
            if (d.len) return false;
            ++d.lit;
        } else if (l) {
            HufDec* d = &t.dec[std::size_t(c << (kHufDecBits - l))];
            for (std::uint64_t k = std::uint64_t(1) << (kHufDecBits - l); k > 0; --k, ++d) {
                if (d->len || d->lit) return false;
                d->len = std::uint8_t(l);
                d->lit = std::uint32_t(i);
            }
        }
    }
    t.longLengths.clear();
    std::uint32_t count[59] = {}, at[59];
    for (int i = im; i <= iM; ++i) ++count[t.hcode[i] & 63];
    std::uint32_t total = 0;
    for (int l = kHufDecBits + 1; l <= 58; ++l) {
        at[l] = total;
        if (count[l]) t.longLengths.push_back({l, 0, 0, total});
        total += count[l];
    }
    t.longSyms.resize(total);
    for (int i = im; i <= iM; ++i) {  // symbol order = code order within a length
        const int l = int(t.hcode[i] & 63);
        if (l > kHufDecBits) t.longSyms[at[l]++] = std::uint32_t(i);
    }
    for (HufTables::LongLength& ll : t.longLengths) {
        ll.count = count[ll.length];
        ll.first = t.hcode[t.longSyms[ll.at]] >> 6;
        for (std::uint64_t k = 0; k < ll.count; ++k)  // not canonical: refuse
            if ((t.hcode[t.longSyms[ll.at + k]] >> 6) != ll.first + k) return false;
    }
    for (int i = 0; i < kHufFastSize; ++i) {
        const HufDec& d = t.dec[std::size_t(i) << (kHufDecBits - kHufFastBits)];
        t.fast[std::size_t(i)] = d.len && d.len <= kHufFastBits ? d.lit | std::uint32_t(d.len) << 24 : 0;
    }
    return true;
}

// The same decoding as OpenEXR's hufDecode (its codes, run-length rule and end) through a 64-bit
// bit buffer, MSB first, filled 8 bytes at a time (bytes past the data read as 0).
// Stops once `want` (<= no) words are out (true then; a run may write past them).
bool hufDecodeFast(const HufTables& t, const unsigned char* in, const unsigned char* inEnd, std::int64_t nBits, int rlc,
                   std::uint16_t* out, std::size_t no, std::size_t want) {
    std::uint16_t* const ob = out;
    std::uint16_t* const oe = out + no;
    const unsigned char* p = in;
    std::uint64_t buf = 0;  // the next bits, left-aligned
    int nb = 0;             // valid bits in buf
    std::int64_t used = 0;  // bits consumed
    auto refill = [&] {
        if (inEnd - p >= 8) {
            std::uint64_t v;
            std::memcpy(&v, p, 8);
            v = bswap64(v);
            buf |= v >> nb;
            p += (63 - nb) >> 3;
            nb |= 56;
        } else {
            while (nb <= 56) {
                buf |= std::uint64_t(p < inEnd ? *p : 0u) << (56 - nb);
                ++p;
                nb += 8;
            }
        }
    };
    const std::uint32_t* fast = t.fast.data();
    std::uint16_t* const stop = out + want;
    while (used < nBits && out < stop) {
        if (nb < 32) refill();
        const std::uint32_t e = fast[buf >> (64 - kHufFastBits)];
        std::uint32_t sym;
        if (e) {
            const int len = int(e >> 24);
            buf <<= len;
            nb -= len;
            used += len;
            sym = e & 0xffffff;
        } else if (const HufDec& d = t.dec[std::size_t(buf >> (64 - kHufDecBits))]; d.len) {  // 13-14 bits
            buf <<= d.len;
            nb -= d.len;
            used += d.len;
            sym = d.lit;
        } else {  // a long code (> 14 bits), or none
            if (!d.lit) return false;
            if (nb < 56) refill();
            bool found = false;
            for (const HufTables::LongLength& ll : t.longLengths) {
                if (ll.length > nb) break;
                const std::uint64_t v = (buf >> (64 - ll.length)) - ll.first;
                if (v < ll.count) {
                    sym = t.longSyms[ll.at + v];
                    buf <<= ll.length;
                    nb -= ll.length;
                    used += ll.length;
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }
        if (int(sym) == rlc) {
            if (nb < 8) refill();
            unsigned cs = unsigned(buf >> 56);
            buf <<= 8;
            nb -= 8;
            used += 8;
            if (out + cs > oe || out - 1 < ob) return false;
            const std::uint16_t v = out[-1];
            while (cs-- > 0) *out++ = v;
        } else {
            if (out >= oe) return false;
            *out++ = std::uint16_t(sym);
        }
    }
    return want < no ? out >= stop : out == oe;
}

std::uint32_t le32u(const unsigned char* p) {
    return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
}

// The first `want` of nRaw words (OpenEXR's hufUncompress when want == nRaw).
bool hufUncompress(const unsigned char* in, std::size_t n, std::uint16_t* raw, std::size_t nRaw, std::size_t want) {
    if (n == 0) return nRaw == 0;
    if (n < 20) return false;
    const std::uint32_t im = le32u(in), iM = le32u(in + 4), nBits = le32u(in + 12);
    if (im >= std::uint32_t(kHufEncSize) || iM >= std::uint32_t(kHufEncSize)) return false;
    thread_local HufTables t;
    const unsigned char* ptr = in + 20;
    if (!hufUnpackEncTable(ptr, n - 20, int(im), int(iM), t.hcode.data())) return false;
    if (ptr > in + n || std::uint64_t(nBits) > 8 * std::uint64_t(in + n - ptr)) return false;
    hufCanonicalCodeTable(t.hcode.data(), int(im), int(iM));
    if (!hufBuildDecTable(t, int(im), int(iM))) return false;
    return hufDecodeFast(t, ptr, in + n, std::int64_t(nBits), int(iM), raw, nRaw, want);
}

inline void wdec14(std::uint16_t l, std::uint16_t h, std::uint16_t& a, std::uint16_t& b) {
    const short ls = short(l), hs = short(h);
    const int hi = hs;
    const int ai = ls + (hi & 1) + (hi >> 1);
    const short as = short(ai), bs = short(ai - hi);
    a = std::uint16_t(as);
    b = std::uint16_t(bs);
}

inline void wdec16(std::uint16_t l, std::uint16_t h, std::uint16_t& a, std::uint16_t& b) {
    const int m = l, d = h;
    const int bb = (m - (d >> 1)) & 0xffff;
    const int aa = (d + bb - 0x8000) & 0xffff;
    b = std::uint16_t(bb);
    a = std::uint16_t(aa);
}

template <bool W14>
void wav2DecodeT(std::uint16_t* in, int nx, int ox, int ny, int oy) {
    auto dec = [](std::uint16_t l, std::uint16_t h, std::uint16_t& a, std::uint16_t& b) {
        if constexpr (W14) wdec14(l, h, a, b);
        else wdec16(l, h, a, b);
    };
    const int n = nx > ny ? ny : nx;
    int p = 1;
    while (p <= n) p <<= 1;
    p >>= 1;
    int p2 = p;
    p >>= 1;
    while (p >= 1) {
        std::uint16_t* py = in;
        std::uint16_t* const ey = in + std::ptrdiff_t(oy) * (ny - p2);
        const std::ptrdiff_t oy1 = std::ptrdiff_t(oy) * p, oy2 = std::ptrdiff_t(oy) * p2;
        const std::ptrdiff_t ox1 = std::ptrdiff_t(ox) * p, ox2 = std::ptrdiff_t(ox) * p2;
        std::uint16_t i00, i01, i10, i11;
        for (; py <= ey; py += oy2) {
            std::uint16_t* px = py;
            std::uint16_t* const ex = py + std::ptrdiff_t(ox) * (nx - p2);
            for (; px <= ex; px += ox2) {
                std::uint16_t* p01 = px + ox1;
                std::uint16_t* p10 = px + oy1;
                std::uint16_t* p11 = p10 + ox1;
                dec(*px, *p10, i00, i10);
                dec(*p01, *p11, i01, i11);
                dec(i00, i01, *px, *p01);
                dec(i10, i11, *p10, *p11);
            }
            if (nx & p) {  // the odd column
                std::uint16_t* p10 = px + oy1;
                dec(*px, *p10, i00, *p10);
                *px = i00;
            }
        }
        if (ny & p) {  // the odd line
            std::uint16_t* px = py;
            std::uint16_t* const ex = py + std::ptrdiff_t(ox) * (nx - p2);
            for (; px <= ex; px += ox2) {
                std::uint16_t* p01 = px + ox1;
                dec(*px, *p01, i00, *p01);
                *px = i00;
            }
        }
        p2 = p;
        p >>= 1;
    }
}

void wav2Decode(std::uint16_t* in, int nx, int ox, int ny, int oy, std::uint16_t mx) {
    if (mx < (1 << 14)) wav2DecodeT<true>(in, nx, ox, ny, oy);
    else wav2DecodeT<false>(in, nx, ox, ny, oy);
}

// A PIZ chunk of `lines` scanlines into out (lines * lineBytes bytes, scanline layout). With
// `needed` (one flag per channel), only those channels are decoded and written: the Huffman decode
// stops after the last one (channels are coded one after another) and the others' bytes in out
// are left as they were.
const char* pizDecode(const unsigned char* in, std::size_t inLen, unsigned char* out, const Layout& layout, int lines,
                      const std::vector<char>* needed) {
    const std::size_t nCh = layout.channels.size();
    auto want = [&](std::size_t c) { return !needed || (*needed)[c]; };
    const std::size_t nx = std::size_t(layout.width());
    // Each channel's words in the transformed data: [start, start + nx * lines * size).
    thread_local std::vector<std::size_t> starts;
    starts.assign(nCh + 1, 0);
    std::size_t decodeWords = 0;
    for (std::size_t c = 0; c < nCh; ++c) {
        starts[c + 1] = starts[c] + nx * std::size_t(lines) * (layout.channels[c].half ? 1 : 2);
        if (want(c)) decodeWords = starts[c + 1];
    }
    const std::size_t words = starts[nCh];
    thread_local std::vector<std::uint16_t> tmp;
    tmp.resize(words);
    if (inLen < 4) return "a damaged PIZ chunk";
    const unsigned minNonZero = unsigned(in[0]) | unsigned(in[1]) << 8, maxNonZero = unsigned(in[2]) | unsigned(in[3]) << 8;
    std::size_t pos = 4;
    constexpr unsigned kBitmapSize = 65536 / 8;
    if (maxNonZero >= kBitmapSize) return "a damaged PIZ chunk";
    unsigned char bitmap[kBitmapSize] = {};
    if (minNonZero <= maxNonZero) {
        const std::size_t len = maxNonZero - minNonZero + 1;
        if (pos + len > inLen) return "a damaged PIZ chunk";
        std::memcpy(bitmap + minNonZero, in + pos, len);
        pos += len;
    }
    // The values that occur, in order: word k of the transformed data stands for lut[k].
    thread_local std::vector<std::uint16_t> lut(65536);
    int k = 0;
    for (int i = 0; i < 65536; ++i)
        if (i == 0 || (bitmap[i >> 3] & (1 << (i & 7)))) lut[std::size_t(k++)] = std::uint16_t(i);
    const std::uint16_t maxValue = std::uint16_t(k - 1);
    for (int i = k; i < 65536; ++i) lut[std::size_t(i)] = 0;
    if (pos + 4 > inLen) return "a damaged PIZ chunk";
    const std::int32_t length = std::int32_t(le32u(in + pos));
    pos += 4;
    if (length < 0 || pos + std::size_t(length) > inLen) return "a damaged PIZ chunk";
    if (!hufUncompress(in + pos, std::size_t(length), tmp.data(), words, decodeWords)) return "a damaged PIZ chunk";
    for (std::size_t c = 0; c < nCh; ++c) {
        if (!want(c)) continue;
        const int size = layout.channels[c].half ? 1 : 2;
        for (int j = 0; j < size; ++j)
            wav2Decode(tmp.data() + starts[c] + std::size_t(j), int(nx), size, lines, int(nx) * size, maxValue);
    }
    // Channel planes -> scanlines, through the table.
    const std::uint16_t* lt = lut.data();
    for (std::size_t c = 0; c < nCh; ++c) {
        if (!want(c)) continue;
        const std::size_t n = nx * (layout.channels[c].half ? 1 : 2);
        const std::uint16_t* src = tmp.data() + starts[c];
        for (int y = 0; y < lines; ++y, src += n) {
            unsigned char* dst = out + std::size_t(y) * layout.lineBytes + layout.channels[c].offset;
            for (std::size_t i = 0; i < n; ++i) {
                const std::uint16_t v = lt[src[i]];
                std::memcpy(dst + 2 * i, &v, 2);
            }
        }
    }
    return nullptr;
}

// ---- PXR24 (floats cut to 24 bits; halves lossless) ----
// zlib of, per scanline and channel, the samples' differences from the previous one in the line as
// byte planes, most significant first: 2 planes for half, 3 for float (its low byte dropped).
const char* pxr24Decode(const unsigned char* in, std::size_t inLen, unsigned char* out, const Layout& layout, int lines,
                        const std::vector<char>* needed) {
    const std::size_t w = std::size_t(layout.width());
    std::size_t lineBytes = 0;
    for (const Layout::Channel& c : layout.channels) lineBytes += w * (c.half ? 2 : 3);
    thread_local std::vector<unsigned char> tmp;
    tmp.resize(lineBytes * std::size_t(lines));
    if (!inflateExact(in, inLen, tmp.data(), tmp.size())) return "a damaged PXR24 chunk";
    const unsigned char* p = tmp.data();
    for (int y = 0; y < lines; ++y) {
        for (std::size_t c = 0; c < layout.channels.size(); ++c) {
            const Layout::Channel& ch = layout.channels[c];
            unsigned char* dst = out + std::size_t(y) * layout.lineBytes + ch.offset;
            const bool want = !needed || (*needed)[c];
            if (ch.half) {
                if (want) {
                    std::uint32_t v = 0;
                    for (std::size_t x = 0; x < w; ++x) {
                        v += std::uint32_t(p[x]) << 8 | p[w + x];
                        const std::uint16_t h = std::uint16_t(v);
                        std::memcpy(dst + 2 * x, &h, 2);
                    }
                }
                p += 2 * w;
            } else {
                if (want) {
                    std::uint32_t v = 0;
                    for (std::size_t x = 0; x < w; ++x) {
                        v += std::uint32_t(p[x]) << 24 | std::uint32_t(p[w + x]) << 16 | std::uint32_t(p[2 * w + x]) << 8;
                        std::memcpy(dst + 4 * x, &v, 4);
                    }
                }
                p += 3 * w;
            }
        }
    }
    return nullptr;
}

// ---- B44 / B44A (fixed-rate 4x4 blocks of half channels; float channels stored as they are) ----
// Channel after channel: a half channel as its 4x4 blocks, rows of blocks top first (the chunk's
// last block row and column padded by repeating), each 14 bytes (the first value, a 6-bit shift
// and 15 6-bit differences, in OpenEXR's ordered form: sign-magnitude turned into an increasing
// code) or, B44A, 3 bytes for a flat block (byte 2 >= 52: a shift no 14-byte block has); a float
// channel as its lines' values. Not for pLinear half channels (readLayouts: OIIO reads those).
inline std::uint16_t b44Value(unsigned t) {  // the ordered code back to half bits
    return std::uint16_t(t & 0x8000 ? t & 0x7fff : ~t);
}

const char* b44Decode(const unsigned char* in, std::size_t inLen, unsigned char* out, const Layout& layout, int lines,
                      const std::vector<char>* needed) {
    const int w = layout.width();
    const unsigned char* p = in;
    const unsigned char* end = in + inLen;
    for (std::size_t c = 0; c < layout.channels.size(); ++c) {
        const Layout::Channel& ch = layout.channels[c];
        const bool want = !needed || (*needed)[c];
        if (!ch.half) {
            const std::size_t row = std::size_t(w) * 4;
            if (std::size_t(end - p) < row * std::size_t(lines)) return "a B44 chunk shorter than its data";
            if (want)
                for (int y = 0; y < lines; ++y) std::memcpy(out + std::size_t(y) * layout.lineBytes + ch.offset, p + row * y, row);
            p += row * std::size_t(lines);
            continue;
        }
        for (int y = 0; y < lines; y += 4) {
            const int rows = std::min(4, lines - y);
            for (int x = 0; x < w; x += 4) {
                if (end - p < 3) return "a B44 chunk shorter than its data";
                std::uint16_t s[16];
                if (p[2] >= (13 << 2)) {
                    if (want) {
                        const std::uint16_t v = b44Value(unsigned(p[0]) << 8 | p[1]);
                        for (std::uint16_t& e : s) e = v;
                    }
                    p += 3;
                } else {
                    if (end - p < 14) return "a B44 chunk shorter than its data";
                    if (want) {
                        const unsigned char* b = p;
                        const unsigned shift = b[2] >> 2, bias = 0x20u << shift;
                        unsigned t[16];
                        t[0] = unsigned(b[0]) << 8 | b[1];
                        auto next = [&](unsigned prev, unsigned r) { return (prev + (r << shift) - bias) & 0xffff; };
                        t[4] = next(t[0], ((b[2] << 4) | (b[3] >> 4)) & 0x3fu);
                        t[8] = next(t[4], ((b[3] << 2) | (b[4] >> 6)) & 0x3fu);
                        t[12] = next(t[8], b[4] & 0x3fu);
                        t[1] = next(t[0], unsigned(b[5] >> 2));
                        t[5] = next(t[4], ((b[5] << 4) | (b[6] >> 4)) & 0x3fu);
                        t[9] = next(t[8], ((b[6] << 2) | (b[7] >> 6)) & 0x3fu);
                        t[13] = next(t[12], b[7] & 0x3fu);
                        t[2] = next(t[1], unsigned(b[8] >> 2));
                        t[6] = next(t[5], ((b[8] << 4) | (b[9] >> 4)) & 0x3fu);
                        t[10] = next(t[9], ((b[9] << 2) | (b[10] >> 6)) & 0x3fu);
                        t[14] = next(t[13], b[10] & 0x3fu);
                        t[3] = next(t[2], unsigned(b[11] >> 2));
                        t[7] = next(t[6], ((b[11] << 4) | (b[12] >> 4)) & 0x3fu);
                        t[11] = next(t[10], ((b[12] << 2) | (b[13] >> 6)) & 0x3fu);
                        t[15] = next(t[14], b[13] & 0x3fu);
                        for (int k = 0; k < 16; ++k) s[k] = b44Value(t[k]);
                    }
                    p += 14;
                }
                if (!want) continue;
                const std::size_t n = std::size_t(std::min(4, w - x)) * 2;
                for (int r = 0; r < rows; ++r)
                    std::memcpy(out + std::size_t(y + r) * layout.lineBytes + ch.offset + std::size_t(x) * 2, s + 4 * r, n);
            }
        }
    }
    if (p != end) return "a B44 chunk longer than its data";
    return nullptr;
}

// ---- DWAA / DWAB (OpenEXR's lossy DCT format) ----
// A chunk holds a header of 11 sizes, the channel rules (version 2), then four streams: UNKNOWN
// (zlib: channels stored as they are), AC (Huffman as PIZ's, or zlib: the 63 AC coefficients of
// every 8x8 block, zeros as runs), DC (zip: one coefficient per block and channel) and RLE (zlib,
// then OpenEXR's RLE: byte planes). Rules classify channels by the suffix after their last '.':
// R G B (lossy, a colour set per prefix: coded as Y'CbCr), Y BY RY (lossy alone), A (RLE), the
// rest UNKNOWN. A lossy channel's block: DC and AC halves dezigzagged into floats, the inverse DCT,
// Y'CbCr -> R'G'B' for a set, to half, then a table from the perceptual curve back to linear
// (except pLinear channels).
//
// The inverse DCT follows OpenEXR's AVX code operation by operation (the path OpenEXR takes on
// x86-64 CPUs with AVX; its scalar and SSE2 code orders the sums differently, so OpenEXR's own
// result depends on the CPU): this decoder gives the AVX bits everywhere. -ffp-contract=off keeps
// a * b + c two roundings (CMakeLists).
namespace dwa {

constexpr int kUnknown = 0, kLossyDct = 1, kRle = 2;

struct Rule {
    std::string suffix;
    int scheme = kUnknown;
    int type = 1;  // pixel type: 0 uint, 1 half, 2 float
    int csc = -1;  // place in a colour set: 0 R, 1 G, 2 B
    bool caseInsensitive = false;
    bool match(const std::string& s, int t) const {
        if (t != type) return false;
        if (!caseInsensitive) return s == suffix;
        if (s.size() != suffix.size()) return false;
        for (std::size_t i = 0; i < s.size(); ++i)
            if (std::tolower(static_cast<unsigned char>(s[i])) != suffix[i]) return false;
        return true;
    }
};

// Files of version 0 and 1 carry no rules: these (OpenEXR's legacy rules, case-insensitive).
const std::vector<Rule>& legacyRules() {
    static const std::vector<Rule> rules = [] {
        std::vector<Rule> r;
        auto add = [&](const char* s, int scheme, int csc, bool withUint = false) {
            if (withUint) r.push_back({s, scheme, 0, csc, true});
            r.push_back({s, scheme, 1, csc, true});
            r.push_back({s, scheme, 2, csc, true});
        };
        for (const char* s : {"r", "red"}) add(s, kLossyDct, 0);
        for (const char* s : {"g", "grn", "green"}) add(s, kLossyDct, 1);
        for (const char* s : {"b", "blu", "blue"}) add(s, kLossyDct, 2);
        for (const char* s : {"y", "by", "ry"}) add(s, kLossyDct, -1);
        add("a", kRle, -1, true);
        return r;
    }();
    return rules;
}

// Encoded (perceptual) half -> linear half: x^2.2 up to 1, e^(2.2 (x - 1)) above; inf and NaN -> 0.
// Computed in double, which gives OpenEXR's table exactly (checked against its dwaLookups.h).
const std::array<std::uint16_t, 65536>& toLinear();

// Row-major position -> zigzag index (JPEG's order).
constexpr std::array<std::uint8_t, 64> kZigzag = [] {
    std::array<std::uint8_t, 64> z{};
    int k = 0;
    for (int s = 0; s < 15; ++s) {
        const int lo = s < 8 ? 0 : s - 7, hi = s < 8 ? s : 7;
        if (s & 1)
            for (int r = lo; r <= hi; ++r) z[std::size_t(r * 8 + (s - r))] = std::uint8_t(k++);
        else
            for (int r = hi; r >= lo; --r) z[std::size_t(r * 8 + (s - r))] = std::uint8_t(k++);
    }
    return z;
}();

// float -> half, rounding to nearest even (as F16C's vcvtps2ph and OpenEXR's half); NaN keeps the
// top of its payload and becomes quiet (F16C).
inline std::uint16_t floatToHalf(float v) {
    std::uint32_t f;
    std::memcpy(&f, &v, 4);
    const std::uint32_t sign = (f >> 16) & 0x8000u;
    f &= 0x7fffffffu;
    if (f >= 0x47800000u) {  // 65536 or more, inf, NaN
        if (f > 0x7f800000u) return std::uint16_t(sign | 0x7e00u | ((f >> 13) & 0x3ffu));
        return std::uint16_t(sign | 0x7c00u);
    }
    if (f < 0x38800000u) {  // below the smallest normal half: 0.5 + v rounds v to 2^-24 steps
        float t;
        std::memcpy(&t, &f, 4);
        t += 0.5f;
        std::uint32_t u;
        std::memcpy(&u, &t, 4);
        return std::uint16_t(sign | (u - 0x3f000000u));
    }
    f += 0xc8000fffu + ((f >> 13) & 1u);  // exponent 127 -> 15 based, round to nearest even
    return std::uint16_t(sign | (f >> 13));
}

// floatToHalf over a block, branch-free so that it vectorises (the same results).
void toHalf64(const float* in, std::uint16_t* out) {
    std::uint32_t b[64];
    std::memcpy(b, in, sizeof b);
    for (int i = 0; i < 64; ++i) {  // selects as masks: GCC keeps ?: chains as branches here
        const std::uint32_t sign = (b[i] >> 16) & 0x8000u, f = b[i] & 0x7fffffffu;
        const std::uint32_t normal = (f + 0xc8000fffu + ((f >> 13) & 1u)) >> 13;
        float t;
        std::memcpy(&t, &f, 4);
        t += 0.5f;
        std::uint32_t u;
        std::memcpy(&u, &t, 4);
        const std::uint32_t denormal = u - 0x3f000000u;
        const std::uint32_t isDen = 0u - std::uint32_t(f < 0x38800000u), isBig = 0u - std::uint32_t(f >= 0x47800000u),
                            isNan = 0u - std::uint32_t(f > 0x7f800000u);
        const std::uint32_t special = 0x7c00u | (isNan & (0x200u | ((f >> 13) & 0x3ffu)));
        const std::uint32_t r = (isDen & denormal) | (~isDen & ((isBig & special) | (~isBig & normal)));
        out[i] = std::uint16_t(sign | r);
    }
}

// OpenEXR's constants (double literals rounded to float).
constexpr float kA = float(3.535536e-01), kB = float(4.903927e-01), kC = float(4.619398e-01), kD = float(4.157349e-01),
                kE = float(2.777855e-01), kF = float(1.913422e-01), kG = float(9.754573e-02);

// The inverse DCT of an 8x8 block in place, its last z rows known to be zero (z = 0..6). The row
// pass computes even and odd parts as 4-vector sums; the column pass leaves out the zero rows'
// terms, as OpenEXR's AVX code does (that changes -0 + 0, so it is part of the bits).
template <int Z>
void idct(float* d) {
    constexpr float C0[4] = {kA, kA, kA, kA}, C1[4] = {kC, kF, -kF, -kC}, C2[4] = {kA, -kA, -kA, kA},
                    C3[4] = {kF, -kC, kC, -kF};
    constexpr float D0[4] = {kB, kD, kE, kG}, D1[4] = {kD, -kG, -kB, -kE}, D2[4] = {kE, -kB, kG, kD},
                    D3[4] = {kG, -kE, kD, -kB};
    constexpr int rows = 8 - Z;
    for (int r = 0; r < rows; ++r) {
        float* x = d + 8 * r;
        float e[4], o[4];
        for (int j = 0; j < 4; ++j) {
            e[j] = (x[0] * C0[j] + x[2] * C1[j]) + (x[4] * C2[j] + x[6] * C3[j]);
            o[j] = (x[1] * D0[j] + x[3] * D1[j]) + (x[5] * D2[j] + x[7] * D3[j]);
        }
        for (int j = 0; j < 4; ++j) {
            x[j] = e[j] + o[j];
            x[7 - j] = e[j] - o[j];
        }
    }
    constexpr bool p2 = rows > 2, p3 = rows > 3, p4 = rows > 4, p5 = rows > 5, p6 = rows > 6, p7 = rows > 7;
    for (int c = 0; c < 8; ++c) {
        const float r0 = d[c], r1 = d[8 + c];
        const float r2 = p2 ? d[16 + c] : 0.f, r3 = p3 ? d[24 + c] : 0.f, r4 = p4 ? d[32 + c] : 0.f;
        const float r5 = p5 ? d[40 + c] : 0.f, r6 = p6 ? d[48 + c] : 0.f, r7 = p7 ? d[56 + c] : 0.f;
        // Odd outputs.
        float o0 = r1 * kB;
        if constexpr (p3) o0 = o0 + r3 * kD;
        if constexpr (p5) {
            float u = r5 * kE;
            if constexpr (p7) u = u + r7 * kG;
            o0 = o0 + u;
        }
        float o1 = r1 * kD;
        if constexpr (p3) {
            float u = r3 * kG;
            if constexpr (p5) u = r5 * kB + u;
            o1 = o1 - u;
        }
        if constexpr (p7) o1 = o1 - r7 * kE;
        float o2 = r1 * kE;
        if constexpr (p3) o2 = o2 - r3 * kB;
        if constexpr (p5) o2 = o2 + r5 * kG;
        if constexpr (p7) o2 = o2 + r7 * kD;
        float o3 = r1 * kG;
        if constexpr (p5) o3 = o3 + r5 * kD;
        if constexpr (p3) {
            float s = r3 * kE;
            if constexpr (p7) s = s + r7 * kB;
            o3 = o3 - s;
        }
        // Even outputs.
        const float a0 = r0 * kA;
        float pp = a0, mm = a0;
        if constexpr (p4) {
            const float a4 = r4 * kA;
            pp = a0 + a4;
            mm = a0 - a4;
        }
        float e0 = pp, e1 = mm, e2 = mm, e3 = pp;
        if constexpr (p2) {
            float q = r2 * kC;
            if constexpr (p6) q = q + r6 * kF;
            e0 = pp + q;
            e3 = pp - q;
            float s = r2 * kF;
            if constexpr (p6) s = s - r6 * kC;
            e1 = mm + s;
            e2 = mm - s;
        }
        d[c] = e0 + o0;
        d[8 + c] = e1 + o1;
        d[16 + c] = e2 + o2;
        d[24 + c] = e3 + o3;
        d[32 + c] = e3 - o3;
        d[40 + c] = e2 - o2;
        d[48 + c] = e1 - o1;
        d[56 + c] = e0 - o0;
    }
}

// Only the first two coefficients of the first row (OpenEXR's special case: the row pass of row 0,
// then every row is it times a).
void idctRow0(float* d) {
    float x[8];
    std::memcpy(x, d, sizeof x);
    float e[4], o[4];
    constexpr float C1[4] = {kC, kF, -kF, -kC}, C2[4] = {kA, -kA, -kA, kA}, C3[4] = {kF, -kC, kC, -kF};
    constexpr float D0[4] = {kB, kD, kE, kG}, D1[4] = {kD, -kG, -kB, -kE}, D2[4] = {kE, -kB, kG, kD},
                    D3[4] = {kG, -kE, kD, -kB};
    for (int j = 0; j < 4; ++j) {
        e[j] = (x[0] * kA + x[2] * C1[j]) + (x[4] * C2[j] + x[6] * C3[j]);
        o[j] = (x[1] * D0[j] + x[3] * D1[j]) + (x[5] * D2[j] + x[7] * D3[j]);
    }
    float row[8];
    for (int j = 0; j < 4; ++j) {
        row[j] = (e[j] + o[j]) * kA;
        row[7 - j] = (e[j] - o[j]) * kA;
    }
    for (int r = 0; r < 8; ++r) std::memcpy(d + 8 * r, row, sizeof row);
}

void idctLast(float* d, int lastNonZero) {
    if (lastNonZero < 2) idctRow0(d);
    else if (lastNonZero < 3) idct<6>(d);
    else if (lastNonZero < 9) idct<5>(d);
    else if (lastNonZero < 10) idct<4>(d);
    else if (lastNonZero < 20) idct<3>(d);
    else if (lastNonZero < 21) idct<2>(d);
    else if (lastNonZero < 35) idct<1>(d);
    else idct<0>(d);
}

// Zigzag index -> row-major position.
constexpr std::array<std::uint8_t, 64> kUnzig = [] {
    std::array<std::uint8_t, 64> u{};
    for (std::size_t i = 0; i < 64; ++i) u[kZigzag[i]] = std::uint8_t(i);
    return u;
}();

// A block's AC values (zigzag order) after its DC: values, 0xff00 ends the block, 0xffnn skips nn
// zeros. Each value goes as a float to its row-major place in `block` (zeros elsewhere, as set by
// the caller) when block isn't null. Returns the zigzag index of the last value (0: DC only), -1
// on running out of data.
inline int unRleAc(const std::uint16_t*& ac, const std::uint16_t* end, float* block, const float* halfF) {
    int last = 0;
    for (int k = 1; k < 64;) {
        if (ac == end) return -1;
        const std::uint16_t v = *ac++;
        if (v == 0xff00) break;
        if ((v >> 8) == 0xff) {
            k += v & 0xff;
        } else {
            last = k;
            if (block) block[kUnzig[std::size_t(k)]] = halfF[v];
            ++k;
        }
    }
    return last;
}

struct Out {
    std::size_t offset;  // the channel's bytes in a scanline
    bool half;
};

// Advances ac over n blocks' AC values (no decoding); false on running out of data.
bool skipBlocks(const std::uint16_t*& ac, const std::uint16_t* end, std::size_t n) {
    for (; n > 0; --n)
        if (unRleAc(ac, end, nullptr, nullptr) < 0) return false;
    return true;
}

// One lossy decoder: a channel, or a colour set of 3, over a chunk of w x h pixels. Its DC values
// are numComp planes of nbx * nby blocks (dc), its AC values every block's components in turn.
struct Lossy {
    int numComp = 1;
    Out outs[3];
    const std::uint16_t* lut = nullptr;  // perceptual -> linear, null for pLinear channels
    bool write = false;                  // a channel the caller reads
    const std::uint16_t* dc = nullptr;   // its first DC plane
};

// A decoder's blocks, ac at its first value (advanced past its last); false on damaged data.
bool decodeBlocks(const Lossy& d, const std::uint16_t*& ac, const std::uint16_t* acEnd, unsigned char* out,
                  std::size_t lineBytes, int w, int h) {
    const int nbx = (w + 7) / 8, nby = (h + 7) / 8, numComp = d.numComp;
    const std::size_t blocks = std::size_t(nbx) * std::size_t(nby);
    const std::uint16_t* dcs[3] = {d.dc, d.dc + blocks, d.dc + 2 * blocks};
    static const std::array<float, 65536> table = makeHalfTable();
    const float* const halfF = table.data();
    alignas(32) float data[3][64];
    std::uint16_t halves[3][64];
    float dcOnly[3];
    bool isDcOnly[3];
    for (int by = 0; by < nby; ++by) {
        for (int bx = 0; bx < nbx; ++bx) {
            bool constant = true;
            for (int c = 0; c < numComp; ++c) {
                const std::uint16_t dcv = *dcs[c]++;
                std::memset(data[c], 0, sizeof data[c]);
                const int last = unRleAc(ac, acEnd, data[c], halfF);
                if (last < 0) return false;
                isDcOnly[c] = last == 0;
                if (last == 0) {
                    dcOnly[c] = halfF[dcv] * 3.535536e-01f * 3.535536e-01f;
                } else {
                    constant = false;
                    data[c][0] = halfF[dcv];
                    idctLast(data[c], last);
                }
            }
            if (constant) {
                float v[3] = {dcOnly[0], dcOnly[1], dcOnly[2]};
                if (numComp == 3) {
                    const float y = v[0], cb = v[1], cr = v[2];
                    v[0] = y + 1.5747f * cr;
                    v[1] = y - 0.1873f * cb - 0.4682f * cr;
                    v[2] = y + 1.8556f * cb;
                }
                for (int c = 0; c < numComp; ++c) {
                    const std::uint16_t hv = floatToHalf(v[c]);
                    for (int i = 0; i < 64; ++i) halves[c][i] = hv;
                }
            } else {
                for (int c = 0; c < numComp; ++c)
                    if (isDcOnly[c])
                        for (int i = 0; i < 64; ++i) data[c][i] = dcOnly[c];
                if (numComp == 3) {
                    for (int i = 0; i < 64; ++i) {
                        const float y = data[0][i], cb = data[1][i], cr = data[2][i];
                        data[0][i] = y + cr * 1.5747f;
                        data[1][i] = (cb * -0.1873f + y) + cr * -0.4682f;
                        data[2][i] = cb * 1.8556f + y;
                    }
                }
                for (int c = 0; c < numComp; ++c) toHalf64(data[c], halves[c]);
            }
            const int rows = std::min(8, h - 8 * by), cols = std::min(8, w - 8 * bx);
            for (int c = 0; c < numComp; ++c) {
                std::uint16_t* hv = halves[c];
                if (d.lut)
                    for (int i = 0; i < 64; ++i) hv[i] = d.lut[hv[i]];
                const std::size_t at = d.outs[c].offset + std::size_t(bx) * (d.outs[c].half ? 16 : 32);
                for (int r = 0; r < rows; ++r) {
                    unsigned char* dst = out + std::size_t(8 * by + r) * lineBytes + at;
                    const std::uint16_t* src = hv + 8 * r;
                    if (d.outs[c].half) {
                        if (cols == 8) std::memcpy(dst, src, 16);
                        else std::memcpy(dst, src, std::size_t(cols) * 2);
                    } else {
                        float v[8];
                        for (int x = 0; x < 8; ++x) v[x] = halfF[src[x]];
                        if (cols == 8) std::memcpy(dst, v, 32);
                        else std::memcpy(dst, v, std::size_t(cols) * 4);
                    }
                }
            }
        }
    }
    return true;
}

std::uint64_t le64(const unsigned char* p) {
    std::uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}

}  // namespace dwa

const char* dwaDecode(const unsigned char* in, std::size_t inLen, unsigned char* out, const Layout& layout, int lines,
                      const std::vector<char>* needed) {
    using namespace dwa;
    constexpr const char* kDamaged = "a damaged DWA chunk";
    enum { kVersion, kUnknownRaw, kUnknownSize, kAcSize, kDcSize, kRleSize, kRleRaw, kRleOut, kAcCount, kDcCount, kAcCompression, kSizes };
    if (inLen < kSizes * 8) return kDamaged;
    std::uint64_t s[kSizes];
    for (int i = 0; i < kSizes; ++i) s[i] = le64(in + 8 * i);
    if (s[kVersion] > 2) return "a DWA chunk of an unknown version";
    for (int i = 1; i < kSizes; ++i)
        if (s[i] > (std::uint64_t(1) << 40)) return kDamaged;
    std::size_t pos = kSizes * 8;
    // The rules.
    thread_local std::vector<Rule> fileRules;
    const std::vector<Rule>* rules = &legacyRules();
    if (s[kVersion] >= 2) {
        if (pos + 2 > inLen) return kDamaged;
        std::size_t ruleSize = std::size_t(in[pos]) | std::size_t(in[pos + 1]) << 8;
        if (ruleSize < 2 || pos + ruleSize > inLen) return kDamaged;
        const std::size_t end = pos + ruleSize;
        pos += 2;
        fileRules.clear();
        while (pos < end) {
            const auto* z = static_cast<const unsigned char*>(std::memchr(in + pos, 0, end - pos));
            if (!z || std::size_t(end - (z - in)) < 3) return kDamaged;
            Rule r;
            r.suffix.assign(reinterpret_cast<const char*>(in + pos), reinterpret_cast<const char*>(z));
            const unsigned char v = z[1], t = z[2];
            r.csc = int(v >> 4) - 1;
            r.scheme = (v >> 2) & 3;
            r.caseInsensitive = v & 1;
            r.type = t;
            if (r.csc < -1 || r.csc >= 3 || r.scheme > kRle || t > 2) return kDamaged;
            if (r.caseInsensitive)
                for (char& ch : r.suffix) ch = char(std::tolower(static_cast<unsigned char>(ch)));
            fileRules.push_back(std::move(r));
            pos = std::size_t(z - in) + 3;
        }
        rules = &fileRules;
    }
    const std::uint64_t packedTotal = s[kUnknownSize] + s[kAcSize] + s[kDcSize] + s[kRleSize];
    if (packedTotal > inLen - pos) return kDamaged;
    const unsigned char* unknownIn = in + pos;
    const unsigned char* acIn = unknownIn + s[kUnknownSize];
    const unsigned char* dcIn = acIn + s[kAcSize];
    const unsigned char* rleIn = dcIn + s[kDcSize];

    // Classify the channels (the last rule that matches wins), colour sets by prefix in name order.
    const std::size_t nCh = layout.channels.size();
    thread_local std::vector<int> scheme;
    scheme.assign(nCh, kUnknown);
    std::map<std::string, std::array<int, 3>> sets;
    for (std::size_t c = 0; c < nCh; ++c) {
        const std::string& name = layout.channels[c].name;
        const std::size_t dot = name.rfind('.');
        const std::string prefix = dot == std::string::npos ? std::string() : name.substr(0, dot);
        const std::string suffix = dot == std::string::npos ? name : name.substr(dot + 1);
        auto& set = sets.try_emplace(prefix, std::array<int, 3>{-1, -1, -1}).first->second;
        const int type = layout.channels[c].half ? 1 : 2;
        for (const Rule& r : *rules) {
            if (!r.match(suffix, type)) continue;
            scheme[c] = r.scheme;
            if (r.csc >= 0) set[std::size_t(r.csc)] = int(c);
        }
    }
    const int w = layout.width();
    const std::size_t pixels = std::size_t(w) * std::size_t(lines);
    auto want = [&](std::size_t c) { return !needed || (*needed)[c]; };

    // The streams.
    thread_local std::vector<unsigned char> unknown, rleRaw, dcBytes;
    thread_local std::vector<std::uint16_t> acBuf, dcBuf;
    if (s[kUnknownSize] > 0) {
        unknown.resize(s[kUnknownRaw]);
        if (!inflateExact(unknownIn, s[kUnknownSize], unknown.data(), unknown.size())) return kDamaged;
    } else {
        unknown.clear();
    }
    acBuf.resize(s[kAcCount]);
    if (s[kAcSize] > 0) {
        if (s[kAcCompression] == 0) {
            if (!hufUncompress(acIn, s[kAcSize], acBuf.data(), acBuf.size(), acBuf.size())) return kDamaged;
        } else if (s[kAcCompression] == 1) {
            if (!inflateExact(acIn, s[kAcSize], reinterpret_cast<unsigned char*>(acBuf.data()), acBuf.size() * 2))
                return kDamaged;
        } else {
            return "a DWA chunk of an unknown AC compression";
        }
    } else if (s[kAcCount] != 0) {
        return kDamaged;
    }
    dcBuf.resize(s[kDcCount]);
    if (s[kDcSize] > 0) {  // zip: zlib, then the predictor and the byte halves
        dcBytes.resize(dcBuf.size() * 2);
        if (!inflateExact(dcIn, s[kDcSize], dcBytes.data(), dcBytes.size())) return kDamaged;
        detail::LineDecoder dec(dcBytes.data(), dcBytes.size());
        dec.next(dcBytes.size() / 2, reinterpret_cast<unsigned char*>(dcBuf.data()));
    } else if (s[kDcCount] != 0) {
        return kDamaged;
    }
    if (s[kRleOut] > 0) {
        thread_local std::vector<unsigned char> rlePacked;
        rlePacked.resize(s[kRleRaw]);
        if (!inflateExact(rleIn, s[kRleSize], rlePacked.data(), rlePacked.size())) return kDamaged;
        rleRaw.resize(s[kRleOut]);
        if (!rleDecode(rlePacked.data(), rlePacked.size(), rleRaw.data(), rleRaw.size())) return kDamaged;
    } else {
        rleRaw.clear();
    }

    const std::uint16_t* ac = acBuf.data();
    const std::uint16_t* const acEnd = ac + acBuf.size();
    const std::uint16_t* dc = dcBuf.data();
    const std::uint16_t* const dcEnd = dc + dcBuf.size();
    const std::uint16_t* const lin = toLinear().data();
    const int nbx = (w + 7) / 8, nby = (lines + 7) / 8;
    const std::size_t blocks = std::size_t(nbx) * std::size_t(nby);
    thread_local std::vector<char> done;
    done.assign(nCh, 0);
    thread_local std::vector<Lossy> lossy;
    lossy.clear();
    for (const auto& [prefix, set] : sets) {
        if (set[0] < 0 || set[1] < 0 || set[2] < 0) continue;
        Lossy d;
        d.numComp = 3;
        d.lut = lin;
        for (int k = 0; k < 3; ++k) {
            const std::size_t c = std::size_t(set[std::size_t(k)]);
            if (scheme[c] != kLossyDct) return "a DWA chunk with a colour set that isn't lossy";
            d.outs[k] = {layout.channels[c].offset, layout.channels[c].half};
            d.write = d.write || want(c);
            done[c] = 1;
        }
        lossy.push_back(d);
    }
    for (std::size_t c = 0; c < nCh; ++c)
        if (!done[c] && scheme[c] == kLossyDct) {
            const Layout::Channel& ch = layout.channels[c];
            Lossy d;
            d.outs[0] = {ch.offset, ch.half};
            d.lut = ch.pLinear ? nullptr : lin;
            d.write = want(c);
            lossy.push_back(d);
        }
    // In order: each decoder's values follow the previous one's (the AC stream skipped over the
    // channels the caller doesn't read).
    for (Lossy& d : lossy) {
        if (std::size_t(dcEnd - dc) < blocks * std::size_t(d.numComp)) return kDamaged;
        d.dc = dc;
        dc += blocks * std::size_t(d.numComp);
        if (d.write ? !decodeBlocks(d, ac, acEnd, out, layout.lineBytes, w, lines)
                    : !skipBlocks(ac, acEnd, blocks * std::size_t(d.numComp)))
            return kDamaged;
    }
    std::size_t rleAt = 0, unknownAt = 0;
    for (std::size_t c = 0; c < nCh; ++c) {
        if (done[c] || scheme[c] == kLossyDct) continue;
        const Layout::Channel& ch = layout.channels[c];
        const std::size_t size = ch.half ? 2 : 4;
        if (scheme[c] == kRle) {  // byte planes: plane b holds byte b of every sample
            if (rleRaw.size() - rleAt < pixels * size) return kDamaged;
            if (want(c)) {
                const unsigned char* planes = rleRaw.data() + rleAt;
                for (int y = 0; y < lines; ++y) {
                    unsigned char* dst = out + std::size_t(y) * layout.lineBytes + ch.offset;
                    const std::size_t row = std::size_t(y) * std::size_t(w);
                    for (int x = 0; x < w; ++x)
                        for (std::size_t b = 0; b < size; ++b) dst[std::size_t(x) * size + b] = planes[b * pixels + row + std::size_t(x)];
                }
            }
            rleAt += pixels * size;
        } else {  // stored: the channel's scanlines one after another
            const std::size_t bytes = std::size_t(w) * size;
            if (unknown.size() - unknownAt < pixels * size) return kDamaged;
            if (want(c))
                for (int y = 0; y < lines; ++y)
                    std::memcpy(out + std::size_t(y) * layout.lineBytes + ch.offset, unknown.data() + unknownAt + std::size_t(y) * bytes, bytes);
            unknownAt += pixels * size;
        }
    }
    return nullptr;
}

const std::array<std::uint16_t, 65536>& dwa::toLinear() {
    static const std::array<std::uint16_t, 65536> table = [] {
        std::array<std::uint16_t, 65536> t{};
        static const std::array<float, 65536> halfF = makeHalfTable();
        const double logBase = double(float(std::pow(2.7182818, 2.2)));
        for (int i = 1; i < 65536; ++i) {
            if ((i & 0x7c00) == 0x7c00) continue;  // inf, NaN -> 0
            const float v = halfF[std::size_t(i)];
            const double sign = v < 0 ? -1.0 : 1.0;
            const float a = std::fabs(v);
            const double r = a <= 1.f ? std::pow(double(a), double(2.2f)) : std::pow(logBase, double(float(double(a) - 1.0)));
            t[std::size_t(i)] = floatToHalf(float(sign * r));
        }
        return t;
    }();
    return table;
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
        bool ok = scanline && h.hasChannels && h.hasWindow && !h.subsampled &&
                  h.compression >= 0 && h.compression <= 9 &&
                  h.maxX >= h.minX && h.maxY >= h.minY && chunks == (h.maxY - h.minY + lines) / lines;
        auto layout = std::make_shared<Layout>();
        if (ok) {
            layout->compression = h.compression;
            layout->linesPerChunk = lines;
            layout->minX = h.minX, layout->minY = h.minY, layout->maxX = h.maxX, layout->maxY = h.maxY;
            layout->multipart = multipart;
            layout->part = static_cast<int>(p);
            const std::size_t w = std::size_t(layout->width());
            for (const PartHeader::Channel& c : h.channels) {
                if (c.type != 1 && c.type != 2) ok = false;  // uint: OIIO's conversion
                if ((h.compression == 6 || h.compression == 7) && c.type == 1 && c.pLinear) ok = false;  // B44's exp table
                layout->channels.push_back({c.name, c.type == 1, layout->lineBytes, c.pLinear});
                layout->lineBytes += w * (c.type == 1 ? 2 : 4);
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

std::string detail::readChunk(std::FILE* f, const Layout& layout, int i, std::vector<unsigned char>& out,
                              const std::vector<char>* needed, bool& split) {
    split = false;
    thread_local std::vector<unsigned char> packed;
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
    if (layout.compression == 4) {
        if (const char* err = pizDecode(packed.data(), packed.size(), out.data(), layout, lines, needed)) return err;
        return {};
    }
    if (layout.compression == 5) {
        if (const char* err = pxr24Decode(packed.data(), packed.size(), out.data(), layout, lines, needed)) return err;
        return {};
    }
    if (layout.compression == 6 || layout.compression == 7) {
        if (const char* err = b44Decode(packed.data(), packed.size(), out.data(), layout, lines, needed)) return err;
        return {};
    }
    if (layout.compression == 8 || layout.compression == 9) {
        if (const char* err = dwaDecode(packed.data(), packed.size(), out.data(), layout, lines, needed)) return err;
        return {};
    }
    // Inflated as they are: the caller undoes OpenEXR's predictor and byte reorder line by line
    // (LineDecoder), so the chunk isn't written a second time.
    if (layout.compression == 1) {
        if (!rleDecode(packed.data(), packed.size(), out.data(), expect)) return "a damaged RLE chunk";
    } else if (!inflateExact(packed.data(), packed.size(), out.data(), expect)) {
        return "a damaged zip chunk";
    }
    split = true;
    return {};
}

detail::LineDecoder::LineDecoder(const unsigned char* data, std::size_t n) : t1_(data), t2_(data + (n + 1) / 2) {
    // The predictor's value just before the second half: 128 + the sum of (byte - 128) over the
    // first half, mod 256 (so that the first byte comes out as itself: 128 + t[0] - 128).
    unsigned sum = 0;
    const std::size_t h = (n + 1) / 2;
    for (std::size_t k = 0; k < h; ++k) sum += data[k] ^ 0x80u;
    p2_ = (128u + sum) & 0xff;
}

void detail::LineDecoder::next(std::size_t m, unsigned char* line) {
    // Byte b of a line is the first half's next byte (b even) or the second's (b odd), each
    // through the running predictor: v = prev + byte - 128.
    unsigned p1 = p1_, p2 = p2_;
    for (std::size_t j = 0; j < m; ++j) {
        p1 = (p1 + (t1_[j] ^ 0x80u)) & 0xff;
        p2 = (p2 + (t2_[j] ^ 0x80u)) & 0xff;
        line[2 * j] = static_cast<unsigned char>(p1);
        line[2 * j + 1] = static_cast<unsigned char>(p2);
    }
    p1_ = p1, p2_ = p2;
    t1_ += m, t2_ += m;
}

}  // namespace tc::io::exr
